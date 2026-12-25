#include "camera/psvr2_toolkit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <fstream>
#include <stdexcept>

#include "camera/byte_order.hpp"
#include "camera/source_address.hpp"
#include "core/clock.hpp"
#include "core/log.hpp"

namespace etvr {
namespace {

const log::Logger logger("psvr2_toolkit");

constexpr double kPollS = 0.002;
constexpr const char* kFolderNote = "psvr2tk_capi_path.txt";

bool take_prefix(std::string_view& text, std::string_view prefix) {
    if (!source_address::equals(text.substr(0, prefix.size()), prefix)) return false;
    text.remove_prefix(prefix.size());
    return true;
}

}  // namespace

bool is_psvr2_source(const CaptureSource& source) { return source_address::after_scheme(source, psvr2::kSource).has_value(); }

namespace psvr2 {

// ---- Filling the source in for PSVR2 mode

bool is_psvr2_mode(const Settings& settings) {
    std::string_view variant = settings.gui_model_variant;
    return settings.gui_setup_mode == "bigscreen" && take_prefix(variant, "psvr");
}

bool replaceable(const CaptureSource& source) {
    const std::string address = source_text(source);
    std::string_view text = source_address::trimmed(address);
    if (text.empty()) return true;
    // http(s)://, then the address of a tracker's own page: etvr*.local or this PC
    if (!take_prefix(text, "http://")) take_prefix(text, "https://");
    if (!text.empty() && text.back() == '/') text.remove_suffix(1);
    if (source_address::equals(text, "127.0.0.1") || source_address::equals(text, "localhost")) return true;
    constexpr std::string_view kDomain = ".local";
    if (!take_prefix(text, "etvr") || text.size() < kDomain.size()) return false;
    const std::string_view rest = text.substr(0, text.size() - kDomain.size());
    return source_address::equals(text.substr(rest.size()), kDomain) && std::all_of(rest.begin(), rest.end(), [](char c) {
               const auto byte = static_cast<unsigned char>(c);
               return byte >= 0x80 || std::isalnum(byte) || c == '_' || c == '-';
           });
}

std::vector<std::pair<std::string, std::string>> dropdown_sources(bool is_supported) {
    if (!is_supported) return {};
    return {{kLabel, kSource}};
}

std::vector<std::string> dropdown_labels(const Settings& settings, bool is_supported) {
    std::vector<std::string> labels;
    if (!is_psvr2_mode(settings)) return labels;
    for (auto& [label, source] : dropdown_sources(is_supported)) labels.push_back(std::move(label));
    return labels;
}

bool wants_autofill(const Config& config, bool is_supported) {
    // Bigscreen mode runs on the left source alone
    return is_supported && is_psvr2_mode(config.settings) && replaceable(config.left_eye.capture_source);
}

bool fix_saved_source(ConfigStore& store, bool is_supported) {
    const auto config = store.get();
    const CaptureSource& source = config->left_eye.capture_source;
    if (!wants_autofill(*config, is_supported)) return false;
    if (!has_source(source) && !config->settings.gui_setup_wizard_done) return false;  // the setup wizard opens and fills it in
    logger.info("PSVR2 mode: using the PSVR2 Toolkit's eye cameras instead of {}",
                std::holds_alternative<std::monostate>(source) ? "None" : "'" + source_text(source) + "'");
    try {
        store.edit([](Config& change) { change.left_eye.capture_source = change.right_eye.capture_source = std::string(kSource); }, true);
    } catch (const std::exception& e) {
        logger.warning("Could not save the PSVR2 camera source: {}", e.what());
    }
    return true;
}

// ---- The Toolkit's shared memory

Header parse_header(std::string_view raw) {
    if (raw.size() < kPackedHeaderBytes) throw std::invalid_argument("a cut off picture header");
    using byte_order::load_le;
    Header header;
    header.magic[0] = raw[0];
    header.magic[1] = raw[1];
    header.version = load_le<uint16_t>(raw.data() + 2);
    header.total_size = load_le<uint32_t>(raw.data() + 4);
    header.headset_time_us = load_le<uint32_t>(raw.data() + 8);
    header.unknown = load_le<uint32_t>(raw.data() + 12);
    header.type = load_le<uint16_t>(raw.data() + 16);
    return header;
}

std::string header_problem(const Header& header) {
    if (header.magic[0] == 'V' && header.magic[1] == 'I' && header.type == kEyePictureType) return "";
    std::string magic;
    for (const char c : header.magic) {
        const auto byte = static_cast<unsigned char>(c);
        magic += byte >= 0x20 && byte < 0x7F ? std::string(1, c) : fmt::format("\\x{:02x}", byte);
    }
    return fmt::format("unknown picture header (magic b'{}', version {}, type {})", magic, header.version, header.type);
}

bool picture_intact(uint32_t count, uint32_t count_after) { return count_after - count < kSlots - 1; }

bool toolkit_installed(const std::vector<std::string>& temp_folders, const std::function<bool(const std::string&)>& is_folder) {
    for (const std::string& temp : temp_folders) {
        if (temp.empty()) continue;
        try {
            std::ifstream file(paths::from_utf8(temp) / kFolderNote, std::ios::binary);
            std::array<char, 1024> note;
            file.read(note.data(), note.size());
            const std::string folder(source_address::trimmed({note.data(), static_cast<size_t>(file.gcount())}));
            // A folder on this PC only: looking at \\server\share would sign in to it
            const bool local = folder.size() >= 3 && source_address::lower(folder[0]) >= 'a' && source_address::lower(folder[0]) <= 'z' &&
                               folder[1] == ':' && (folder[2] == '\\' || folder[2] == '/');
            if (local && folder.find('\0') == std::string::npos && is_folder(folder)) return true;
        } catch (const std::exception&) {  // a name this system can't have
        }
    }
    return false;
}

bool toolkit_installed() {
    return toolkit_installed({paths::env("TMP"), paths::env("TEMP")}, [](const std::string& folder) {
        std::error_code error;
        return paths::fs::is_directory(paths::from_utf8(folder), error);
    });
}

}  // namespace psvr2

struct Psvr2Reader::Impl {
    const Psvr2ReaderDeps deps;
    std::unique_ptr<SharedMemory> memory;
    double retry_at = 0.0;
    uint32_t seen = 0;  // picture counter last looked at
    uint32_t gaze_seen = 0;
    double last_new = 0.0;
    std::string bad_header;
    bool size_noted = false;
    bool arriving = false;
    Psvr2Problem problem = Psvr2Problem::None;

