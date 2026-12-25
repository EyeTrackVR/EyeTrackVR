// Where "Foveated rendering support" can do anything, so the app only offers it there (ovr/foveation_support.py).
// Any thread
#pragma once
#include <optional>
#include <string>

#include "core/config.hpp"
#include "vr/xr_runtime.hpp"

namespace etvr::foveation_support {

struct Machine {
    bool windows = false;
    bool linux_pc = false;     // Linux, and not a Steam Frame
    bool from_source = false;  // its integrations are built by hand
    bool has_driver = false;   // steamvr_driver::bundled_driver_dir()
    bool has_layer = false;    // openxr_layer::bundled_layer_dir()
};
bool supported_on(const Machine& machine);

// EyeTrackVR's gaze can reach foveated rendering on this machine. Checked once, then cached
bool supported();
// The setting is on, where it can do something
bool enabled(const Settings& settings);
// SteamVR has run for this user (its openvrpaths.vrpath exists)
bool steamvr_installed();
// The active OpenXR runtime's name when it is installed and not SteamVR's (VDXR, Meta, Monado...), else ""
std::string other_openxr_runtime();
std::string other_openxr_runtime(const std::optional<xr_runtime::Runtime>& active);

}  // namespace etvr::foveation_support
