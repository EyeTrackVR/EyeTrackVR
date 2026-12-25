#include "contrib/bundles.hpp"

#include <algorithm>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>

#include <fmt/format.h>

#include "contrib/python_json.hpp"
#include "contrib/unicode_text.hpp"
#include "platform/zip.hpp"

namespace etvr::contrib {
namespace {

namespace fs = paths::fs;

constexpr uint64_t kMaxJson = 65536, kMaxTimestamps = 64ull * 1024 * 1024;
constexpr uint64_t kInMemory = 4ull * 1024 * 1024;  // members up to this size are packed from memory
constexpr const char* kCorrupt = "Corrupt or unsupported archive";
constexpr const char* kTooLarge = "exceeds safe member/expanded-size limits";

bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_alnum(char c) { return is_digit(c) || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c | 0x20) : c; }
std::string lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](char c) { return lower(c); });
    return out;
}
bool ends_with(std::string_view text, std::string_view end) {
    return text.size() >= end.size() && text.substr(text.size() - end.size()) == end;
}
bool is_hex(std::string_view text, size_t size) {
    return text.size() == size && std::all_of(text.begin(), text.end(), [](char c) { return is_digit(c) || (c >= 'a' && c <= 'f'); });
}

// A name from an archive, for a message: cut, quoted and without anything that could change the line
std::string shown(std::string_view name) {
    std::string out = "'";
    for (const char32_t c : unicode::decode(unicode::prefix(unicode::to_valid(name), 80)))
        out += c == ' ' || (unicode::is_visible(c) && !unicode::is_space(c)) ? unicode::encode({&c, 1})
                                                                             : fmt::format("\\u{:04x}", static_cast<uint32_t>(c));
    return out + "'";
}

// v6_Abc123456_ then full_session_<eye>.avi or .mp4, <eye>_timestamps.txt or <eye>_<number>_<label>.png, in any case.
// The eye, or nullptr for any other name
const char* capture_eye(std::string_view text) {
    const std::string name = lower(text);
    std::string_view rest = name;
    const auto take = [&rest](std::string_view word) {
        if (rest.substr(0, word.size()) != word) return false;
        rest.remove_prefix(word.size());
        return true;
    };
    const auto take_all = [&rest](auto allowed) {
        const auto end = std::find_if_not(rest.begin(), rest.end(), allowed);
        const auto count = static_cast<size_t>(end - rest.begin());
        rest.remove_prefix(count);
        return count;
    };
    const auto take_eye = [&]() -> const char* { return take("left") ? "Left" : take("right") ? "Right" : nullptr; };
    if (!take("v") || !take_all(is_digit) || !take("_") || take_all(is_alnum) != 9 || !take("_")) return nullptr;
    if (take("full_session_")) {
        const char* eye = take_eye();
        return rest == ".avi" || rest == ".mp4" ? eye : nullptr;
    }
    const char* eye = take_eye();
    if (!eye || !take("_")) return nullptr;
    if (rest == "timestamps.txt") return eye;
    if (!take_all(is_digit) || !take("_") || !ends_with(rest, ".png")) return nullptr;
    rest.remove_suffix(4);
    const bool label =
        !rest.empty() && std::all_of(rest.begin(), rest.end(), [](char c) { return is_alnum(c) || c == '_' || c == '.' || c == '+' || c == '-'; });
    return label ? eye : nullptr;
}

bool is_issue_member(std::string_view name) {
    if (name == "description.txt") return true;
    if (name.substr(0, 4) != "log-" || !ends_with(name, ".txt") || name.size() < 9) return false;
    const std::string_view number = name.substr(4, name.size() - 8);
    return number == "10" || (number.size() == 1 && number[0] >= '1' && number[0] <= '9');
}

// ---- JSON records

Json parse_json(std::string_view text) {
    // nlohmann would skip a byte order mark, which Python refuses
    if (text.substr(0, 3) == "\xEF\xBB\xBF") throw Error("Invalid JSON");
    Json value = Json::parse(text, nullptr, false);
    if (value.is_discarded()) throw Error("Invalid JSON");
    return value;
}