    explicit Impl(Psvr2ReaderDeps given) : deps(std::move(given)) {}

    void attach(double now) {
        retry_at = now + deps.retry_s;
        if (!deps.is_supported) return report(Psvr2Problem::NotSupported, "the PSVR2 Toolkit runs on Windows only");
        std::error_code error;
        auto opened = deps.open_memory(error);
        if (!opened) {
            if (error == std::errc::no_such_file_or_directory) {
                if (deps.installed()) {
                    report(Psvr2Problem::NotRunning, "the Toolkit is installed, but its SteamVR driver is not running");
                } else {
                    report(Psvr2Problem::NoToolkit, "no sign of the Toolkit (version 1.0.0 or newer) on this PC");
                }
            } else if (error == std::errc::permission_denied) {
                report(Psvr2Problem::Blocked,
                       fmt::format("Windows refused its shared memory; is SteamVR running as administrator? ({})", error.message()));
            } else {
                report(Psvr2Problem::NotRunning, fmt::format("could not open its shared memory ({})", error.message()));
            }
            return;
        }
        if (opened->size() < psvr2::kImagesEnd) {
            report(Psvr2Problem::Incompatible,
                   fmt::format("its shared memory has {} bytes, at least {} expected", opened->size(), psvr2::kImagesEnd));
            return;
        }
        memory = std::move(opened);
        // A picture already there may be old: another app can keep a stopped driver's memory
        seen = memory->load_u32(psvr2::kImageCounter);
        gaze_seen = memory->load_u32(psvr2::kGazeCounter);
        last_new = now;
        bad_header.clear();
    }

