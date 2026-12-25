// What the self-test finds on this PC; the checks are in gaze_selftest.cpp
#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <regex>

#include "platform/bundle_paths.hpp"
#include "platform/named_mutex.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/registry.hpp"
#include "platform/shared_memory.hpp"
#include "vr/gaze_selftest.hpp"
#include "vr/json_text.hpp"
#include "vr/openvr_loader.hpp"
#include "vr/openxr_layer_registration.hpp"
#include "vr/path_text.hpp"
#include "vr/steamvr_driver_registration.hpp"

namespace etvr {
namespace {

namespace fs = std::filesystem;

// The writer may be in the middle of an update
std::optional<gaze_shm::GazeSample> read_consistent(const SharedMemory& memory, int tries, double pause_s) {
    for (int i = 0; i < tries; ++i) {
        if (auto sample = gaze_shm::read(memory.data())) return sample;
        sleep_s(pause_s);
    }
    return std::nullopt;
}

}  // namespace

GazeBlockReader::GazeBlockReader(std::string memory_name, std::string mutex_name, std::function<double()> clock)
    : memory_name_(std::move(memory_name)), mutex_name_(std::move(mutex_name)), clock_(std::move(clock)) {}
GazeBlockReader::~GazeBlockReader() = default;

std::optional<gaze_shm::GazeSample> GazeBlockReader::read() {
    const double now = clock_();
    if (!memory_) {
        if (now < next_open_) return std::nullopt;
        next_open_ = now + kReopenS;
        // Other readers keep the block of a closed EyeTrackVR alive on Windows
        if (NamedMutex::exists(mutex_name_) == false) return std::nullopt;
        std::error_code ec;
        memory_ = SharedMemory::open(memory_name_, gaze_shm::kSize, ec);
        if (!memory_) return std::nullopt;
        stale_since_.reset();
    }
    std::optional<gaze_shm::GazeSample> sample = read_consistent(*memory_, 8, 0);
    if (sample && sample->sample_count != count_) {
        count_ = sample->sample_count;
        stale_since_.reset();
    } else if (!stale_since_) {
        stale_since_ = now;
    } else if (now - *stale_since_ > kStaleS) {
        close();
        next_open_ = 0;
    }
    return sample;
}

void GazeBlockReader::close() { memory_.reset(); }

namespace gaze_selftest {
namespace {

// Folders listed under a key ("log", "config") of openvrpaths.vrpath
std::vector<fs::path> openvr_dirs(const std::optional<fs::path>& paths_file, const char* key) {
    std::vector<fs::path> folders;
    const auto data = paths_file ? steamvr_driver::read_openvrpaths(*paths_file) : std::nullopt;
    if (!data || !data->is_object()) return folders;
    if (const auto found = data->find(key); found != data->end() && found->is_array()) {
        for (const auto& folder : *found) {
            if (folder.is_string()) folders.push_back(paths::from_utf8(folder.get<std::string>()));
        }
    }
    return folders;
}

// SteamVR's own switch for this driver (Manage Add-ons, safe mode)
std::string steamvr_driver_setting(const std::vector<fs::path>& config_dirs) {
    for (const fs::path& folder : config_dirs) {
        Json data;
        try {
            data = Json::parse(paths::read_file(folder / "steamvr.vrsettings"));
        } catch (const std::exception&) {
            continue;
        }
        const std::string name = std::string("driver_") + steamvr_driver::kDriverName;
        const Json section = data.is_object() ? data.value(name, Json()) : Json();
        const auto is = [&](const char* key, bool value) {
            const auto found = section.find(key);
            return found != section.end() && *found == value;
        };
        if (!section.is_object()) return "";
        return is("blocked_by_safe_mode", true) ? "blocked_by_safe_mode" : is("enable", false) ? "disabled" : "";
    }
    return "";
}

// Steam's folders, for when openvrpaths.vrpath doesn't name its logs
std::vector<fs::path> steam_dirs() {
    if constexpr (os::kIsWindows) {
        const auto steam = system_registry().get_string(Registry::Root::CurrentUser, "Software\\Valve\\Steam", "SteamPath");
        return steam ? std::vector<fs::path>{paths::from_utf8(*steam)} : std::vector<fs::path>{};
    }
    const fs::path home = paths::home_dir();
    return {home / ".steam/steam", home / ".local/share/Steam", home / ".var/app/com.valvesoftware.Steam/.local/share/Steam"};
}

std::string_view strip_end(std::string_view text) {
    const size_t end = text.find_last_not_of(" \t\r\n\v\f");
    return end == std::string_view::npos ? std::string_view() : text.substr(0, end + 1);
}
std::string_view strip(std::string_view text) {
    text = strip_end(text);
    const size_t start = text.find_first_not_of(" \t\r\n\v\f");
    return start == std::string_view::npos ? std::string_view() : text.substr(start);
}

std::vector<std::string_view> lines_of(std::string_view text) {
    std::vector<std::string_view> lines;
    while (!text.empty()) {
        const size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        lines.push_back(line);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    }
    return lines;
}

// "vrserver 2.18.4 startup with PID="
bool starts_session(std::string_view line) {
    constexpr std::string_view kServer = "vrserver ", kStartup = " startup with PID=";
    const size_t startup = line.find(kStartup);
    if (startup == std::string_view::npos || startup == 0) return false;
    const size_t space = line.rfind(' ', startup - 1);
    if (space == std::string_view::npos || space + 1 == startup || space + 1 < kServer.size()) return false;
    return line.substr(space + 1 - kServer.size(), kServer.size()) == kServer;
}

// The text of a line of our driver, which SteamVR puts after "<time> [Info] - eyetrackvr: "
std::optional<std::string_view> driver_message(std::string_view line) {
    static const std::string kPrefix = std::string(steamvr_driver::kDriverName) + ": ";
    for (size_t at = line.find(kPrefix); at != std::string_view::npos; at = line.find(kPrefix, at + 1)) {
        if (at == 0 || (at >= 3 && line.substr(at - 3, 3) == " - ")) return strip_end(line.substr(at + kPrefix.size()));
    }
    return std::nullopt;
}

bool names_driver(std::string_view line) {
    static const std::string kName = std::string("driver ") + steamvr_driver::kDriverName;
    const std::string lower = path_text::lower(line);
    const auto in_word = [&](size_t at) {
        const char c = at < lower.size() ? lower[at] : ' ';
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    };
    for (size_t at = lower.find(kName); at != std::string::npos; at = lower.find(kName, at + 1)) {
        if ((at == 0 || !in_word(at - 1)) && !in_word(at + kName.size())) return true;
    }
    return false;
}

bool begins(std::string_view text, std::string_view with) { return text.substr(0, with.size()) == with; }
bool contains(std::string_view text, std::string_view part) { return text.find(part) != std::string_view::npos; }
int number(const std::string& digits) { return static_cast<int>(std::strtol(digits.c_str(), nullptr, 10)); }

}  // namespace

GazeBlock read_gaze_block(const std::string& memory_name) {
    GazeBlock block;
    if (!gaze_shm::clock_id()) {
        block.where = fmt::format("not supported on {}", os::platform_name());
        return block;
    }
    block.where = memory_name;
    std::error_code ec;
    const auto memory = SharedMemory::open(memory_name, gaze_shm::kSize, ec);
    block.exists = memory || ec != std::errc::no_such_file_or_directory;
    if (memory) block.sample = read_consistent(*memory, 50, 0.002);
    return block;
}

DriverState driver_state() { return driver_state(steamvr_driver::expected_driver_dir(), steamvr_driver::openvrpaths_file()); }

DriverState driver_state(const fs::path& expected_dir, const std::optional<fs::path>& paths_file) {
    DriverState state;
    std::error_code ec;
    state.expected_dir = expected_dir;
    state.binary_relpath = steamvr_driver::binary_relpath();
    state.has_manifest = fs::is_regular_file(expected_dir / steamvr_driver::kManifest, ec);
    state.has_binary = fs::is_regular_file(expected_dir / state.binary_relpath, ec);
    state.paths_file = paths_file;
    if (paths_file) {
        state.registered = steamvr_driver::registered_entries(paths_file);
        state.steamvr_setting = steamvr_driver_setting(openvr_dirs(paths_file, "config"));
    }
    return state;
}

LayerState layer_state() {
    LayerState state;
    const auto bundled = openxr_layer::bundled_layer_dir();
    state.expected_dir = openxr_layer::expected_layer_dir();
    state.bundled = bundled.has_value();
    state.installed = bundled && openxr_layer::is_installed(*bundled);
    state.entries = openxr_layer::installed_entries();
    return state;
}

LogTail find_vrserver_log() { return find_vrserver_log(steamvr_driver::openvrpaths_file(), steam_dirs()); }

LogTail find_vrserver_log(const std::optional<fs::path>& paths_file, const std::vector<fs::path>& steam_dirs) {
    std::vector<fs::path> folders = openvr_dirs(paths_file, "log");
    for (const fs::path& config : openvr_dirs(paths_file, "config")) {
        folders.push_back((config.has_filename() ? config : config.parent_path()).parent_path() / "logs");
    }
    for (const fs::path& steam : steam_dirs) folders.push_back(steam / "logs");
    LogTail tail;
    for (const fs::path& folder : folders) {
        const fs::path file = folder / "vrserver.txt";
        const std::string text = path_text::native_text(file);
        if (std::find(tail.searched.begin(), tail.searched.end(), text) != tail.searched.end()) continue;
        tail.searched.push_back(text);
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) continue;
        try {
            tail.text = read_tail(file);
            tail.path = file;
            return tail;
        } catch (const fs::filesystem_error&) {
            continue;
        }
    }
    return tail;
}

std::string read_tail(const fs::path& file, size_t max_bytes) {
    const auto fail = [&] { return fs::filesystem_error("can't read", file, std::make_error_code(std::errc::io_error)); };
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in) throw fail();
    const auto size = static_cast<uint64_t>(in.tellg());
    const uint64_t count = std::min<uint64_t>(size, max_bytes);
    in.seekg(static_cast<std::streamoff>(size - count));
    std::string text(static_cast<size_t>(count), '\0');
    in.read(text.data(), static_cast<std::streamsize>(count));
    if (in.bad()) throw fail();
    text.resize(static_cast<size_t>(in.gcount()));
    if (size > max_bytes) {
        const size_t end = text.find('\n');  // the first line is cut
        if (end != std::string::npos) text.erase(0, end + 1);
    }
    return text;
}

