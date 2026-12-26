// Large optional parts that are downloaded when they are first needed: a ZIP in a pinned version from its project's own release page
#pragma once
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>

#include "core/paths.hpp"
#include "core/sync.hpp"
#include "platform/http.hpp"

namespace etvr::pinned {

struct Release {
    std::string name;  // of its folder, with version and CPU: a new version is a new folder
    std::string url;   // a ZIP with the program and its license files
    std::string sha256;
    uint64_t size = 0;    // bytes to download
    std::string program;  // the file in the archive to start or to load
};

using Progress = std::function<void(uint64_t done, uint64_t total)>;

// The folder for them: %LOCALAPPDATA%\EyeTrackVR, $XDG_DATA_HOME/EyeTrackVR
paths::fs::path data_home();
// The program's path, "" when that release is not in home
paths::fs::path installed(const Release& release, const paths::fs::path& home);

// The download was not the pinned file
class BadDownload : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Downloads the release into home, checks and unpacks it, and removes all else there, such as older ones. Nothing to do when it
// is there already, also when another copy of the app has just put it there. Blocks. progress runs on this thread.
// Throws http::Error (Cancelled once cancel is set), BadDownload or filesystem_error, and then leaves nothing half done
void install(const Release& release, const paths::fs::path& home, const Event& cancel, const Progress& progress,
             http::Client& client = http::default_client());

}  // namespace etvr::pinned
