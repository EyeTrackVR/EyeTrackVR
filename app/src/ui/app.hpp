// The running app: builds the engine, the pages and what connects them, does the work of every frame, and shuts all of it down
// in order (AppUI and the end of main() in eyetrackapp.py)
#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <string>

#include "calibration/calibration_actions.hpp"
#include "calibration/overlay_runs.hpp"
#include "contrib/data_collection.hpp"
#include "core/config.hpp"
#include "osc/osc.hpp"
#include "pipeline/tracking_controller.hpp"
#include "platform/http.hpp"
#include "platform/tray_icon.hpp"
#include "ui/app_offers.hpp"
#include "ui/changes_worker.hpp"
#include "ui/shell.hpp"
#include "ui/update_dialog.hpp"
#include "vr/dfr.hpp"
#include "vr/openvr_service.hpp"

namespace etvr {

class FacePanel;
class FaceRuntime;

// The seams for tests; the defaults are the real things
struct AppOptions {
    ShellOptions window;  // hidden: the app starts in the background, with the cameras off
    TrackingControllerDeps tracking;
    OscDeps osc;
    DfrDeps dfr;
    AppOfferChecks offers;
    UpdateDialog::Engine updates = UpdateDialog::Engine::real();
    http::Client* service = nullptr;  // for contributions and bug reports; nullptr: the real one
    bool vr_integrations = true;  // false leaves the SteamVR driver and the OpenXR layer of this PC alone
};

// One per process, on the UI thread. config must be loaded, the language set, and both outlive this
class App {
public:
    // Starts everything but the cameras and the window
    explicit App(ConfigStore& config, AppOptions options = {});
    ~App();  // shutdown()
    App(const App&) = delete;
    App& operator=(const App&) = delete;

    // Connects the cameras, shows the window and blocks until it closes, by the user, the tray icon or SteamVR. False without
    // a window
    bool run() {
        // Not with the first page: the models load while the system opens the window
        tracking_.apply_sources();
        return shell_.run();
    }
    // The steps before the process ends, in their order. Takes some seconds at worst. Idempotent
    void shutdown();

    Shell& shell() { return shell_; }
    TrackingController& tracking() { return tracking_; }

private:
    void start_openvr();
    void start_osc();
    void start_dfr();
    void add_pages(http::Client* service);
    void first_run();
    void tick();
    void help_buttons(cui_ctx* ctx);
    void check_for_update();
    void trim_heap_later();

    // Run in background
    void on_config_update(const Json& changes);
    void sync_background_mode();
    void background_tick(bool force);
    void open_window();

    // The work, for as long as this runs: calls that come during or after shutdown() do nothing
    std::function<void()> while_running(std::function<void()> work) const;
    void post(std::function<void()> work) const;

    ConfigStore& config_;
    std::unique_ptr<OpenVrService> openvr_;  // not on macOS
    OscQueue queue_;
    OverlayRuns runs_;
    TrackingController tracking_;
    CalibrationActions actions_;
    OscManager osc_;
    std::unique_ptr<FaceRuntime> face_;
    std::unique_ptr<FacePanel> face_panel_;
    ChangesWorker osc_changes_{"OSC", [this](const Json& changes) { osc_.update(changes); }};  // that may take a second
    DfrController dfr_;
    std::unique_ptr<contrib::DataCollection> recorder_;
    UpdateDialog update_;
    AppOffers offers_;
    std::unique_ptr<TrayIcon> tray_;
    Shell shell_;
    std::shared_ptr<std::atomic<bool>> running_ = std::make_shared<std::atomic<bool>>(true);
    std::atomic<int> trims_{0};
    bool shut_down_ = false;
};

}  // namespace etvr