template <class Names> bool has_exactly(const Json& value, const Names& names) {
    return value.is_object() && value.size() == std::size(names) &&
           std::all_of(std::begin(names), std::end(names), [&](const char* name) { return value.contains(name); });
}
bool has_only(const Json& value, std::initializer_list<const char*> names) {
    if (!value.is_object()) return false;
    for (const auto& [key, item] : value.items())
        if (std::find(names.begin(), names.end(), key) == names.end()) return false;
    return true;
}
bool is_text(const Json& value, std::string_view text) { return value.is_string() && value.get_ref<const std::string&>() == text; }
const Json& member(const Json& value, const char* name) {
    static const Json kNone;
    const auto found = value.find(name);
    return found == value.end() ? kNone : *found;
}
// An integer, not 1.0 or true, within the limits
bool is_integer(const Json& value, int64_t least, int64_t most) {
    if (value.is_number_unsigned() && value.get<uint64_t>() > static_cast<uint64_t>(INT64_MAX)) return false;
    return value.is_number_integer() && value.get<int64_t>() >= least && value.get<int64_t>() <= most;
}
// NaN is outside
bool is_number(const Json& value, double least, double most) {
    return value.is_number() && value.get<double>() >= least && value.get<double>() <= most;
}

// ---- Archives

uint64_t total_size(const std::vector<zip::Entry>& entries) {
    uint64_t total = 0;
    for (const zip::Entry& entry : entries) {
        if (entry.size > kMaxUnpacked || (total += entry.size) > kMaxUnpacked) return UINT64_MAX;
    }
    return total;
}

// A member never unpacks to more than its declared size, so the limits on that hold for the data too
void read_member(zip::Reader& archive, const zip::Entry& entry, const std::function<void(std::string_view)>& sink) {
    try {
        archive.read(entry, sink);
    } catch (const zip::Error&) {
        throw Error(kCorrupt);
    }
}
std::string read_member(zip::Reader& archive, const zip::Entry& entry, uint64_t most, const std::string& error) {
    if (entry.size > most) throw Error(error);
    std::string data;
    read_member(archive, entry, [&](std::string_view block) { data += block; });
    return data;
}
std::string read_member(zip::Reader& archive, const zip::Entry& entry, uint64_t most) {
    return read_member(archive, entry, most, shown(entry.name) + " is too large");
}

std::unique_ptr<zip::Reader> open_archive(const fs::path& path) {
    (void)fs::file_size(path);  // a missing file is a filesystem_error
    try {
        return std::make_unique<zip::Reader>(path);
    } catch (const zip::Error&) {
        throw Error(kCorrupt);
    }
}

// Reader hands data out and Writer asks for it, so a long member is unpacked on a thread of its own while the caller packs it
class Unpacker {
public:
    Unpacker(zip::Reader& archive, const zip::Entry& entry) : thread_([this, &archive, &entry] {
        std::exception_ptr error;
        try {
            read_member(archive, entry, [this](std::string_view block) { offer(block); });
        } catch (const Abandoned&) {
        } catch (...) {
            error = std::current_exception();
        }
        std::lock_guard lock(mutex_);
        error_ = error;
        done_ = true;
        changed_.notify_all();
    }) {}
    ~Unpacker() {
        {
            std::lock_guard lock(mutex_);
            abandoned_ = true;
        }
        changed_.notify_all();
        thread_.join();
    }
    Unpacker(const Unpacker&) = delete;
    Unpacker& operator=(const Unpacker&) = delete;

    // As Writer::add() wants it
    size_t read(char* buffer, size_t capacity) {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this] { return !block_.empty() || done_; });
        if (block_.empty()) {
            if (error_) std::rethrow_exception(error_);
            return 0;
        }
        const size_t count = block_.copy(buffer, capacity);
        block_.remove_prefix(count);
        if (block_.empty()) changed_.notify_all();
        return count;
    }

