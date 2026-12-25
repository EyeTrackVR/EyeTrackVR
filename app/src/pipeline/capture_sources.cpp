#include "pipeline/capture_sources.hpp"

#include <algorithm>
#include <charconv>
#include <list>
#include <map>
#include <thread>

#include "camera/frame_eye.hpp"
#include "camera/psvr2_toolkit.hpp"
#include "camera/quest_link.hpp"
#include "camera/source_address.hpp"
#include "core/ui_thread.hpp"

namespace etvr {
namespace {

bool has_text(const CaptureSource& source) { return !source_address::trimmed(source_text(source)).empty(); }

std::string lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), source_address::lower);
    return out;
}

bool is_number(std::string_view text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// word on its own: no letter right before or after it
bool names(std::string_view lower_text, std::string_view word) {
    const auto letter = [&](size_t at) { return at < lower_text.size() && lower_text[at] >= 'a' && lower_text[at] <= 'z'; };
    for (size_t at = lower_text.find(word); at != std::string_view::npos; at = lower_text.find(word, at + 1)) {
        if (!(at > 0 && letter(at - 1)) && !letter(at + word.size())) return true;
    }
    return false;
}

}  // namespace

// ---- Labels

SourceMap::SourceMap(std::initializer_list<Entry> entries) {
    for (const auto& [label, source] : entries) set(label, source);
}

void SourceMap::set(std::string_view label, std::string_view source) {
    const auto known = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.first == label; });
    if (known != entries_.end()) known->second = source;
    else entries_.emplace_back(label, source);
}

const std::string* SourceMap::source_of(std::string_view label) const {
    const auto found = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.first == label; });
    return found == entries_.end() ? nullptr : &found->second;
}

const std::string* SourceMap::label_of(std::string_view source) const {
    const auto found = std::find_if(entries_.rbegin(), entries_.rend(), [&](const Entry& e) { return e.second == source; });
    return found == entries_.rend() ? nullptr : &found->first;
}

CaptureSource normalize_camera_input(std::string_view field, const SourceMap& labels) {
    std::string_view value = source_address::trimmed(field);
    if (value.empty()) return {};
    if (const std::string* source = labels.source_of(value)) value = *source;
    int index = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), index);
    if (error == std::errc() && end == value.data() + value.size()) return index;

    const auto starts = [&](std::string_view prefix) { return value.substr(0, prefix.size()) == prefix; };
    const auto ends = [name = lower(value)](std::string_view suffix) {
        return name.size() >= suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    const bool complete = value.size() <= 5 || value.find("://") != std::string_view::npos || starts("COM") || starts("/dev") ||
                          starts("uvc:") || ends(".mp4") || ends(".avi") || ends(".mkv") || ends(".mov");
    return complete ? std::string(value) : http_source_url(value);
}

// ---- The scan

SourceList build_source_list(const ScanResults& found, const SourceMap& previous, const SourceMap& psvr2_entries) {
    SourceList out;
    std::vector<std::string> webcams;
    if (found.uvc) {
        std::map<std::string, int> totals, seen;
        for (const UvcCamera& camera : *found.uvc) ++totals[camera.name];
        for (const UvcCamera& camera : *found.uvc) {
            const int number = ++seen[camera.name];
            const std::string label = totals[camera.name] == 1 ? camera.name : camera.name + " (" + std::to_string(number) + ")";
            out.map.set(label, format_uvc_named_source(camera.name, camera.address));
            webcams.push_back(label);
        }
    } else {
        for (const auto& [label, source] : previous.entries()) {
            if (!is_uvc_named_source(source)) continue;
            out.map.set(label, source);
            webcams.push_back(label);
        }
    }
    if (found.network) {
        for (const std::string& address : *found.network) {
            out.map.set(address, address);
            out.choices.push_back(address);
        }
    }
    if (found.serial) {
        for (const auto& [name, port] : *found.serial) {
            const std::string label = out.map.source_of(name) ? name + " [serial]" : name;
            out.map.set(label, port);
            out.choices.push_back(label);
        }
    }
    for (const auto& [label, source] : psvr2_entries.entries()) out.map.set(label, source);
    out.choices.insert(out.choices.end(), webcams.begin(), webcams.end());
    return out;
}

ScanSearches ScanSearches::real() {
    ScanSearches searches;
    searches.uvc = [] {
        UvcCameras::shared().invalidate(true);
        return UvcCameras::shared().list();
    };
    searches.network = [] {
        std::vector<std::string> found = quest_link::discover_quest_sources();
        for (std::string& address : discover_etvr_mdns_sources()) found.push_back(std::move(address));
        return found;
    };
    searches.serial = [](const std::vector<CaptureSource>& skip) { return discover_etvr_serial_cameras(skip); };
    return searches;
}

struct SourceScanner::Impl {
    struct Scan {
        int number = 0;
        ScanResults found;  // UI thread only
        Update on_update;
        std::vector<std::thread> threads;

        void join() {
            for (std::thread& thread : threads)
                if (thread.joinable()) thread.join();
        }
    };
    using ScanAt = std::list<Scan>::iterator;

    // Runs search on a thread of its own and hands its result to field on the UI thread
    template <class Found>
    void search(ScanAt scan, std::function<Found()> look, std::optional<Found> ScanResults::* field) {
        scan->threads.emplace_back([this, scan, look = std::move(look), field, alive = std::weak_ptr<int>(alive)] {
            Found found;
            try {
                found = look();
            } catch (const std::exception&) {  // the searches log their problems
            }
            ui_thread::post([this, scan, field, alive, found = std::move(found)]() mutable {
                if (alive.expired()) return;
                scan->found.*field = std::move(found);
                report(scan);
            });
        });
    }

