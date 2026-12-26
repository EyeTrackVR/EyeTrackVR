// App updates from the project's GitHub releases (utils/updater.py). The update window itself is the UI's
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

#include "core/paths.hpp"
#include "core/sync.hpp"
#include "platform/http.hpp"

namespace etvr::updater {

inline constexpr const char* kReleasesApi = "https://api.github.com/repos/EyeTrackVR/EyeTrackVR/releases?per_page=30";
inline constexpr const char* kReleasesPage = "https://github.com/EyeTrackVR/EyeTrackVR/releases";
// Installers are only ever taken from this repository's own release downloads
inline constexpr std::string_view kDownloadPrefix = "https://github.com/EyeTrackVR/EyeTrackVR/releases/download/";
inline constexpr int64_t kMaxInstallerBytes = 2ll * 1024 * 1024 * 1024;
// Inno Setup: a progress window without questions; our installer starts the app again when it sees /RELAUNCH
inline constexpr const char* kInstallerArguments = "/SILENT /SUPPRESSMSGBOXES /NORESTART /RELAUNCH";

class UpdateError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
class Cancelled : public UpdateError {
public:
    using UpdateError::UpdateError;
};

struct Update {
    std::string version;  // e.g. "EyeTrackApp 0.3.0 BETA 12"
    bool prerelease = false;
    std::string page_url;
    std::string notes;  // Markdown, not trusted
    // Windows only, all empty without an installer that can be checked: open page_url then
    std::string installer_url;
    std::string installer_name;
    int64_t installer_size = 0;    // bytes
    std::string installer_sha256;  // lowercase hex

    // This build can replace itself with this release: a Windows release build and an installer that can be checked
    bool installable() const;
};

bool is_prerelease(std::string_view version);
// Someone already running a pre-release keeps getting them
bool include_prereleases(std::string_view installed, bool opted_in);
// The newest published release of the GitHub list that is newer than installed. nullopt: none, or it is the skipped one
std::optional<Update> pick_update(const nlohmann::json& releases, std::string_view installed, bool prereleases,
                                  std::string_view skipped = "");

// Asks GitHub. Blocks, so not on the UI thread. Throws http::Error, or std::runtime_error for an answer that is no release list
std::optional<Update> check(std::string_view installed, bool opted_in_prereleases, std::string_view skipped = "",
                            http::Client& client = http::default_client());

// %LOCALAPPDATA%\EyeTrackVR\updates
paths::fs::path download_dir();
// Empties target_dir of earlier downloads, then downloads the installer into it and returns its path once its size and SHA-256
// match the release. Blocks. progress runs on this thread for each piece. Throws Cancelled once cancel is set, UpdateError
// for anything else, and then leaves no file
paths::fs::path download_installer(const Update& update, const paths::fs::path& target_dir,
                                   const std::function<void(int64_t done, int64_t total)>& progress = {},
                                   const Event* cancel = nullptr, http::Client& client = http::default_client());

// Windows: SteamVR and the games it runs hold the driver's files, so an update can't install. False when unknown or elsewhere
bool steamvr_running();
// Starts the downloaded installer; the app then quits. Returns once Windows has checked the file and the user has answered its
// prompt, so never on the UI thread. Throws std::system_error, also when the user declined
void launch_installer(const paths::fs::path& installer);

}  // namespace etvr::updater
