// "Start and Stop With SteamVR": registers the app with SteamVR and tells when SteamVR quits (ovr/openvr_service.py).
// Not used on macOS
#pragma once
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/paths.hpp"
#include "platform/process.hpp"

namespace etvr {

class OpenVrSession;

inline constexpr const char* kOpenVrAppKey = "etvr.etvrapp";
inline constexpr const char* kOpenVrManifestName = "app.vrmanifest";
// How often a closed SteamVR is tried again, and a connected one is checked to be alive
inline constexpr double kSteamVrReconnectS = 5.0;
inline constexpr double kSteamVrLivenessS = 5.0;

// Whether SteamVR's server process runs. True when it can't be told, false on macOS. Lists the processes; any thread
bool vrserver_running();

// what() is the reason shown to the user, in English
struct OpenVrServiceError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct SteamVrNotRunning : OpenVrServiceError {  // applied later, once SteamVR starts
    using OpenVrServiceError::OpenVrServiceError;
};

// The vrmanifest SteamVR starts the app from; keys in the order Python writes them. binary, working_dir: absolute
nlohmann::ordered_json openvr_manifest(const paths::fs::path& binary, const paths::fs::path& working_dir);

struct OpenVrServiceDeps {
    std::function<std::unique_ptr<OpenVrSession>()> open;  // empty: open_openvr
    std::function<bool()> server_running;                  // empty: vrserver_running
    std::function<double()> clock = now_s;
    paths::fs::path binary = paths::from_utf8(process::self_command().front());
    paths::fs::path app_dir = paths::exe_dir();              // older versions kept their manifest here
    paths::fs::path manifest_dir = paths::user_data_dir();   // empty: app_dir
};

// Owns the app process's one OpenVR session. Connecting and the liveness check run on worker threads of its own, so
// poll_quit_event() never blocks. The other calls may block for a connection attempt (about 0.1 s) or, with SteamVR
// running, a registration. Thread-safe; destroy it on the UI thread
class OpenVrService {
public:
    explicit OpenVrService(OpenVrServiceDeps deps = {});
    ~OpenVrService();  // shutdown()
    OpenVrService(const OpenVrService&) = delete;
    OpenVrService& operator=(const OpenVrService&) = delete;

    // App start: takes gui_openvr_autostart over. When on, writes the registration anew without turning auto-launch back on
    // for a user who turned it off in SteamVR (a first registration turns it on). Failures are only logged
    void start(bool autostart);

    // The user switched the option: on registers with auto-launch, off removes the registration and disconnects. With
    // SteamVR closed, on is kept and applied when it starts. Throws OpenVrServiceError or std::filesystem::filesystem_error
    void set_autostart(bool enabled);

    // For ConfigStore::add_listener: applies gui_openvr_autostart when it is among the changes. On failure the option
    // counts as off here, and on_failed gets the reason, on the UI thread. Does nothing after shutdown()
    void on_config_update(const Json& changes);
    // The UI then sets gui_openvr_autostart back to false and shows tr("openvr.autostart_failed", {{"error", reason}}).
    // Set before the listener is added
    void set_on_failed(std::function<void(const std::string& reason)> on_failed);

    // UI thread, every frame; cheap. True once when SteamVR quits, already told that this app exits. Connects in the
    // background when SteamVR starts later, and lets go of one that crashed
    bool poll_quit_event();

    // App exit: closes the session and joins the workers. Leaves the registration. Idempotent
    void shutdown();

    bool autostart() const;
    bool connected() const;
    bool registered() const;  // with the SteamVR now connected to
    paths::fs::path manifest_path() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