private:
    struct Abandoned {};

    void offer(std::string_view block) {
        std::unique_lock lock(mutex_);
        block_ = block;
        changed_.notify_all();
        changed_.wait(lock, [this] { return block_.empty() || abandoned_; });
        if (abandoned_) throw Abandoned();
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    std::string_view block_;
    std::exception_ptr error_;
    bool done_ = false, abandoned_ = false;
    std::thread thread_;  // last: it uses the others
};

// Runs work(writer). A failed write is a filesystem_error
template <class Work> void write_archive(const fs::path& destination, Work work) {
    try {
        zip::Writer writer(destination);
        work(writer);
        writer.finish();
    } catch (const zip::Error&) {
        throw fs::filesystem_error("cannot write", destination, std::make_error_code(std::errc::io_error));
    }
}

// The bytes of the line end that text starts with, by the rules of str.splitlines(), or 0
size_t line_end(std::string_view text) {
    const char c = text[0];
    if (text.substr(0, 2) == "\r\n" || text.substr(0, 2) == "\xC2\x85") return 2;
    if (text.substr(0, 3) == "\xE2\x80\xA8" || text.substr(0, 3) == "\xE2\x80\xA9") return 3;
    return (c >= '\n' && c <= '\r') || (c >= '\x1c' && c <= '\x1e') ? 1 : 0;
}

// Without the line that says when it was recorded. The other lines are joined by "\n"
std::string clean_timestamps(std::string_view text) {
    if (!unicode::is_utf8(text)) throw Error("Text is not valid UTF-8");
    std::string out;
    const char* separator = "";
    while (!text.empty()) {
        size_t size = 0, end = 0;
        while (size < text.size() && (end = line_end(text.substr(size))) == 0) ++size;
        const std::string_view line = text.substr(0, size);
        text.remove_prefix(size + end);
        constexpr std::string_view kRecorded = "# Recorded on:";
        if (line.substr(0, kRecorded.size()) == kRecorded) continue;
        out += separator;
        out += line;
        separator = "\n";
    }
    return out;
}

// ---- Inspecting

void check_text(zip::Reader& archive, const zip::Entry& entry, uint64_t most) {
    const std::string data = read_member(archive, entry, most, "Text member too large: " + shown(entry.name));
    if (!unicode::is_utf8(data)) throw Error("Text is not valid UTF-8");
    if (data.find('\0') != std::string::npos) throw Error("Binary data in text member: " + shown(entry.name));
}

void check_capture(zip::Reader& archive, const zip::Entry& entry, EyeSummary& eye, const Checkpoint& check) {
    const std::string name = lower(entry.name);
    if (ends_with(name, ".txt")) {
        check_text(archive, entry, kMaxTimestamps);
        eye.timestamps = true;
        return;
    }
    // Unpacked whole, as that checks its size and CRC
    std::string header;
    read_member(archive, entry, [&](std::string_view block) {
        if (check) check();
        if (header.size() < 32) header += block.substr(0, 32 - header.size());
    });
    const std::string_view head = header;
    const auto at = [&](size_t offset, std::string_view magic) { return head.size() >= offset && head.substr(offset, magic.size()) == magic; };
    if (ends_with(name, ".png")) {
        if (head.size() < 24 || !at(0, "\x89PNG\r\n\x1a\n") || !at(12, "IHDR")) throw Error("Invalid PNG frame: " + shown(entry.name));
        std::array<int, 2> size{};
        for (size_t side = 0; side < 2; ++side) {
            uint32_t value = 0;
            for (size_t i = 0; i < 4; ++i) value = value << 8 | static_cast<uint8_t>(head[16 + 4 * side + i]);
            if (value < 1 || value > static_cast<uint32_t>(kMaxFrameSide)) throw Error("Implausible frame dimensions: " + shown(entry.name));
            size[side] = static_cast<int>(value);
        }
        ++eye.frames;
        if (std::find(eye.frame_sizes.begin(), eye.frame_sizes.end(), size) == eye.frame_sizes.end()) eye.frame_sizes.push_back(size);
        return;
    }
    const bool avi = ends_with(name, ".avi") && at(0, "RIFF") && at(8, "AVI ");
    const bool mp4 = ends_with(name, ".mp4") && at(4, "ftyp");
    if (!avi && !mp4) throw Error("Invalid video container: " + shown(entry.name));
    ++eye.videos;
    eye.video_bytes += entry.size;
}

}  // namespace

