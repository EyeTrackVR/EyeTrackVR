// The VRCFaceTracking app on this PC: whether it runs, and whether it has the ETVR module (osc/vrcft_app.py)
#pragma once
#include <functional>
#include <string_view>

#include "core/config.hpp"
#include "core/paths.hpp"

namespace etvr::vrcft_app {

// How often the UI looks for the apps
inline constexpr double kCheckIntervalS = 5.0;
inline constexpr const char* kProcessName = "VRCFaceTracking";
inline constexpr const char* kModuleDll = "ETVRTrackingModule.dll";

// name without ".exe"
using ProcessCheck = std::function<bool(std::string_view name)>;

// Looks through the process list. When it cannot be told: true on Windows, false elsewhere (always on macOS)
bool process_running(std::string_view name);

// The settings of the "VRCFaceTracking" output, for ConfigStore::update()
const Json& output_settings();
// Both apps would send to VRChat, and the user has not said to leave it that way
bool should_offer(const Settings& settings, const ProcessCheck& running = process_running);
// True only when VRCFaceTracking's module folder exists without our module in it. app_data: %APPDATA%, may be empty
bool module_missing(const paths::fs::path& app_data = paths::from_utf8(paths::env("APPDATA")));

}  // namespace etvr::vrcft_app