    std::optional<Psvr2Picture> newest() {
        const uint32_t count = memory->load_u32(psvr2::kImageCounter);
        if (count == seen) return std::nullopt;
        seen = count;
        if (count == 0) return std::nullopt;  // the driver restarted
        const size_t slot = psvr2::kImages + (count - 1) % psvr2::kSlots * psvr2::kSlotBytes;
        std::array<char, psvr2::kPackedHeaderBytes> raw;
        memory->read(slot, raw.data(), raw.size());
        Psvr2Picture picture{cv::Mat(psvr2::kHeight, psvr2::kWidth, CV_8UC1), 0.0};
        memory->read(slot + psvr2::kHeaderBytes, picture.gray.data, picture.gray.total());
        picture.capture_ts = now_s();
        std::atomic_thread_fence(std::memory_order_acquire);
        if (!psvr2::picture_intact(count, memory->load_u32(psvr2::kImageCounter))) return std::nullopt;
        const psvr2::Header header = psvr2::parse_header({raw.data(), raw.size()});
        bad_header = psvr2::header_problem(header);
        if (!bad_header.empty()) return std::nullopt;
        last_new = now_s();
        gaze_seen = memory->load_u32(psvr2::kGazeCounter);
        note_arriving(header);
        return picture;
    }

    void note_arriving(const psvr2::Header& header) {
        if (!arriving) {
            logger.info("PSVR2 Toolkit: eye pictures arriving ({} bytes of shared memory, header version {}, picture size {})", memory->size(),
                        header.version, header.total_size);
        }
        if (header.total_size != psvr2::kPictureBytes && !size_noted) {
            // The Toolkit's own viewer ignores this field, and its meaning isn't documented
            size_noted = true;
            logger.warning("PSVR2 Toolkit: the eye pictures say {} bytes, {} expected", header.total_size, psvr2::kPictureBytes);
        }
        arriving = true;
        problem = Psvr2Problem::None;
    }

    // No usable picture for a while: say why, let go and start over
    void give_up() {
        const bool gaze_moves = memory->load_u32(psvr2::kGazeCounter) != gaze_seen;
        memory.reset();
        retry_at = now_s() + deps.retry_s;
        if (!bad_header.empty()) {
            report(Psvr2Problem::Incompatible, bad_header);
        } else if (gaze_moves) {
            report(Psvr2Problem::NoPictures, "gaze readings arrive but no eye pictures; the headset is probably not jailbroken");
        } else {
            report(Psvr2Problem::NoPictures, "neither gaze readings nor eye pictures arrive; the headset may be off or not worn");
        }
    }

    void report(Psvr2Problem found, std::string_view detail) {
        arriving = false;
        if (found == problem) return;
        logger.warning("No PSVR2 eye pictures: {}", detail);
        problem = found;
    }
};

Psvr2Reader::Psvr2Reader(Psvr2ReaderDeps deps) : impl_(std::make_unique<Impl>(std::move(deps))) {}
Psvr2Reader::~Psvr2Reader() = default;

Psvr2Problem Psvr2Reader::problem() const { return impl_->problem; }

std::optional<Psvr2Picture> Psvr2Reader::read(double timeout_s, const Event& cancelled) {
    const double deadline = now_s() + timeout_s;
    while (!cancelled.is_set()) {
        double now = now_s();
        if (!impl_->memory && now >= impl_->retry_at) impl_->attach(now);
        if (impl_->memory) {
            if (auto picture = impl_->newest()) return picture;
            if (now_s() - impl_->last_new >= impl_->deps.quiet_s) impl_->give_up();
        }
        now = now_s();
        if (now >= deadline) break;
        cancelled.wait_for(impl_->memory ? kPollS : std::max(kPollS, std::min(deadline, impl_->retry_at) - now));
    }
    return std::nullopt;
}

}  // namespace etvr