LogFindings parse_vrserver_log(std::string_view text) {
    static const std::regex kAttach(R"(Attach via (\w+) to device (\d+): CreateEyeTrackingComponent -> (\w+) \((-?\d+)\))");
    static const std::regex kUpdate(R"(UpdateEyeTrackingComponent -> (\w+) \((-?\d+)\))");
    static const std::regex kProperty(R"(Prop_SupportsXrEyeGazeInteraction_Bool = (-?\d+) -> (-?\d+))");
    constexpr std::string_view kWrap = "Wrapping HMD '", kWrapEnd = "' to attach eye tracking";

    const std::vector<std::string_view> lines = lines_of(text);
    const auto last = std::find_if(lines.rbegin(), lines.rend(), starts_session);
    LogFindings found;
    found.session_found = last != lines.rend();
    for (auto line = found.session_found ? last.base() - 1 : lines.begin(); line != lines.end(); ++line) {
        const auto driver = driver_message(*line);
        if (!driver) {
            if (!names_driver(*line)) continue;
            found.steamvr_lines.emplace_back(strip(*line));
            if (contains(*line, "Loaded server driver")) {
                found.loaded = true;
            } else if (contains(*line, "disabled in settings")) {
                found.disabled = true;
            }
            continue;
        }
        const std::string& message = found.driver_lines.emplace_back(*driver);
        std::smatch match;
        const size_t wrap = message.find(kWrap), wrap_end = message.rfind(kWrapEnd);
        if (begins(message, "EyeTrackVR gaze driver starting")) {
            found.driver_started = found.loaded = true;
        } else if (begins(message, "Watching for the HMD")) {
            found.shim = true;
        } else if (begins(message, "HMD shim unavailable")) {
            found.shim = false;
        } else if (begins(message, "Could not patch IVRServerDriverHost::TrackedDeviceAdded")) {
            found.shim_patch_failed = true;
        } else if (wrap != std::string::npos && wrap_end != std::string::npos && wrap_end >= wrap + kWrap.size()) {
            found.wrapped_serial = message.substr(wrap + kWrap.size(), wrap_end - wrap - kWrap.size());
        } else if (std::regex_search(message, match, kAttach)) {
            found.attach_route = match[1];
            found.attach_device = number(match[2]);
            found.attach_error = match[3];
            found.attach_code = number(match[4]);
        } else if (std::regex_search(message, match, kUpdate)) {
            found.update_error = match[1].str() + " (" + match[2].str() + ")";
        } else if (std::regex_search(message, match, kProperty)) {
            found.prop_value = number(match[1]);
            found.prop_code = number(match[2]);
        }
    }
    return found;
}

