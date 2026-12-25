// What a game needs and what is installed: the parts of ovr/dfr.py without state. The controller is in dfr_controller.cpp
#include "vr/dfr.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <stdexcept>

#include "core/i18n.hpp"
#include "osc/foveation_gaze_sender.hpp"
#include "platform/bundle_paths.hpp"
#include "platform/named_mutex.hpp"
#include "platform/os.hpp"
#include "vr/openvr_service.hpp"
#include "vr/path_text.hpp"

namespace etvr::dfr {
namespace {

namespace fs = std::filesystem;
using path_text::lower;
using path_text::native_text;

// Known games, by SteamVR app key, executable and XrApplicationInfo name
constexpr std::string_view kNativeKeys[] = {"steam.app.546560"};                        // Half-Life: Alyx
constexpr std::string_view kQuadViewsKeys[] = {"steam.app.223750", "steam.app.555160"};  // DCS World, Pavlov VR
constexpr std::string_view kQuadViewsExes[] = {"dcs.exe"};                               // DCS World installed outside Steam
constexpr std::string_view kQuadViewsAppNames[] = {"dcs", "dcs world"};
// Renderers PimaxMagic4All can't hook, when the game has no Direct3D 11 loaded
constexpr std::pair<const char*, const char*> kOtherRenderers[] = {{"vulkan-1.dll", "Vulkan"}, {"d3d12.dll", "Direct3D 12"}};
// Games whose anti-cheat bans injected code
constexpr std::string_view kVrChatKey = "steam.app.438100";
constexpr const char* kAntiCheatMarkers[] = {"easyanticheat", "battleye", "beservice", "eac_launcher"};
// Scene apps that are SteamVR itself
constexpr std::string_view kIgnoredKeyPrefixes[] = {"system.", "openvr.tool.", "openvr.component."};

template <class List>
bool contains(const List& list, std::string_view text) {
    return std::find(std::begin(list), std::end(list), text) != std::end(list);
}
bool starts_with(std::string_view text, std::string_view with) { return text.substr(0, with.size()) == with; }

std::string_view strip(std::string_view text) {
    const size_t start = text.find_first_not_of(" \t\r\n\v\f");
    return start == std::string_view::npos ? std::string_view() : text.substr(start, text.find_last_not_of(" \t\r\n\v\f") - start + 1);
}

// ntpath: a Windows path on any OS
bool is_quad_views_exe(std::string_view exe) { return contains(kQuadViewsExes, lower(path_text::windows_name(exe))); }

// Lower-case names in a folder, nullopt when it can't be listed
std::optional<std::vector<std::string>> names_in(const fs::path& folder) {
    std::vector<std::string> names;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        names.push_back(lower(paths::to_utf8(it->path().filename())));
    }
    if (ec) return std::nullopt;
    return names;
}

struct Signature {
    uint64_t size = 0;
    fs::file_time_type written;
    bool operator==(const Signature&) const = default;
};

bool same_file(const fs::path& a, const fs::path& b) {
    static std::mutex mutex;
    static std::map<std::pair<fs::path, fs::path>, std::pair<Signature, Signature>> verified;
    try {
        const auto signature = [](const fs::path& file) { return Signature{fs::file_size(file), fs::last_write_time(file)}; };
        const std::pair now{signature(a), signature(b)};
        if (now.first.size != now.second.size) return false;
        const std::pair key{a, b};
        {
            std::lock_guard lock(mutex);
            if (const auto found = verified.find(key); found != verified.end() && found->second == now) return true;
        }
        if (paths::read_file(a) != paths::read_file(b)) return false;
        std::lock_guard lock(mutex);
        verified[key] = now;
        return true;
    } catch (const fs::filesystem_error&) {
        return false;
    }
}

}  // namespace

std::vector<std::string> user_qualities(bool release_build) {
    std::vector<std::string> names;
    for (const Quality& quality : kQualities) {
        if (!release_build || std::string_view(quality.name) != "debug") names.emplace_back(quality.name);
    }
    return names;
}

const char* method_key(Method method) {
    switch (method) {
        case Method::Auto: return "auto";
        case Method::Inject: return "inject";
        case Method::Native: return "native";
        case Method::OpenXr: return "openxr";
        case Method::None: return "none";
    }
    return "";
}

std::optional<Method> parse_method(std::string_view key) {
    for (const Method method : {Method::Auto, Method::Inject, Method::Native, Method::OpenXr, Method::None}) {
        if (key == method_key(method)) return method;
    }
    return std::nullopt;
}

