// One-step setup for foveated rendering in games: gets PimaxMagic4All and Quad-Views-Foveated and installs their system files
// (ovr/dfr_setup.py). Windows
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "core/paths.hpp"
#include "platform/http.hpp"

namespace etvr {

class DfrController;

namespace dfr_setup {

inline constexpr const char* kReleaseUrl =
    "https://github.com/prohurtz/PimaxMagic4All/releases/download/1.0-etvr.1/PimaxMagic4All-1.0-etvr.1.zip";
inline constexpr const char* kReleaseSha256 = "c8d1826319bbada94129ef4a0403446996d832c3d62318fb7828be289241714e";
inline constexpr uint64_t kMaxDownloadBytes = 32 * 1024 * 1024;
inline constexpr uint64_t kMaxFileBytes = 64 * 1024 * 1024;
inline constexpr double kTimeoutS = 30;

enum class Failure {
    DownloadFailed,
    BadDownload,        // wrong checksum, or not the expected archive
    WriteFailed,
    SteamVrRunning,     // replacing System32 copies needs it closed
    SystemFilesFailed,  // the Windows prompt was declined, or the copy failed
};
// Of the message tr("dfr.setup_<key>"): "download_failed"
const char* failure_key(Failure failure);

struct SetupError : std::runtime_error {
    explicit SetupError(Failure reason, const std::string& detail = "");  // what(): "<key>: <detail>"
    Failure reason;
};

enum class Step { Download, DownloadQuadViews, SystemFiles };  // SystemFiles shows the Windows prompt

// Where the downloaded copy lives, one of dfr::default_tool_dirs(): %LOCALAPPDATA%\EyeTrackVR\PimaxMagic4All
paths::fs::path install_dir();
// Writes the files needed from a release zip (its bytes, read with platform/zip.hpp) into target. Throws SetupError
void extract_tool(std::string_view archive, const paths::fs::path& target);
// Downloads the pinned release into target. Blocks. Throws SetupError
void download_tool(const paths::fs::path& target = install_dir(), http::Client& client = http::default_client(),
                   const std::string& sha256 = kReleaseSha256);

using RunElevated = std::function<bool(const std::string& cmd_arguments, unsigned timeout_ms)>;  // empty: shell::run_elevated
// One Windows prompt that copies PimaxMagic4All's system files (tool_dir), installs an MSI, and switches the layer of
// disabled_manifest on; each is left out when empty. True when the system files are in place or were not asked for. Blocks
bool install_elevated(const paths::fs::path& tool_dir, const paths::fs::path& msi, const std::string& disabled_manifest = "",
                      const RunElevated& run_elevated = {});

// The steps, for tests to replace. Empty ones are the real functions
struct Deps {
    std::function<paths::fs::path()> download;  // download_tool, returns its target
    std::function<bool(const paths::fs::path& tool_dir, const paths::fs::path& msi, const std::string& disabled)> install;
    std::function<bool(const paths::fs::path& tool_dir)> system_files_installed;
    std::function<bool()> system_files_present;
    std::function<bool()> steamvr_running;
    std::function<bool()> steamvr_installed;
    std::function<bool()> quad_views_installed;
    std::function<std::string()> quad_views_disabled;       // quad_views::disabled_manifest
    std::function<paths::fs::path()> download_quad_views;   // quad_views::download
};

// Everything between "nothing installed" and "ready". On a worker thread: downloads and waits for the Windows prompt, minutes
// at worst. tool_dir: DfrController::tool_dir(). progress runs on this thread when a step starts. Returns the folder set up,
// "" when SteamVR isn't installed and PimaxMagic4All was left out. Throws SetupError
paths::fs::path run(const paths::fs::path& tool_dir, const std::function<void(Step)>& progress = {}, const Deps& deps = {});

using Run = std::function<paths::fs::path(const paths::fs::path& tool_dir, const std::function<void(Step)>& progress)>;
// Runs it on a thread nobody waits for: it takes minutes at worst and can't be stopped, and the app's exit must go on to turn
// foveated rendering off in a running game. The answers come on the UI thread, while owner lives. thread and task: for the log
void run_detached(const char* thread, const char* task, const Run& run, const paths::fs::path& tool_dir, const std::weak_ptr<int>& owner,
                  const std::function<void(Step)>& progress, const std::function<void(const paths::fs::path& tool_dir)>& done,
                  const std::function<void(Failure)>& failed);

// After run(), on the UI thread: makes the controller use that folder. The UI then offers quad_views::apply_settings() when
// quad_views::installed()
void finish(DfrController& controller, const paths::fs::path& tool_dir);

}  // namespace dfr_setup
}  // namespace etvr
