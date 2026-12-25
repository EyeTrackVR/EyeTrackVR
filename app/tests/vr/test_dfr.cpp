// Foveated rendering: what each game can use, and the checks of files
#include <cstdlib>
#include <set>

#include "core/i18n.hpp"
#include "doctest.h"
#include "platform/private_files.hpp"
#include "vr/dfr.hpp"

using namespace etvr;
using namespace etvr::dfr;
namespace fs = std::filesystem;
using private_files::TempDir;

namespace {

ModuleLoaded with(std::set<std::string> modules) {
    return [modules = std::move(modules)](std::string_view dll) { return std::optional(modules.count(std::string(dll)) > 0); };
}
using Found = std::pair<Method, std::string>;

}  // namespace

TEST_CASE("the method follows the game and what it has loaded") {
    const auto d3d11 = with({"d3d11.dll", "openvr_api.dll"});
    CHECK(detect_method("steam.app.1", "", d3d11) == Found(Method::Inject, ""));
    CHECK(detect_method("steam.app.546560", "", d3d11) == Found(Method::Native, ""));  // Half-Life: Alyx
    CHECK(detect_method("steam.app.223750", "", d3d11) == Found(Method::OpenXr, ""));  // DCS World
    CHECK(detect_method("pid.7", "D:\\DCS World\\bin\\DCS.exe", d3d11) == Found(Method::OpenXr, ""));
    CHECK(detect_method("steam.app.1", "", with({"d3d11.dll", "openxr_loader.dll"})) == Found(Method::OpenXr, ""));
    // An OpenVR game that ships the OpenXR loader
    CHECK(detect_method("steam.app.1", "", with({"d3d11.dll", "openxr_loader.dll", "openvr_api.dll"})) == Found(Method::Inject, ""));
    CHECK(detect_method("steam.app.1", "", with({"vulkan-1.dll", "openvr_api.dll"})) == Found(Method::None, "Vulkan"));
    CHECK(detect_method("steam.app.1", "", [](std::string_view) { return std::nullopt; }) == Found(Method::Inject, ""));  // can't look
}

TEST_CASE("an OpenXR game's state comes from the layer's report") {
    constexpr int64_t kNow = 1'000'000'000;
    xr_apps::XrApp quad, reading, runtime, restart, dcs, none, steamvr;
    for (xr_apps::XrApp* app : {&quad, &reading, &restart, &dcs}) app->gaze_source = xr_apps::kGazeEtvr;
    quad.qvf = true;
    quad.qvf_gaze_reads = 50;
    quad.last_gaze_unix_ms = kNow - 100;
    reading.app_gaze_reads = 9;
    reading.last_gaze_unix_ms = kNow - 100;
    runtime.gaze_source = xr_apps::kGazeRuntime;
    restart.eye_gaze_enabled = true;
    restart.supports_reported = false;
    dcs.app = "DCS World";
    steamvr.gaze_source = xr_apps::kGazeRuntime;
    steamvr.qvf = true;
    const auto state = [&](const xr_apps::XrApp& app, bool quad_views = true, bool gaze = true, bool driver = false) {
        return xr_state(app, quad_views, gaze, "", driver, kNow);
    };
    CHECK(state(quad) == State::XrQuadViews);
    quad.last_gaze_unix_ms = kNow - 60'000;
    CHECK(state(quad) == State::XrQuadViewsNoGaze);
    CHECK(state(reading) == State::XrGameGaze);
    CHECK(state(runtime) == State::XrRuntimeGaze);
    CHECK(state(runtime, true, true, true) == State::XrDriverGaze);
    // Quad-Views-Foveated on SteamVR: the layer can't count reads it passes through
    CHECK(state(steamvr) == State::XrQuadViews);
    CHECK(state(steamvr, true, true, true) == State::XrQuadViews);
    CHECK(state(steamvr, true, false, true) == State::XrQuadViewsNoGaze);
    // Told "no eye gaze" at start: only a quad views game is worth restarting
    CHECK(state(restart) == State::XrNoEyeTracking);
    restart.app = "DCS World";
    CHECK(state(restart) == State::XrRestart);
    CHECK(state(dcs, false) == State::NeedsQuadViews);
    CHECK(state(none) == State::XrNoEyeTracking);
}