const char* state_key(State state) {
    static constexpr std::array<const char*, kStateCount> kKeys = {
        "unsupported",
        "steamvr_off",
        "no_game",
        "tool_missing",
        "needs_system_files",
        "needs_quad_views",
        "dfr_ui_running",
        "blocked",
        "off",
        "gaze_off",
        "attaching",
        "attached",
        "idle",
        "attach_failed",
        "native",
        "openxr",
        "renderer",
        "disabled",
        "xr_quad_views",
        "xr_quad_views_no_gaze",
        "xr_game_gaze",
        "xr_runtime_gaze",
        "xr_driver_gaze",
        "xr_restart",
        "xr_no_eye_tracking",
    };
    return kKeys[static_cast<size_t>(state)];
}

bool is_setup_state(State state) { return state == State::Unsupported || state == State::ToolMissing || state == State::NeedsSystemFiles; }
bool can_set_up(State state) { return state == State::ToolMissing || state == State::NeedsSystemFiles || state == State::NeedsQuadViews; }
bool has_no_switch(State state) {
    return state == State::Blocked || state == State::NeedsQuadViews || (state >= State::Native && state <= State::XrNoEyeTracking);
}
bool is_switchable(State state) { return state == State::DfrUiRunning || (state >= State::Off && state <= State::AttachFailed); }

std::string status_text(const Status& status) {
    if (status.state == State::Attached) {
        if (status.tracking == kTrackingNone) return tr("dfr.state_attached_fixed");
        if (!status.tracking.empty()) return tr("dfr.state_attached_tracking", {{"tracker", status.tracking}});
    }
    return tr(std::string("dfr.state_") + state_key(status.state), {{"reason", status.detail}});
}

bool is_game_key(std::string_view key) {
    if (key.empty() || key == kOpenVrAppKey) return false;
    return std::none_of(std::begin(kIgnoredKeyPrefixes), std::end(kIgnoredKeyPrefixes),
                        [&](std::string_view prefix) { return starts_with(key, prefix); });
}

bool is_quad_views_game(std::string_view key, std::string_view exe, std::string_view app_name) {
    return contains(kQuadViewsKeys, key) || is_quad_views_exe(exe) || contains(kQuadViewsAppNames, lower(strip(app_name)));
}

std::pair<Method, std::string> detect_method(std::string_view key, std::string_view exe, const ModuleLoaded& loaded) {
    if (contains(kNativeKeys, key)) return {Method::Native, ""};
    if (contains(kQuadViewsKeys, key) || is_quad_views_exe(exe)) return {Method::OpenXr, ""};
    // PimaxMagic4All hooks OpenVR's frame submission, which an OpenXR game never calls
    if (loaded("openxr_loader.dll") == true && loaded("openvr_api.dll") == false) return {Method::OpenXr, ""};
    if (loaded("d3d11.dll") == false) {
        for (const auto& [dll, renderer] : kOtherRenderers) {
            if (loaded(dll) == true) return {Method::None, renderer};
        }
    }
    return {Method::Inject, ""};
}

State xr_state(const xr_apps::XrApp& app, bool quad_views, bool gaze_ready, std::string_view key, bool driver_gaze, int64_t now_ms) {
    if (app.gaze_source == xr_apps::kGazeRuntime) {
        // The layer can't count gaze reads it passes through to the runtime
        if (app.qvf) return driver_gaze && !gaze_ready ? State::XrQuadViewsNoGaze : State::XrQuadViews;
        return driver_gaze ? State::XrDriverGaze : State::XrRuntimeGaze;
    }
    const bool recent = app.gaze_recent(now_ms);
    if (app.qvf) return recent ? State::XrQuadViews : State::XrQuadViewsNoGaze;
    if (app.app_gaze_reads && recent) return State::XrGameGaze;
    const bool quad_game = app.quad_views_requested || is_quad_views_game(key, app.exe, app.app);
    if (!quad_views && quad_game) return State::NeedsQuadViews;
    // The support flag is read once, when the game starts
    const bool told_no = app.eye_gaze_enabled && app.supports_reported == false;
    if (told_no && gaze_ready && (quad_game || !quad_views || app.app_gaze_reads)) return State::XrRestart;
    if (app.app_gaze_reads) return State::XrGameGaze;  // just not this moment: a blink, a menu
    return State::XrNoEyeTracking;
}

