// The active OpenXR runtime, found the way the Khronos loader finds it (ovr/xr_runtime.py). Any thread
#pragma once
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/paths.hpp"

namespace etvr::xr_runtime {

// By what EyeTrackVR does for them
enum class Kind {
    SteamVr,  // the SteamVR driver feeds its eye tracking
    Vdxr,     // Virtual Desktop. This and all below: the OpenXR layer
    Wmr,
    Oculus,
    Pimax,
    Varjo,
    Monado,
    Wivrn,
    Other,
};

struct Runtime {
    std::string manifest;  // path of the runtime's JSON manifest
    std::string name;      // for display
    Kind kind = Kind::Other;
    bool exists = true;  // the manifest is on disk
};

// From a manifest path, runtime or library name
Kind kind_of(std::string_view text);

using ReadText = std::function<std::string(const std::string& path)>;  // throws std::filesystem::filesystem_error
using GetEnv = std::function<std::string(const char* name)>;           // "" when unset

// Name and kind of the runtime a manifest points at. read empty: the file
Runtime describe(const std::string& manifest, const ReadText& read = {});

// Linux: the active_runtime manifests in the loader's order. arch: os::machine() ("x86_64")
std::vector<std::string> linux_candidates(const GetEnv& env, const std::string& arch);

// XR_RUNTIME_JSON, else the registry (Windows) or the first of linux_candidates() that exists. nullopt without one, and on
// macOS without the variable
std::optional<Runtime> active_runtime(const GetEnv& env = paths::env);

}  // namespace etvr::xr_runtime