// ---- The OpenVR probe

Json run_openvr_probe(double timeout_s, const process::Runner& run) {
    const auto failed = [](const std::string& error) { return Json{{"ok", false}, {"error", error}}; };
    process::RunResult result;
    std::string text;
    try {
        const private_files::TempDir folder("etvr-gaze-probe-");
        const fs::path out = folder.path() / "probe.json";
        process::RunOptions options;
        options.timeout_s = timeout_s;
        options.capture = true;
        result = run(process::self_command({kProbeArgument, paths::to_utf8(out)}), options);
        std::error_code ec;
        text = !result.timed_out && fs::is_regular_file(out, ec) ? paths::read_file(out) : result.out;
    } catch (const std::exception& e) {
        return failed(fmt::format("could not start the OpenVR probe ({})", e.what()));
    }
    if (result.timed_out) return failed(fmt::format("the OpenVR probe did not finish within {:.0f} s", timeout_s));
    const auto lines = lines_of(strip(text));
    if (!lines.empty()) {
        Json payload = parse_json_lenient(lines.back());
        if (payload.is_object()) return payload;
    }
    std::string tail;
    const std::vector<std::string_view> errors = lines_of(strip(result.err));
    for (size_t i = errors.size() > 3 ? errors.size() - 3 : 0; i < errors.size(); ++i) tail += (tail.empty() ? "" : " ") + std::string(errors[i]);
    return failed(fmt::format("the OpenVR probe exited with code {} and no result. {}", result.code, tail));
}

