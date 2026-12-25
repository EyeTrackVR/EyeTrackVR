// Quad-Views-Foveated, the OpenXR API layer that gives quad views games eye-tracked foveated rendering (ovr/quad_views.py).
// Windows only; any thread
#pragma once
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>

#include "core/paths.hpp"
#include "platform/http.hpp"
#include "platform/registry.hpp"

namespace etvr::quad_views {

inline constexpr const char* kVersion = "1.1.3";
inline constexpr const char* kReleaseUrl =
    "https://github.com/mbucchia/Quad-Views-Foveated/releases/download/1.1.3/Quad-Views-Foveated-1.1.3.msi";
inline constexpr const char* kReleaseSha256 = "7b59593b83cd38da6f55070a06a1bbb26312d304cbee54a8d68ea493d3118326";
inline constexpr uint64_t kMaxDownloadBytes = 16 * 1024 * 1024;
inline constexpr double kTimeoutS = 30;

using FileExists = std::function<bool(const std::string& path)>;  // empty: a file on disk

// Registered for all users, switched on, and its manifest on disk
bool installed(const Registry& registry = system_registry(), const FileExists& exists = {});
// The manifest of one that is on disk but switched off, "" when there is none or another copy is on
std::string disabled_manifest(const Registry& registry = system_registry(), const FileExists& exists = {});

// ---- Its settings file

extern const char* const kSettings;  // what EyeTrackVR writes: a larger sharp area
enum class SettingsOwner { None, Ours, User };

paths::fs::path settings_path();  // %LOCALAPPDATA%\Quad-Views-Foveated\settings.cfg
SettingsOwner settings_owner(const paths::fs::path& path = settings_path());
// Writes kSettings. The user's own file is only replaced with replace_users: ask first when settings_owner() is User.
// False when kept, or (logged) when it can't be written
bool apply_settings(bool replace_users, const paths::fs::path& path = settings_path());

// ---- Installing

// Not the expected file, or too large (Python's ValueError)
struct BadDownload : std::runtime_error {
    using std::runtime_error::runtime_error;
};

paths::fs::path download_dir();  // %LOCALAPPDATA%\EyeTrackVR\Quad-Views-Foveated
// The pinned MSI in target, downloaded unless it is there from before. Blocks. Throws http::Error, BadDownload or
// std::filesystem::filesystem_error
paths::fs::path download(const paths::fs::path& target = download_dir(), http::Client& client = http::default_client(),
                         const std::string& sha256 = kReleaseSha256);

// Commands for cmd.exe, UTF-8: install the MSI silently and wait for it, and switch a layer on again.
// Throw std::invalid_argument for a path with a character cmd.exe would act on
std::string install_command(const paths::fs::path& msi);
std::string enable_command(const std::string& manifest);

}  // namespace etvr::quad_views