const char* kind_name(Kind kind) { return kind == Kind::Dataset ? "dataset" : "issue"; }

std::optional<Kind> parse_kind(std::string_view name) {
    if (name == "dataset") return Kind::Dataset;
    if (name == "issue") return Kind::Issue;
    return std::nullopt;
}

std::string clean_hmd(std::string_view utf8) {
    std::u32string line;
    bool gap = false;
    for (const char32_t c : unicode::nfc(unicode::decode(utf8))) {
        if (unicode::is_space(c) || c < 0x20 || (c >= 0x7F && c < 0xA0)) {  // the separators and category Cc
            gap = !line.empty();
        } else if (unicode::is_visible(c)) {
            if (gap) line += U' ';
            gap = false;
            line += c;
        }
    }
    if (line.empty() || line.size() > static_cast<size_t>(kMaxHmd)) throw Error(fmt::format("Enter your HMD in 1 to {} characters", kMaxHmd));
    return unicode::encode(line);
}

bool is_capture_member(std::string_view name) { return capture_eye(name) != nullptr; }

void check_submission(const Json& value) {
    static constexpr const char* kDatasetFields[] = {"schema", "id", "kind", "terms_version", "terms_sha256", "hmd"};
    static constexpr const char* kIssueFields[] = {"schema", "id", "kind", "terms_version", "terms_sha256"};
    const bool dataset = value.is_object() && is_text(member(value, "kind"), "dataset");
    const bool issue = value.is_object() && is_text(member(value, "kind"), "issue");
    const auto text = [&](const char* name) -> std::string_view {
        const Json& field = member(value, name);
        return field.is_string() ? std::string_view(field.get_ref<const std::string&>()) : std::string_view();
    };
    if (!(dataset ? has_exactly(value, kDatasetFields) : issue && has_exactly(value, kIssueFields)) || text("schema") != kSubmissionSchema ||
        !is_hex(text("id"), 32) || text("terms_version").empty() || unicode::length(text("terms_version")) > 100 ||
        !is_hex(text("terms_sha256"), 64))
        throw Error("Invalid submission record");
    if (dataset && (!value["hmd"].is_string() || clean_hmd(text("hmd")) != text("hmd"))) throw Error("Invalid HMD description in submission record");
}

std::string submission_record(std::string_view sid, Kind kind, std::string_view terms_version, std::string_view terms_sha256,
                              std::optional<std::string_view> hmd) {
    Json value = {{"schema", kSubmissionSchema},
                  {"id", sid},
                  {"kind", kind_name(kind)},
                  {"terms_version", terms_version},
                  {"terms_sha256", terms_sha256}};
    if (kind == Kind::Dataset) value["hmd"] = clean_hmd(hmd.value_or(""));
    check_submission(value);
    return python_dumps(value, false);
}