Json openvr_probe_payload(const std::function<std::unique_ptr<OpenVrSession>()>& open) {
    Json out = {{"ok", false}, {"interface", ::vr::IVRSystem_Version}};
    try {
        const std::unique_ptr<OpenVrSession> session = open ? open() : open_openvr();
        out["ok"] = true;
        out["hmd_connected"] = session->hmd_connected();
        const std::pair<const char*, ::vr::ETrackedDeviceProperty> kTexts[] = {{"tracking_system", ::vr::Prop_TrackingSystemName_String},
                                                                              {"model", ::vr::Prop_ModelNumber_String},
                                                                              {"manufacturer", ::vr::Prop_ManufacturerName_String}};
        for (const auto& [name, property] : kTexts) {
            try {
                out[name] = session->hmd_string(property);
            } catch (const OpenVrError& e) {
                out[name] = nullptr;
                out[std::string(name) + "_error"] = e.what();
            }
        }
        out["runtime_version"] = session->runtime_version();
        const auto [value, error] = session->hmd_bool(kPropSupportsXrEyeGazeInteraction);
        out["prop"] = {{"value", value}, {"code", static_cast<int>(error)}, {"error", session->property_error_name(error)}};
        // SteamVR only has it in interfaces newer than the SDK header
        out["foveation"] = {{"available", false},
                            {"where", fmt::format("not available in this OpenVR binding (OpenVR SDK {}.{}.{}, {}: no GetEyeTrackedFoveationCenter)",
                                                  ::vr::k_nSteamVRVersionMajor, ::vr::k_nSteamVRVersionMinor, ::vr::k_nSteamVRVersionBuild,
                                                  ::vr::IVRSystem_Version)},
                            {"samples", Json::array()},
                            {"errors", Json::array()}};
    } catch (const std::exception& e) {
        out["error"] = e.what();
    }
    return out;
}

int probe_main(const std::string& out_file) {
    const std::string line = openvr_probe_payload().dump(-1, ' ', false, Json::error_handler_t::replace) + "\n";
    if (!out_file.empty()) std::ofstream(paths::from_utf8(out_file), std::ios::binary) << line;
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fflush(stdout);
    return 0;
}

}  // namespace gaze_selftest
}  // namespace etvr