    void report(ScanAt scan) {
        const bool superseded = scan->number != newest;
        const ScanResults found = scan->found;
        const Update on_update = scan->on_update;
        if (found.complete()) {
            scan->join();  // they have nothing left to do
            scans.erase(scan);
        }
        if (on_update) on_update(found, superseded);
    }

    const ScanSearches searches;
    std::list<Scan> scans;
    int newest = 0;
    std::shared_ptr<int> alive = std::make_shared<int>(0);  // the scanner still exists. UI thread
};

SourceScanner::SourceScanner(ScanSearches searches) : impl_(new Impl{std::move(searches)}) {}

SourceScanner::~SourceScanner() {
    for (auto& scan : impl_->scans) scan.join();
}

void SourceScanner::start(std::vector<CaptureSource> skip_serial, Update on_update) {
    const auto scan = impl_->scans.emplace(impl_->scans.end());
    scan->number = ++impl_->newest;
    scan->on_update = std::move(on_update);
    impl_->search(scan, impl_->searches.uvc, &ScanResults::uvc);
    impl_->search(scan, impl_->searches.network, &ScanResults::network);
    impl_->search<std::vector<std::pair<std::string, std::string>>>(
        scan, [look = impl_->searches.serial, skip = std::move(skip_serial)] { return look(skip); }, &ScanResults::serial);
}

// ---- Which source is which eye

SourceKind source_kind(std::string_view value) {
    const std::string_view text = source_address::trimmed(value);
    if (text.substr(0, 4) == "uvc:" || is_number(text)) return SourceKind::Uvc;
    if (source_address::equals(text.substr(0, 3), "com") || text.substr(0, 4) == "/dev") return SourceKind::Serial;
    const CaptureSource source = std::string(text);
    if (is_frame_capture_source(source)) return SourceKind::Frame;
    if (is_psvr2_source(source)) return SourceKind::Psvr2;
    return text.find("://") != std::string_view::npos ? SourceKind::Network : SourceKind::Other;
}

std::vector<FoundSource> sources_from_scan(const SourceMap& map) {
    std::vector<FoundSource> found;
    for (const auto& [label, source] : map.entries())
        if (!label.empty()) found.push_back({label, source, source_kind(source)});
    std::stable_sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.kind < b.kind; });
    return found;
}

std::optional<EyeId> side_hint(const FoundSource& source) {
    const std::string text = lower(source.label + " " + source.value);
    const bool left = names(text, "left"), right = names(text, "right");
    if (left == right) return std::nullopt;
    return left ? EyeId::Left : EyeId::Right;
}

std::string source_label(const CaptureSource& source) {
    std::string text = source_text(source);
    if (is_psvr2_source(source)) return psvr2::kLabel;
    if (text.rfind("uvc:", 0) != 0) return text;
    std::string name = parse_uvc_named_source(text).first;
    return name.empty() ? text : name;
}

Assignment proposed_assignment(std::string_view headset, const std::vector<FoundSource>& sources) {
    if (headset == "frame") return {kFrameLeftSource, kFrameRightSource, true};
    if (headset == "psvr") {
        for (const FoundSource& source : sources)
            if (source.kind == SourceKind::Psvr2) return {source.value, source.value, true};
    }
    if (sources.empty()) return {};
    if (app_mode(headset) == "bigscreen") {
        // One camera sees both eyes
        std::vector<const FoundSource*> named;
        for (const FoundSource& source : sources) {
            const std::string label = lower(source.label);
            for (const char* name : {"bigeye", "bigscreen", "beyond"}) {
                if (label.find(name) == std::string::npos) continue;
                named.push_back(&source);
                break;
            }
        }
        if (named.size() == 1) return {named[0]->value, named[0]->value, true};
        if (sources.size() == 1) return {sources[0].value, sources[0].value, false};
        return {};
    }

    std::vector<const FoundSource*> lefts, rights, trackers;
    for (const FoundSource& source : sources) {
        const auto side = side_hint(source);
        if (side == EyeId::Left) lefts.push_back(&source);
        if (side == EyeId::Right) rights.push_back(&source);
        if (source.kind == SourceKind::Network || source.kind == SourceKind::Serial) trackers.push_back(&source);
    }
    if (lefts.size() == 1 && rights.size() == 1) return {lefts[0]->value, rights[0]->value, true};
    // EyeTrackVR's own trackers before any other webcam of the PC
    if (trackers.empty())
        for (const FoundSource& source : sources) trackers.push_back(&source);
    if (trackers.size() == 2) {
        const bool swapped = side_hint(*trackers[0]) == EyeId::Right || side_hint(*trackers[1]) == EyeId::Left;
        return {trackers[swapped ? 1 : 0]->value, trackers[swapped ? 0 : 1]->value, false};
    }
    if (trackers.size() == 1) {
        const auto side = side_hint(*trackers[0]);
        if (side == EyeId::Right) return {"", trackers[0]->value, true};
        return {trackers[0]->value, "", side == EyeId::Left};
    }
    return {lefts.size() == 1 ? lefts[0]->value : "", rights.size() == 1 ? rights[0]->value : "", false};
}

std::string_view app_mode(std::string_view headset) { return headset == "psvr" ? "bigscreen" : headset; }

std::string_view headset_model_variant(std::string_view headset) {
    if (headset == "etvr") return "ETVR";
    if (headset == "bigscreen") return "BSB";
    if (headset == "psvr") return "PSVR";
    return "";
}

bool has_capture_source(const Config& config) {
    return has_text(config.left_eye.capture_source) || has_text(config.right_eye.capture_source);
}

FirstRun first_run_action(const Config& config) {
    if (config.settings.gui_setup_wizard_done) return FirstRun::None;
    return has_capture_source(config) ? FirstRun::MarkDone : FirstRun::Open;
}

}  // namespace etvr