void check_manifest(const Json& value) {
    if (!has_only(value, {"schema", "image_coordinate_frame", "eyes", "dilation_reference", "gaze_range_degrees"}))
        throw Error("Unexpected capture manifest fields");
    if (!is_text(member(value, "schema"), kCaptureSchema)) throw Error("Unsupported capture manifest schema");
    if (value.contains("image_coordinate_frame") && !is_text(value["image_coordinate_frame"], "raw_camera"))
        throw Error("Unexpected coordinate frame");
    if (value.contains("eyes")) {
        const Json& eyes = value["eyes"];
        if (!eyes.is_array() || eyes.size() > 2) throw Error("Invalid eye metadata");
        for (const Json& eye : eyes) {
            if (!has_only(eye, {"eye", "camera_rotation_degrees"}) ||
                !(is_text(member(eye, "eye"), "Left") || is_text(member(eye, "eye"), "Right")) ||
                !is_integer(member(eye, "camera_rotation_degrees"), -360, 360))
                throw Error("Unexpected eye metadata");
        }
    }
    if (const Json& dilation = member(value, "dilation_reference"); !dilation.is_null()) {
        static constexpr const char* kFields[] = {"target_type", "backdrop_gray_8bit", "adaptation_seconds", "frames_per_phase"};
        static constexpr const char* kGrays[] = {"dim", "bright"};
        if (!has_exactly(dilation, kFields)) throw Error("Unexpected dilation metadata");
        const Json& gray = dilation["backdrop_gray_8bit"];
        if (!is_text(dilation["target_type"], "illumination_phase_only") || !has_exactly(gray, kGrays) || !is_integer(gray["dim"], 0, 255) ||
            !is_integer(gray["bright"], 0, 255) || !is_number(dilation["adaptation_seconds"], 0, 60) ||
            !is_integer(dilation["frames_per_phase"], 1, 1000))
            throw Error("Invalid dilation metadata");
    }
    // Where the overlay drew the dots on this headset
    if (const Json& gaze = member(value, "gaze_range_degrees"); !gaze.is_null()) {
        static constexpr const char* kFields[] = {"yaw", "top", "bottom", "centre"};
        if (!has_exactly(gaze, kFields) || !is_number(gaze["yaw"], 5, 89) || !is_number(gaze["bottom"], -89, 89) ||
            !is_number(gaze["centre"], -89, 89) || !is_number(gaze["top"], -89, 89) ||
            !(gaze["bottom"].get<double>() < gaze["centre"].get<double>() && gaze["centre"].get<double>() < gaze["top"].get<double>()))
            throw Error("Invalid gaze range metadata");
    }
}

void dataset_bundle(const fs::path& source, const fs::path& destination, std::string_view submission, const Checkpoint& check) {
    const auto archive = open_archive(source);
    std::vector<zip::Entry> entries;
    for (const zip::Entry& entry : archive->entries())
        if (!entry.directory) entries.push_back(entry);
    if (entries.empty() || entries.size() > static_cast<size_t>(kMaxMembers) || total_size(entries) > kMaxUnpacked)
        throw Error(std::string("Capture archive ") + kTooLarge);
    check_submission(parse_json(submission));

    write_archive(destination, [&](zip::Writer& target) {
        target.add("submission.json", submission);
        std::set<std::string> names;
        bool manifest = false;
        for (const zip::Entry& entry : entries) {
            if (check) check();
            std::string path = entry.name;
            std::replace(path.begin(), path.end(), '\\', '/');
            std::string name;
            for (size_t start = 0; start != std::string::npos;) {
                const size_t slash = path.find('/', start);
                name = path.substr(start, slash == std::string::npos ? slash : slash - start);
                if (name.empty() || name == "." || name == "..") throw Error("Unsafe archive path");
                start = slash == std::string::npos ? slash : slash + 1;
            }
            if (path.find(':') != std::string::npos) throw Error("Unsafe archive path");
            if (entry.symlink) throw Error("Archive symlinks are not accepted");
            // Only known capture files, and never a path from the user's computer
            if (!names.insert(name).second) throw Error("Duplicate archive member");
            if (name == "capture_manifest.json") {
                const Json value = parse_json(read_member(*archive, entry, kMaxJson));
                check_manifest(value);
                target.add(name, python_dumps(value));
                manifest = true;
            } else if (!is_capture_member(name)) {
                throw Error("Unrecognized capture member: " + shown(name) + "; export a clean capture ZIP");
            } else if (ends_with(name, "_timestamps.txt")) {
                target.add(name, clean_timestamps(read_member(*archive, entry, kMaxTimestamps)));
            } else if (entry.size <= kInMemory) {
                target.add(name, read_member(*archive, entry, kInMemory));
            } else {
                Unpacker unpacker(*archive, entry);
                target.add(name, entry.size, [&](char* buffer, size_t capacity) {
                    if (check) check();
                    return unpacker.read(buffer, capacity);
                });
            }
        }
        if (!manifest) throw Error("Capture manifest is required; legacy import needs separate review");
    });
}

