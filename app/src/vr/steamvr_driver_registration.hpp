// Lists EyeTrackVR's SteamVR driver (native/steamvr_driver/) in SteamVR's openvrpaths.vrpath, or takes it out
// (ovr/steamvr_driver_registration.py). Any thread, one sync at a time
#pragma once
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "core/paths.hpp"

namespace etvr::steamvr_driver {

inline constexpr const char* kDriverName = "eyetrackvr";
inline constexpr const char* kManifest = "driver.vrdrivermanifest";

enum class Status {
    Registered,
    AlreadyRegistered,
    Unregistered,
    NotRegistered,  // also when the file can't be parsed: it is left alone
    NoSteamVr,      // SteamVR has never run for this user
    NoDriver,       // no driver folder with this app
};
const char* status_text(Status status);  // for logs: "already registered"

// "bin/win64/driver_eyetrackvr.dll", on Linux "bin/linux64/driver_eyetrackvr.so" or "bin/linuxarm64/..."
std::string binary_relpath();
// SteamVR's file for this user (from LOCALAPPDATA, or XDG_CONFIG_HOME, HOME and Flatpak Steam's folder), nullopt without one
std::optional<paths::fs::path> openvrpaths_file();
// steamvr_driver/eyetrackvr beside the app, or build/steamvr_driver/eyetrackvr of paths::source_root(). Need not exist
paths::fs::path expected_driver_dir();
// dir when both its manifest and binary are there
std::optional<paths::fs::path> bundled_driver_dir(const paths::fs::path& dir = expected_driver_dir());

// The file as an object with its keys in order, or nullopt (logged) when it can't be read
std::optional<nlohmann::ordered_json> read_openvrpaths(const paths::fs::path& paths_file);
// EyeTrackVR's entries in the driver list, other installs' and removed ones' too. nullopt without a readable file
std::optional<std::vector<std::string>> registered_entries(const std::optional<paths::fs::path>& paths_file = openvrpaths_file());
// Whether two driver entries name the same folder
bool same_path(const std::string& a, const std::string& b);

// Makes the driver list hold exactly driver_dir of EyeTrackVR's entries (enabled), or none. Other drivers stay, and nothing
// is written without a change. SteamVR reads the list when it starts. Throws std::filesystem::filesystem_error
Status sync(bool enabled, const std::optional<paths::fs::path>& paths_file, const std::optional<paths::fs::path>& driver_dir);
// For this app and user. Logs instead of throwing: nullopt then
std::optional<Status> sync_quietly(bool enabled);

}  // namespace etvr::steamvr_driver
