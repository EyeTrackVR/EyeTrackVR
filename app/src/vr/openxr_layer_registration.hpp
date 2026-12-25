// Installs EyeTrackVR's OpenXR API layer (native/openxr_layer/) as an implicit layer, or removes it
// (ovr/openxr_layer_registration.py). Any thread, one sync at a time
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "core/paths.hpp"
#include "platform/registry.hpp"

namespace etvr::openxr_layer {

inline constexpr const char* kLayerName = "XR_APILAYER_EYETRACKVR_eye_gaze";
inline constexpr const char* kManifest = "XR_APILAYER_EYETRACKVR_eye_gaze.json";
// Values: manifest path -> 0 enabled, 1 disabled
inline constexpr const char* kRegistryKey = "SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit";

enum class Status {
    Installed,
    AlreadyInstalled,
    Removed,
    NotInstalled,
    NoLayer,  // no layer folder with this app
};
const char* status_text(Status status);  // for logs: "already installed"

std::string library_name();  // "<layer name>.dll", elsewhere "lib<layer name>.so"
// openxr_layer beside the app, or build/openxr_layer/eyetrackvr_openxr_layer of paths::source_root(). Need not exist
paths::fs::path expected_layer_dir();
// dir when both its manifest and library are there
std::optional<paths::fs::path> bundled_layer_dir(const paths::fs::path& dir = expected_layer_dir());

// Where the loader looks
struct Target {
    Registry* registry = nullptr;   // Windows: the current user's key. nullptr: implicit_dir instead
    paths::fs::path implicit_dir;   // Linux: gets a manifest with the library's absolute path
};
// The system registry, or $XDG_DATA_HOME/openxr/1/api_layers/implicit.d (~/.local/share)
Target default_target();

// EyeTrackVR's registrations that are switched on, of any install
std::vector<std::string> installed_entries(const Target& target = default_target());
// Whether sync(true, layer_dir) would change nothing
bool is_installed(const paths::fs::path& layer_dir, const Target& target = default_target());
// Installs layer_dir (enabled) in place of any other copy, or removes every copy. Other layers stay. Games read this when
// they start. Throws std::filesystem::filesystem_error, std::system_error or nlohmann::json::exception
Status sync(bool enabled, const std::optional<paths::fs::path>& layer_dir, const Target& target = default_target());
// For this app and user. Logs instead of throwing: nullopt then
std::optional<Status> sync_quietly(bool enabled);

}  // namespace etvr::openxr_layer