void issue_bundle(std::string_view description, const std::vector<fs::path>& logs, const fs::path& destination, std::string_view submission) {
    if (unicode::strip(description).empty() || unicode::length(description) > static_cast<size_t>(kMaxDescription))
        throw Error(fmt::format("Issue description must contain 1 to {} characters", kMaxDescription));
    if (logs.size() > static_cast<size_t>(kMaxIssueLogs)) throw Error("Attach at most 10 explicit text log files");
    check_submission(parse_json(submission));

    write_archive(destination, [&](zip::Writer& archive) {
        archive.add("submission.json", submission);
        archive.add("description.txt", redact(description));
        uint64_t total = description.size();
        for (size_t i = 0; i < logs.size(); ++i) {
            total += fs::file_size(logs[i]);
            if (total > kMaxIssueBytes) throw Error("Issue report exceeds 8 MiB before encryption");
            const std::string raw = paths::read_file(logs[i]);
            if (!unicode::is_utf8(raw) || raw.find('\0') != std::string::npos) throw Error("Only UTF-8 text logs are accepted");
            // "\n" line ends, as a text file reads in Python
            std::string text;
            text.reserve(raw.size());
            for (size_t at = 0; at < raw.size(); ++at) {
                if (raw[at] != '\r') text += raw[at];
                else if (at + 1 == raw.size() || raw[at + 1] != '\n') text += '\n';
            }
            archive.add(fmt::format("log-{}.txt", i + 1), redact(text));
        }
    });
}

BundleSummary inspect_bundle(const fs::path& path, Kind kind, const Checkpoint& check) {
    BundleSummary summary;
    summary.kind = kind;
    const bool dataset = kind == Kind::Dataset;
    const auto archive = open_archive(path);
    const auto& entries = archive->entries();
    if (entries.empty() || entries.size() > static_cast<size_t>(kMaxMembers) + 2 || total_size(entries) > kMaxUnpacked)
        throw Error(std::string("Archive ") + kTooLarge);
    std::set<std::string_view> names;
    for (const zip::Entry& entry : entries) {
        const std::string& name = entry.name;
        if (names.count(name) || entry.directory || name.find_first_of("/\\:") != std::string::npos || entry.symlink)
            throw Error("Unsafe or duplicate archive member: " + shown(name));
        if (entry.encrypted || (entry.method != 0 && entry.method != 8)) throw Error("Unsupported archive member encoding: " + shown(name));
        names.insert(name);
        const char* eye = dataset ? capture_eye(name) : nullptr;
        if (name == "submission.json") {
            summary.submission = parse_json(read_member(*archive, entry, kMaxJson));
            check_submission(summary.submission);
        } else if (dataset && name == "capture_manifest.json") {
            summary.manifest = parse_json(read_member(*archive, entry, kMaxJson));
            check_manifest(summary.manifest);
        } else if (eye) {
            check_capture(*archive, entry, summary.eyes[eye], check);
        } else if (!dataset && is_issue_member(name)) {
            check_text(*archive, entry, kMaxIssueBytes);
        } else {
            throw Error("Unexpected archive member: " + shown(name));
        }
        ++summary.members;
        summary.unpacked += entry.size;
    }
    if (summary.submission.is_null() || summary.submission["kind"] != kind_name(kind))
        throw Error("Missing or mismatched encrypted submission record");
    if (!dataset) {
        if (!names.count("description.txt")) throw Error("Issue description is required");
        return summary;
    }
    if (summary.manifest.is_null()) throw Error("Capture manifest is required");
    const auto recorded = [](const auto& eye) { return eye.second.frames > 0 || eye.second.videos > 0; };
    if (std::none_of(summary.eyes.begin(), summary.eyes.end(), recorded)) throw Error("Capture contains no frames or recordings");
    return summary;
}

}  // namespace etvr::contrib
