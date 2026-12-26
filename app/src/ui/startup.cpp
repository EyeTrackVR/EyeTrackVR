#include "ui/startup.hpp"

#include <cui/cui_app.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <optional>
#include <thread>

#include <opencv2/core/utility.hpp>

#include "camera/psvr2_toolkit.hpp"
#include "contrib/verification.hpp"
#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "core/ui_thread.hpp"
#include "core/version.hpp"
#include "pipeline/background_mode.hpp"
#include "platform/login_autostart.hpp"
#include "platform/os.hpp"
#include "platform/relaunch.hpp"
#include "platform/single_instance.hpp"
#include "platform/tray_icon.hpp"
#include "trackers/tracking_device.hpp"
#include "ui/app.hpp"
#include "ui/widgets.hpp"
#include "vr/dfr_monitor.hpp"
#include "vr/gaze_selftest.hpp"
#include "vr/integrations.hpp"

namespace etvr {

namespace {

const log::Logger logger("startup");

constexpr double kNoticeS = 8;        // never linger if nobody is at the desktop
constexpr double kShutdownLimitS = 8;  // whatever hangs, the process ends after this

// The app starts itself for work that needs a process of its own. nullopt: this is not such a process
std::optional<int> run_helper(const std::vector<std::string>& args) {
    if (args.empty()) return std::nullopt;
    const std::string& kind = args[0];
    if (kind == contrib::kVerificationFlag) return args.size() == 4 ? contrib::run_verification_helper(args[1], args[2], args[3]) : 1;
    if (kind == dfr_monitor::kArgument && args.size() > 1) {
        int port = 0;
        const char* const end = args[1].data() + args[1].size();
        const auto [rest, error] = std::from_chars(args[1].data(), end, port);
        return error == std::errc() && rest == end ? dfr_monitor::run(port) : 1;
    }
    if (kind == kUnregisterIntegrationsArg) {
        unregister_integrations();
        return 0;
    }
    if (kind == gaze_selftest::kArgument) return gaze_selftest::report_main();
    if (kind == gaze_selftest::kProbeArgument) return gaze_selftest::probe_main(args.size() > 1 ? args[1] : "");
    return std::nullopt;
}

struct Notice {
    std::string text;
    theme::Style style;
    double closes_at;
};

// The app is running already, with its window open: says so in a small window
void show_already_running() {
    ConfigStore config;
    config.load();
    const Settings settings = config.get()->settings;
    i18n::init(settings.gui_language);
    Notice notice{tr("openvr.already_running"), theme::Style(settings), now_s() + kNoticeS};
    const cui_app_desc window{.title = "EyeTrackVR",
                              .width = 420,
                              .height = 150,
                              .fixed_size = true,
                              .theme = notice.style.light ? CUI_THEME_LIGHT : CUI_THEME_DARK,
                              .accent = theme::kAccent,
                              .app_id = "eyetrackvr"};
    const auto frame = [](cui_ctx* ctx, void* data) {
        const Notice& notice = *static_cast<const Notice*>(data);
        const ui::Frame root(ctx, notice.style);
        const auto page = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL, .pad = 20, .gap = 12});
        ui::text(ctx, notice.text, {.width = CUI_FILL});
        ui::spacer(ctx);
        const auto buttons = ui::row(ctx, {.width = CUI_FILL});
        ui::spacer(ctx);
        const double left = notice.closes_at - now_s();
        if (ui::button(ctx, tr("dialog.ok"), {.look = ui::Look::Accent}) || cui_key_pressed(ctx, CUI_KEY_ENTER) ||
            cui_key_pressed(ctx, CUI_KEY_ESCAPE) || left <= 0)
            cui_app_quit(nullptr);
        cui_request_wakeup(ctx, static_cast<float>(std::max(left, 0.0)));
    };
    cui_app_run(&window, frame, &notice);
}

void load_settings(ConfigStore& config, bool cleared) {
    if (cleared) {
        // Blank settings, even if the old copy could not delete a file
        logger.info("Settings were cleared: starting on defaults with the setup wizard");
        config.save(false);
        return;
    }
    config.load();
    // A request of the last session, saved while it was under way
    config.edit([](Config& c) { c.settings.gui_recenter_eyes = false; }, true);
    psvr2::fix_saved_source(config);
}

[[noreturn]] void end_process(App& app, int code) {
    std::thread([code] {
        sleep_s(kShutdownLimitS);
        std::_Exit(code);
    }).detach();
    app.shutdown();
    ui_thread::close();
    log::shutdown();
    std::_Exit(code);
}

}  // namespace

int run_app(const std::vector<std::string>& args) {
    // Official ONNX Runtime builds report usage to Microsoft unless this is set before they load a model
    os::set_env("ORT_DISABLE_TELEMETRY", "1");
    if (const std::optional<int> code = run_helper(args)) return *code;
    // Makes webcams open faster on the MSMF backend: https://github.com/opencv/opencv/issues/17687
    os::set_env("OPENCV_VIDEOIO_MSMF_ENABLE_HW_TRANSFORMS", "0");
    // FFmpeg prints "[mjpeg @ ...] error dc" for every truncated frame of a wireless stream, e.g. one cut off at exit
    os::set_env("OPENCV_FFMPEG_LOGLEVEL", "-8", false);
    // Eye pictures are small: OpenCV's helper threads waste more time waiting for work than they save
    cv::setNumThreads(1);
    log::setup(kAppName);

    const auto has = [&](const char* argument) { return std::find(args.begin(), args.end(), argument) != args.end(); };
    const bool background = has(login_autostart::kBackgroundArg);
    const auto acquire = [] { return single_instance::acquire(); };
    // One copy per user. After Clear settings the old copy is still shutting down
    if (!(has(relaunch::kRelaunchArg) ? relaunch::acquire_after_relaunch(acquire) : acquire())) {
        logger.warning("EyeTrackVR is already running; this copy is exiting");
        // Nobody asked at a sign-in start, and a copy in the tray opens its window instead
        if (!background && !TrayIcon::signal_existing()) show_already_running();
        log::shutdown();
        return 0;
    }

    ConfigStore& config = *new ConfigStore;  // like the app: used until the process ends
    load_settings(config, has(relaunch::kClearedArg));
    const Settings settings = config.get()->settings;
    i18n::init(settings.gui_language);
    set_tracking_device(tracking_device_of(settings.gui_tracking_device));
    // Keeps the sign-in entry pointing at this copy
    if (settings.gui_background_mode || login_autostart::is_enabled()) login_autostart::set_enabled(settings.gui_background_mode);

    AppOptions options;
    options.window.title = kAppName;
    options.window.placement_file = paths::user_data("window.json");
    options.window.hidden = start_hidden(background, settings);
    App& app = *new App(config, std::move(options));
    const bool opened = app.run();
    if (!opened) logger.error("Could not open a window");
    end_process(app, opened ? 0 : 1);
}

}  // namespace etvr