TEST_CASE("every state, method and quality has a text") {
    for (const char* language : {"en", "de"}) {
        i18n::init(language);
        for (int i = 0; i < kStateCount; ++i) {
            Status status;
            status.state = static_cast<State>(i);
            status.game_name = "Some Game";
            status.detail = "Vulkan";
            const std::string text = status_text(status);
            CAPTURE(state_key(status.state));
            CHECK(tr(std::string("dfr.state_") + state_key(status.state)) != std::string("dfr.state_") + state_key(status.state));
            CHECK_FALSE(text.empty());
            CHECK(text.find('{') == std::string::npos);
        }
    }
    i18n::init("en");
    for (const Method method : {Method::Auto, Method::Inject, Method::Native, Method::OpenXr, Method::None}) {
        CHECK(parse_method(method_key(method)) == method);
        CHECK(tr(std::string("dfr.method_") + method_key(method)).rfind("dfr.", 0) != 0);
    }
    CHECK_FALSE(parse_method("magic"));
    for (const Quality& quality : kQualities) CHECK(tr(std::string("dfr.quality_") + quality.name).rfind("dfr.", 0) != 0);
    CHECK(user_qualities(true) == std::vector<std::string>{"maximum", "balanced", "minimum"});
    CHECK(user_qualities(false).back() == "debug");
}

TEST_CASE("SteamVR's own scenes are no games") {
    CHECK(is_game_key("steam.app.823500"));
    CHECK(is_game_key("pid.77"));
    CHECK_FALSE(is_game_key(""));
    CHECK_FALSE(is_game_key("system.vrdashboard"));
}

TEST_CASE("anti-cheat is found by key and beside the game") {
    const TempDir tmp("etvr-dfr-");
    const auto exe_in = [&](const char* folder) {
        const fs::path dir = tmp.path() / folder;
        fs::create_directories(dir);
        return paths::to_utf8(dir / "game.exe");
    };
    CHECK(anti_cheat_reason("steam.app.823500", "").empty());
    CHECK(anti_cheat_reason("steam.app.438100", "").find("Easy Anti-Cheat") != std::string::npos);  // VRChat
    CHECK(anti_cheat_reason("k", exe_in("Clean")).empty());
    fs::create_directories(tmp.path() / "BE" / "BattlEye");
    CHECK(anti_cheat_reason("k", exe_in("BE/Binaries/Win64")) == "BattlEye");
    CHECK(anti_cheat_checked(exe_in("Clean")));
    CHECK_FALSE(anti_cheat_checked(paths::to_utf8(tmp.path() / "missing" / "game.exe")));
    CHECK_FALSE(anti_cheat_checked(""));
}

TEST_CASE("a tool folder and System32 are compared file by file") {
    const TempDir tmp("etvr-dfr-");
    const fs::path tool = tmp.path() / "tool", system32 = tmp.path() / "System32";
    fs::create_directories(tool);
    fs::create_directories(system32);
    CHECK(tool_missing_files({}).size() == 4);
    for (const char* name : kToolFiles) paths::atomic_write(tool / name, std::string("x") + name);
    CHECK(tool_missing_files(tool).empty());
    fs::remove(tool / "MagicAttach_x64.exe");
    CHECK(tool_missing_files(tool) == std::vector<std::string>{"MagicAttach_x64.exe"});

    CHECK_FALSE(system_files_installed(tool, system32));
    CHECK_FALSE(system_files_present(system32));
    for (const char* name : kSystemFiles) paths::atomic_write(system32 / name, std::string("x") + name);
    CHECK(system_files_installed(tool, system32));
    paths::atomic_write(system32 / "VarjoLib.dll", "older copy");
    CHECK_FALSE(system_files_installed(tool, system32));
    CHECK(system_files_present(system32));
    CHECK_THROWS_AS(system_files_copy(tmp.path() / "a&b", system32), std::invalid_argument);
#ifdef _WIN32
    const std::string command = "cmd.exe " + cmd_arguments({system_files_copy(tool, system32)});
    CHECK(std::system(command.c_str()) == 0);
    CHECK(system_files_installed(tool, system32));
#endif
}

TEST_CASE("the tracker in use is read from the tool's log") {
    const TempDir tmp("etvr-dfr-");
    const fs::path log = tmp.path() / "PvrEmu.log";
    const std::string exe = "C:\\g\\a.exe", hello = "2026-11-14 10:00:00 +0100: Hello World from '" + exe + "'!\n";
    CHECK(tracking_from_log(exe, log).empty());
    paths::atomic_write(log, hello);
    CHECK(tracking_from_log(exe, log).empty());
    paths::atomic_write(log, hello + "x: Using eye tracking: VRChat OSC (EyeTrackVR)\nx: Foveation is active\n");
    CHECK(tracking_from_log(exe, log) == "VRChat OSC (EyeTrackVR)");
    CHECK(tracking_from_log("C:\\g\\other.exe", log).empty());
    paths::atomic_write(log, hello + "x: No supported eye tracking device found\n");
    CHECK(tracking_from_log(exe, log) == kTrackingNone);
}
