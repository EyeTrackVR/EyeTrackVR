// The browser for the contribution check on Linux systems without WebKitGTK, such as a Steam Frame title's runtime: Electron, in a
// pinned version from its own release page. It is 125 MB, so it is downloaded the first time a check needs it
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "core/paths.hpp"
#include "core/sync.hpp"
#include "platform/http.hpp"

namespace etvr::webview {

struct EngineRelease {
    std::string name;  // of its folder, with version and CPU: a new version is a new folder
    std::string url;   // a ZIP with the program and its license files
    std::string sha256;
    uint64_t size = 0;    // bytes to download
    std::string program;  // in the archive
};
// For machine as os::machine() names it. nullopt when there is no build for it
std::optional<EngineRelease> engine_release(std::string_view machine);

// $XDG_DATA_HOME/EyeTrackVR/webview
paths::fs::path engine_home();
// The program's path, "" when that release is not in home
paths::fs::path installed_engine(const EngineRelease& release, const paths::fs::path& home);

// The download was not the pinned file
class BadEngine : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Downloads the release into home, checks and unpacks it, and removes older ones. Nothing to do when it is there already, also
// when another copy of the app has just put it there. Blocks. progress runs on this thread.
// Throws http::Error (Cancelled once cancel is set), BadEngine or filesystem_error, and then leaves nothing half done
void install_engine(const EngineRelease& release, const paths::fs::path& home, const Event& cancel,
                    const std::function<void(uint64_t done, uint64_t total)>& progress, http::Client& client = http::default_client());

}  // namespace etvr::webview