std::string anti_cheat_reason(const std::string& key, const std::string& exe) {
    if (key == kVrChatKey) return "VRChat (Easy Anti-Cheat)";
    if (exe.empty()) return "";
    fs::path folder = paths::from_utf8(exe).parent_path();
    for (int level = 0; level < 3; ++level, folder = folder.parent_path()) {
        const auto names = names_in(folder);
        if (!names) continue;
        for (const char* marker : kAntiCheatMarkers) {
            const auto hit = std::find_if(names->begin(), names->end(), [&](const std::string& name) { return starts_with(name, marker); });
            if (hit == names->end()) continue;
            const bool battleye = hit->find("battleye") != std::string::npos || hit->find("beservice") != std::string::npos;
            return battleye ? "BattlEye" : "Easy Anti-Cheat";
        }
    }
    return "";
}

bool anti_cheat_checked(const std::string& exe) { return !exe.empty() && names_in(paths::from_utf8(exe).parent_path()).has_value(); }

std::vector<fs::path> default_tool_dirs() {
    std::vector<fs::path> dirs;
    if (const std::string local = paths::env("LOCALAPPDATA"); !local.empty()) {
        dirs.push_back(paths::from_utf8(local) / "EyeTrackVR" / "PimaxMagic4All");
    }
    // Next to this checkout, one of PimaxMagic4All built with its EyeTrackVR-DFR folder
    if (const fs::path& root = paths::source_root(); !root.empty()) {
        dirs.push_back(root.parent_path() / "PimaxMagic4All" / "bin" / "EyeTrackVR-DFR");
    }
    return dirs;
}

std::vector<std::string> tool_missing_files(const fs::path& tool_dir) {
    std::vector<std::string> missing;
    std::error_code ec;
    for (const char* name : kToolFiles) {
        if (tool_dir.empty() || !fs::is_regular_file(tool_dir / name, ec)) missing.emplace_back(name);
    }
    return missing;
}

fs::path system32_dir() {
    const std::string root = paths::env("SystemRoot");
    return paths::from_utf8(root.empty() ? "C:\\Windows" : root) / "System32";
}

bool system_files_installed(const fs::path& tool_dir, const fs::path& system32) {
    return std::all_of(std::begin(kSystemFiles), std::end(kSystemFiles),
                       [&](const char* name) { return same_file(system32 / name, tool_dir / name); });
}

bool system_files_present(const fs::path& system32) {
    std::error_code ec;
    return std::any_of(std::begin(kSystemFiles), std::end(kSystemFiles), [&](const char* name) { return fs::exists(system32 / name, ec); });
}

std::string system_files_copy(const fs::path& tool_dir, const fs::path& system32) {
    std::string copies;
    for (const char* name : kSystemFiles) {
        const std::string source = native_text(tool_dir / name), target = native_text(system32 / name);
        if ((source + target).find_first_of("\"%^&|<>") != std::string::npos) {
            throw std::invalid_argument("unsupported character in '" + source + "'");
        }
        copies += fmt::format(R"({}copy /y /b "{}" "{}" >nul)", copies.empty() ? "" : " && ", source, target);
    }
    return copies;
}

std::string cmd_arguments(const std::vector<std::string>& commands) {
    std::string all;
    for (const std::string& command : commands) all += (all.empty() ? "(" : " & (") + command + ")";
    return "/d /s /c \"" + all + "\"";
}

bool gaze_output_ready() { return NamedMutex::exists(kFoveationMutex).value_or(false); }

fs::path tool_log_path() { return paths::from_utf8(paths::env("LOCALAPPDATA")) / "PvrEmu" / "PvrEmu.log"; }

std::string tracking_from_log(const std::string& exe, const fs::path& log) {
    constexpr std::string_view kHello = "Hello World from '", kUsing = "Using eye tracking: ", kNoTracker = "No supported eye tracking";
    std::ifstream in(log, std::ios::binary);
    if (!in) return "";
    std::string text(65536, '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<size_t>(in.gcount()));

    // The last game in it
    std::string game;
    size_t after = std::string::npos;
    for (size_t at = text.find(kHello); at != std::string::npos; at = text.find(kHello, at + 1)) {
        const size_t start = at + kHello.size(), end = text.find('\'', start);
        if (end == std::string::npos) break;
        game = text.substr(start, end - start);
        after = end + 1;
    }
    const auto spelled = [](const std::string& path) { return os::kIsWindows ? path_text::windows_key(path) : path; };
    if (after == std::string::npos || (!exe.empty() && spelled(game) != spelled(exe))) return "";

    const std::string_view rest = std::string_view(text).substr(after);
    const size_t used = rest.rfind(kUsing), none = rest.rfind(kNoTracker);
    if (none != std::string_view::npos && (used == std::string_view::npos || none > used)) return kTrackingNone;
    if (used == std::string_view::npos) return "";
    const std::string_view tracker = rest.substr(used + kUsing.size());
    return std::string(strip(tracker.substr(0, tracker.find('\n'))));
}

}  // namespace etvr::dfr
