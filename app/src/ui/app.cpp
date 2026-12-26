#include "ui/app.hpp"

#include <thread>

#include "camera/camera.hpp"
#include "core/calibration_state.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "osc/streaming_target.hpp"
#include "pipeline/capture_sources.hpp"
#include "pipeline/face_runtime.hpp"
#include "platform/login_autostart.hpp"
#include "platform/os.hpp"
#include "platform/process.hpp"
#include "trackers/onnx_runtime.hpp"
#include "ui/algo_page.hpp"
#include "ui/bug_report_page.hpp"
#include "ui/data_collection_page.hpp"
#include "ui/dialogs.hpp"
#include "ui/face_panel.hpp"
#include "ui/settings_advanced_page.hpp"
#include "ui/settings_page.hpp"
#include "ui/tracking_page.hpp"
#include "ui/widgets.hpp"
#include "ui/wizard_page.hpp"
#include "vr/integrations.hpp"

namespace etvr {

namespace {

const log::Logger logger("app");

constexpr const char* kName = "EyeTrackVR";
constexpr double kUpdateCheckDelayS = 2.0;
constexpr double kTrimDelayS = 3.0;

TrackingControllerDeps with_overlay(TrackingControllerDeps deps, OverlayRuns& runs) {
    deps.eye.processor.center_overlay = [&runs](CalibrationEye& eye) { runs.start_center(eye); };
    return deps;
}

OscHooks osc_hooks(OverlayRuns& runs, bool vr_integrations) {
    OscHooks hooks;
    hooks.on_eye_info = [&runs](EyeId eye, const EyeInfo& info, bool single_eye) { runs.feed_gaze_preview(eye, info, single_eye); };
    if (vr_integrations) add_vr_integrations(hooks);
    return hooks;
}

void guarded(const char* what, const std::function<void()>& step) {
    try {
        step();
    } catch (const std::exception& e) {
        logger.error("{} failed: {}", what, e.what());
    }
}

// macOS, see leaves_model_copies(). Going through the temporary folder can take seconds, so another program does it, after this
// one has ended. Names are onnxruntime-<uuid>-<process id>-<number>.model.mlmodel and .mlmodelc
void remove_model_copies_later() {
    constexpr const char* kCommand =
        "while kill -0 $0 2>&-; do sleep 0.1; done; exec nice find \"$(getconf DARWIN_USER_TEMP_DIR)\" -maxdepth 1 "
        "-name \"onnxruntime-*-*-*-*-*-$0-*\" -exec rm -rf {} +";
    process::spawn({.args = {"/bin/sh", "-c", kCommand, std::to_string(process::current_pid())}, .detached = true});
}

}  // namespace

App::App(ConfigStore& config, AppOptions options)
    : config_(config), queue_(kOscQueueSize), runs_(config),
      tracking_(config, queue_, with_overlay(std::move(options.tracking), runs_), options.window.hidden),
      actions_(config, tracking_, runs_), osc_(config, queue_, osc_hooks(runs_, options.vr_integrations), std::move(options.osc)),
      dfr_(config, std::move(options.dfr)),
      update_(config, {.quit = [this] { shell_.quit(); }, .to_front = [this] { open_window(); }}, kAppName,
              std::move(options.updates)),
      offers_(config, [this](const CaptureSource& left, const CaptureSource& right) { tracking_.set_sources(left, right); },
              std::move(options.offers)),
      shell_(config, std::move(options.window)) {
    start_openvr();
    streaming_target::use_auto_on_frame(config_, os::is_steam_frame());
    start_osc();
    if (config_.get()->settings.gui_quest_link) quest_link::start(config_);
    start_dfr();
    add_pages(options.service);

    // From here on work may be posted; it runs with the first frames
    config_.add_listener([this, running = running_](const Json& changes) {
        if (*running) on_config_update(changes);
    });
    calibration_state::set_user_notifier([this](std::string_view key) {
        post([key = std::string(key)] { dialogs::show_message(kName, tr(key)); });
    });
    shell_.set_tick([this] { tick(); });
    shell_.set_on_page([this](const std::string&) {
        // The cameras run on every page, so changes there show their effect. After the page was drawn: this may block
        post([this] { tracking_.apply_sources(); });
        trim_heap_later();
    });
    post([this] { sync_background_mode(); });
    trim_heap_later();
    tracking_.scan();
    first_run();
    ui_thread::post_after(kUpdateCheckDelayS, while_running([this] { check_for_update(); }));
}

App::~App() { shutdown(); }

std::function<void()> App::while_running(std::function<void()> work) const {
    return [running = running_, work = std::move(work)] {
        if (*running) work();
    };
}

void App::post(std::function<void()> work) const { ui_thread::post(while_running(std::move(work))); }

// ---- Construction ----

void App::start_openvr() {
    if (os::kIsMac) return;
    openvr_ = std::make_unique<OpenVrService>();
    openvr_->set_on_failed([this, running = running_](const std::string& reason) {
        if (!*running) return;
        config_.edit([](Config& config) { config.settings.gui_openvr_autostart = false; }, true);
        dialogs::show_message(tr("openvr.warning_title"), tr("openvr.autostart_failed", {{"error", reason}}));
    });
    config_.add_listener([this, running = running_](const Json& changes) {
        if (*running) openvr_->on_config_update(changes);
    });
    openvr_->start(config_.get()->settings.gui_openvr_autostart);
}

void App::start_osc() {
    config_.add_listener([this, running = running_](const Json& changes) {
        if (*running) osc_changes_.add(changes);
    });
    osc_.add_setting_listeners("gui_osc_recenter_address",
                               {[this](const OscArgs& args) { tracking_.eye(EyeId::Right).osc_recenter(args); },
                                [this](const OscArgs& args) { tracking_.eye(EyeId::Left).osc_recenter(args); }});
    osc_.add_setting_listeners("gui_osc_recalibrate_address", {[this](const OscArgs& args) { actions_.osc_recalibrate(args); }});
    osc_.start();
}

void App::start_dfr() {
    dfr_.set_panel_actions({.recalibrate = while_running([this] { actions_.toggle_calibration(); }),
                            .recenter = while_running([this] { tracking_.press_recenter(); }),
                            .refine = while_running([this] { actions_.toggle_refinement(); }),
                            .refine_state =
                                [this] {
                                    const auto state = actions_.refine_state();
                                    return std::pair(state.available, state.refined);
                                }});
    dfr_.set_scene_wanted(config_.get()->settings.gui_background_mode);
    dfr_.start();
}

void App::add_pages(http::Client* service) {
    contrib::ContributionSession::Options data;
    contrib::ReportSession::Options report;
    data.client.http = report.client.http = service;
    recorder_ = std::make_unique<contrib::DataCollection>(config_, [this] {
        std::vector<contrib::RecordedEye> eyes;
        for (EyeRuntime* eye : tracking_.started_eyes()) eyes.push_back({eye->eye_id(), &eye->camera()});
        return eyes;
    });
    const AppContext context = shell_.context();
    auto wizard = std::make_unique<WizardPage>(context, tracking_, dfr_);
    if (config_.get()->face_camera) {
        face_ = std::make_unique<FaceRuntime>(config_, tracking_.camera_deps(), [this](const FaceShapes& shapes, bool active) {
            osc_.output_camera_face(shapes, active);
        });
        face_panel_ = std::make_unique<FacePanel>(config_, tracking_, *face_);
    }
    auto advanced = std::make_unique<SettingsAdvancedPage>(context, tracking_, queue_, dfr_, SettingsPageDeps{.face = face_panel_.get()});
    shell_.add_page("tracking", std::make_unique<TrackingPage>(context, tracking_, actions_, *advanced, [w = wizard.get()] { return w->paused(); }, face_panel_.get()));
    shell_.add_page("settings", std::make_unique<SettingsPage>(context, osc_, *advanced));
    shell_.add_page("algo", std::make_unique<AlgoPage>(context, tracking_, runs_, *advanced));
    shell_.add_page(SettingsAdvancedPage::kId, std::move(advanced));
    shell_.add_page("wizard", std::move(wizard));
    shell_.add_page("data", std::make_unique<DataCollectionPage>(context, *recorder_, std::move(data)));
    shell_.add_page("bug", std::make_unique<BugReportPage>(context, std::move(report)));
    shell_.set_help_buttons([this](cui_ctx* ctx) { help_buttons(ctx); });
    shell_.add_overlay([this](cui_ctx* ctx) { update_.frame(ctx); });
}

// Before the first apply_sources(), which writes the source fields to the configuration
void App::first_run() {
    switch (first_run_action(*config_.get())) {
        case FirstRun::None: break;
        case FirstRun::MarkDone:
            config_.edit([](Config& config) { config.settings.gui_setup_wizard_done = true; }, true);
            break;
        case FirstRun::Open: shell_.show("wizard"); break;
    }
}

// ---- Every frame ----

void App::tick() {
    if (openvr_ && openvr_->poll_quit_event()) {
        logger.info("SteamVR quit, shutting down EyeTrackApp");
        shell_.quit();
        return;
    }
    tracking_.tick();
    background_tick(false);
    if (face_) face_->tick(tracking_.paused(), shell_.visible() && (shell_.current() == "tracking" || shell_.current() == SettingsAdvancedPage::kId));
    offers_.tick(shell_.current() == "tracking", shell_.visible(), tracking_.paused());
}

void App::help_buttons(cui_ctx* ctx) {
    const bool small = ui::small_footer(ctx);
    if (shell_.current() != DataCollectionPage::kId && ui::button(ctx, tr("tracking.contribute_data_btn"), {.small = small, .id = "contribute"}))
        shell_.show(DataCollectionPage::kId);
    if (ui::button(ctx, tr("tracking.bug_report_btn"), {.small = small, .id = "report"})) shell_.show("bug");
}

// Not on top of the first-run setup wizard. Started in the background: once the user opens the window
void App::check_for_update() {
    if (!config_.get()->settings.gui_setup_wizard_done) return;
    shell_.set_on_first_visible([this] { update_.check_at_startup(); });
}

// Once whatever is loading now has been loaded: that leaves much freed memory behind
void App::trim_heap_later() {
    ui_thread::post_after(kTrimDelayS, while_running([this, turn = ++trims_] {
        if (turn == trims_) os::trim_heap();
    }));
}

// ---- Run in background ----

// Runs on the thread that changed the setting
void App::on_config_update(const Json& changes) {
    trim_heap_later();  // it may be another tracker or model
    if (changes.contains("gui_language"))
        post([this] {
            tray_.reset();  // its menu is in the old language
            sync_background_mode();
        });
    const auto enabled = changes.find("gui_background_mode");
    if (enabled == changes.end()) return;
    login_autostart::set_enabled(enabled->get<bool>());
    post([this] { sync_background_mode(); });
}

// Puts the tray icon up or takes it down to match the setting
void App::sync_background_mode() {
    const bool enabled = config_.get()->settings.gui_background_mode;
    dfr_.set_scene_wanted(enabled);  // the SteamVR game monitor runs for it
    if (enabled && !tray_ && TrayIcon::supported()) {
        auto tray = std::make_unique<TrayIcon>(
            kName, paths::resource("assets/images/logo.ico"), [this] { post([this] { open_window(); }); },
            [this] { post([this] { shell_.quit(); }); },
            TrayIcon::Labels{.open = tr("background.tray_open"), .quit = tr("background.tray_quit")});
        if (tray->start())
            tray_ = std::move(tray);
        else
            logger.warning("Run in background: no tray icon, minimizing to the taskbar instead");
    } else if (!enabled) {
        tray_.reset();
    }
    shell_.set_minimize_to_tray(tray_ != nullptr);
    if (!tray_) shell_.show_minimized();  // nothing to bring a hidden window back from
    background_tick(true);
}

void App::background_tick(bool force) {
    if (!tracking_.background_tick(shell_.visible(), [this] { return dfr_.running_game(); }, force) || !tray_) return;
    const std::string status = tracking_.background_status();
    tray_->set_status(status, std::string(kName) + " - " + status);
}

void App::open_window() {
    shell_.show_window();
    background_tick(true);
}

// ---- The end ----

void App::shutdown() {
    if (std::exchange(shut_down_, true)) return;
    logger.info("Exiting EyeTrackApp");
    calibration_state::set_user_notifier({});
    // Whatever fails, the next step must run: a game's foveated rendering, an overlay or a camera must not stay on
    guarded("Removing the tray icon", [&] { tray_.reset(); });
    guarded("Stopping the overlay", [&] { runs_.request_stop(); });
    guarded("Closing the pages", [&] {
        shell_.close_pages();
        recorder_.reset();
    });
    guarded("Saving the camera settings", [&] {
        if (face_) face_->request_stop();
        tracking_.request_stop();
        tracking_.flush_save();
    });
    *running_ = false;  // not before: the pages' last changes still reach the listeners
    // None of these waits for another one
    std::thread dfr([this] { guarded("Turning foveated rendering off", [&] { dfr_.stop(); }); });
    std::thread osc([this] {
        guarded("Stopping OSC", [&] {
            osc_changes_.stop();
            osc_.shutdown();
        });
    });
    guarded("Stopping the cameras", [&] {
        // One on the network may be waiting for a picture that never comes, and needs no closing
        const ConfigPtr config = config_.get();
        const auto local = [](const CaptureSource& source) { return has_source(source) && !is_http_capture_source(source); };
        tracking_.stop(local(config->left_eye.capture_source) || local(config->right_eye.capture_source) ? 0.5 : 0.2);
        runs_.stop();
    });
    dfr.join();
    osc.join();
    if (openvr_) guarded("OpenVR shutdown", [&] { openvr_->shutdown(); });
    if (face_ && !face_->stop(0.2)) (void)face_.release();  // the process ends anyway
    face_.reset();
    if (leaves_model_copies()) guarded("Removing copies of the models", remove_model_copies_later);
}

}  // namespace etvr
