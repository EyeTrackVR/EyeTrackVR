#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/calibration_state.hpp"
#include "core/clock.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "doctest.h"
#include "pipeline/fake_cameras.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "ui/app.hpp"
#include "ui/dialogs.hpp"
#include "ui/page_test.hpp"
#include "ui/settings_advanced_page.hpp"
#include "ui/shot.hpp"

using namespace etvr;
using test::Shot;
namespace fs = std::filesystem;

namespace {

// Before anything asks for the user's folder: the pages look at recordings, reports and the setup of VR there
const bool home_moved = [] {
    static const private_files::TempDir home("etvr-ui-");
    for (const char* name : {"HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "LOCALAPPDATA", "APPDATA", "USERPROFILE"})
        os::set_env(name, paths::to_utf8(home.path()));
    return true;
}();

// ---- The window's shell ----

struct LoggedPage : Page {
    std::vector<std::string>& log;
    std::string name;
    LoggedPage(std::vector<std::string>& log, std::string name) : log(log), name(std::move(name)) {}
    ~LoggedPage() override { log.push_back("end " + name); }
    const std::string& title() const override { return name; }
    void on_show() override { log.push_back("show " + name); }
    void on_hide() override { log.push_back("hide " + name); }
    void tick() override { log.push_back("tick " + name); }
    void frame(cui_ctx*) override { log.push_back("draw " + name); }
};

}  // namespace

TEST_CASE("a hidden window goes on ticking without drawing") {
    private_files::TempDir folder{"etvr-ui-"};
    ConfigStore config(folder.path());
    std::vector<std::string> log;
    Shell shell(config, {.hidden = true});
    shell.add_page("one", std::make_unique<LoggedPage>(log, "one"));
    shell.set_tick([&] { log.push_back("tick"); });
    shell.set_on_page([&](const std::string& page) { log.push_back("on page " + page); });
    shell.set_on_first_visible([&] { log.push_back("first visible"); });
    Shot shot;
    const auto frame = [&] {
        log.clear();
        shot.raw_frames([&](cui_ctx* ctx) { shell.frame(ctx); });
        return log;
    };
    using Log = std::vector<std::string>;
    CHECK_FALSE(shell.visible());
    CHECK(frame() == Log{"tick", "show one", "on page one", "tick one"});
    CHECK(frame() == Log{"tick", "tick one"});
    shell.show_window();
    CHECK(shell.visible());
    CHECK(frame() == Log{"first visible", "tick", "tick one", "draw one"});
    shell.hide_window();
    CHECK(frame() == Log{"tick", "tick one"});
    shell.show_window();
    CHECK(frame() == Log{"tick", "tick one", "draw one"});

    log.clear();
    shell.close_pages();
    CHECK(log == Log{"hide one", "end one"});
    CHECK(frame() == Log{"tick"});
}

// ---- Offers ----

namespace {

// AppOffers with a made-up PC, and the dialogs on a screen
struct Offers {
    private_files::TempDir folder{"etvr-ui-"};
    ConfigStore config{folder.path()};
    std::optional<QuestSwitchOffer> quest;
    std::vector<std::string> running;
    bool missing = false;
    double now = 100;
    std::vector<std::pair<CaptureSource, CaptureSource>> set;
    Shot shot;
    AppOffers offers{config,
                     [this](const CaptureSource& left, const CaptureSource& right) { set.emplace_back(left, right); },
                     {.quest = [this] { return quest; },
                      .running = [this](std::string_view name) { return std::find(running.begin(), running.end(), name) != running.end(); },
                      .module_missing = [this] { return missing; },
                      .clock = [this] { return now; }}};

    Offers() {
        ui_thread::drain();
        dialogs::clear();
    }
    ~Offers() { dialogs::clear(); }

    void frames(int count = 40) {
        for (int i = 0; i < count; i++) {
            ui_thread::drain();
            shot.frames([](cui_ctx* ctx) { dialogs::frame(ctx); });
        }
    }
    // Looks again after some time. True when a question is on the screen then
    bool asks(double later = vrcft_app::kCheckIntervalS, bool tracking_page = true, bool visible = true, bool paused = false) {
        now += later;
        offers.tick(tracking_page, visible, paused);
        offers.wait_for_check();
        frames();
        return dialogs::active();
    }
    void answer(cui_key key) {
        shot.key(key, [](cui_ctx* ctx) { dialogs::frame(ctx); });
        frames();
    }
    // The left button of the two
    void answer_no() {
        shot.key(CUI_KEY_TAB, [](cui_ctx* ctx) { dialogs::frame(ctx); });
        answer(CUI_KEY_ENTER);
    }
};

QuestSwitchOffer quest_offer(const char* mode) {
    QuestSwitchOffer offer;
    offer.device.name = "Quest Pro";
    offer.device.address = "192.168.0.7";
    offer.device.mode = mode;
    offer.left = std::string("hmd://left");
    offer.right = std::string("hmd://right");
    return offer;
}

}  // namespace

TEST_CASE("a Quest's change is offered once, on the Tracking page") {
    Offers t;
    CHECK_FALSE(t.asks(1));
    t.quest = quest_offer(kQuestModeTrack);
    CHECK_FALSE(t.asks(1, false));             // another page
    CHECK_FALSE(t.asks(1, true, true, true));  // cameras off in the background
    REQUIRE(t.asks(1));
    t.shot.keep("offer-quest");
    t.answer(CUI_KEY_ESCAPE);
    CHECK(t.set.empty());
    CHECK_FALSE(t.asks(1));  // answered

    t.quest = quest_offer(kQuestModeStream);
    REQUIRE(t.asks(1));
    t.answer(CUI_KEY_ENTER);
    REQUIRE(t.set.size() == 1);
    CHECK(source_text(t.set[0].first) == "hmd://left");
    CHECK(source_text(t.set[0].second) == "hmd://right");

    t.quest.reset();  // it was taken
    CHECK_FALSE(t.asks(1));
    t.quest = quest_offer(kQuestModeStream);
    CHECK(t.asks(1));
}

TEST_CASE("VRCFaceTracking next to the built-in output: one of them should send") {
    Offers t;
    t.running = {vrcft_app::kProcessName};
    t.missing = true;
    CHECK_FALSE(t.asks(6, false));
    CHECK_FALSE(t.asks(6, true, false));  // nobody would see it
    REQUIRE(t.asks(6));
    t.shot.keep("offer-vrcft");
    t.answer(CUI_KEY_ESCAPE);
    CHECK(t.config.get()->settings.gui_vrcft_offer);
    CHECK_FALSE(t.asks(6));  // closed without an answer: not again before the next start

    Offers yes;
    yes.running = t.running;
    REQUIRE(yes.asks());
    yes.answer(CUI_KEY_ENTER);
    CHECK_FALSE(yes.config.get()->settings.gui_pyvrcft);
    CHECK(yes.config.get()->settings.gui_osc_vrcft_v2);
    CHECK(yes.config.get()->settings.gui_use_module);
    CHECK_FALSE(yes.asks());

    Offers no;
    no.running = t.running;
    REQUIRE(no.asks());
    no.answer_no();
    CHECK(no.config.get()->settings.gui_pyvrcft);
    CHECK_FALSE(no.config.get()->settings.gui_vrcft_offer);
    CHECK(fs::exists(no.config.file()));
    CHECK_FALSE(no.asks());
}

TEST_CASE("Babble's mouth tracking is offered, with VRCFaceTracking as a choice of two") {
    Offers alone;
    alone.running = {"Babble_App"};
    REQUIRE(alone.asks());
    alone.shot.keep("offer-babble");
    alone.answer(CUI_KEY_ENTER);
    CHECK(alone.config.get()->settings.gui_babble);

    Offers both;
    both.running = alone.running;
    both.running.push_back(vrcft_app::kProcessName);
    REQUIRE(both.asks());
    both.shot.keep("offer-vrcft-babble");
    both.answer(CUI_KEY_ENTER);  // use EyeTrackVR
    CHECK(both.config.get()->settings.gui_babble);
    CHECK(both.config.get()->settings.gui_pyvrcft);
    CHECK_FALSE(both.config.get()->settings.gui_vrcft_offer);
}

// ---- The app ----

namespace {

struct SilentClient : OscClient {
    bool send_message(const std::string&, const OscArgs&) override { return true; }
};

struct NoCompanion : dfr::Companion {
    void ensure(bool) override {}
    void stop() override {}
    uint64_t connection() const override { return 0; }
    bool send(const Json&) override { return false; }
};

// The service for contributions and bug reports is out of reach
struct NoService : http::Client {
    http::Response send(const http::Request&) override { throw http::Error(http::ErrorKind::Refused, "offline"); }
    std::unique_ptr<http::Stream> open(const http::Request&) override { throw http::Error(http::ErrorKind::Refused, "offline"); }
};

// The real app without cameras, a network, VR or other programs
struct Running {
    private_files::TempDir folder{"etvr-ui-"};
    ConfigStore config{folder.path()};
    NoService service;
    std::atomic<int> update_checks{0};
    std::mutex mutex;
    std::vector<std::string> errors;  // the shell's: a page that failed
    Shot shot;
    std::unique_ptr<App> app;

    explicit Running(const std::function<void(Config&)>& change = {}, bool hidden = false, const test::ShotOptions& look = {},
                     pipeline_test::FakeCameras* cameras = nullptr)
        : shot(look) {
        ui_thread::drain();
        dialogs::clear();
        log::set_sink([this](log::Level level, std::string_view, std::string_view message) {
            const std::lock_guard lock(mutex);
            if (level >= log::Level::Error && message.starts_with("Error in ")) errors.emplace_back(message);
        });
        config.edit([&](Config& c) {
            Settings& s = c.settings;
            s.gui_setup_wizard_done = true;
            s.gui_light_mode = look.light;
            s.gui_language = look.language;
            s.gui_update_check = s.gui_quest_link = s.gui_ROSC = s.gui_pyvrcft = s.gui_foveation_gaze = false;
            if (change) change(c);
        });
        AppOptions options;
        if (cameras) options.tracking.eye.camera = cameras->deps();
        options.window.hidden = hidden;
        options.tracking.searches = {.uvc = [] { return std::vector<UvcCamera>{}; },
                                     .network = [] { return std::vector<std::string>{}; },
                                     .serial = [](const std::vector<CaptureSource>&) {
                                         return std::vector<std::pair<std::string, std::string>>{};
                                     }};
        options.tracking.steam_frame = false;
        options.tracking.timer_resolution = [](bool) {};
        options.osc.open_client = [](const std::string&, int) { return std::make_unique<SilentClient>(); };
        options.dfr.registry = nullptr;
        options.dfr.companion = [](dfr::Companion::OnMessage) { return std::make_unique<NoCompanion>(); };
        options.dfr.steamvr_running = options.dfr.dfr_ui_running = options.dfr.steamvr_installed = [] { return false; };
        options.offers.quest = [] { return std::optional<QuestSwitchOffer>(); };
        options.offers.running = [](std::string_view) { return false; };
        options.vr_integrations = false;
        options.service = &service;
        options.updates.check = [this](const std::string&, bool, const std::string&) {
            update_checks++;
            return std::optional<updater::Update>();
        };
        app = std::make_unique<App>(config, std::move(options));
    }
    ~Running() {
        app.reset();
        dialogs::clear();
        log::set_sink(nullptr);
    }

    void frames(int count = 3) {
        shot.raw_frames([this](cui_ctx* ctx) { app->shell().frame(ctx); }, count);
    }
    // Until done says so. False after some seconds
    bool until(const std::function<bool()>& done) {
        for (const double end = now_s() + 5; !done(); sleep_s(0.02)) {
            if (now_s() > end) return false;
            frames(1);
        }
        return true;
    }
    void show(const std::string& page) {
        app->shell().show(page);
        frames();
        CHECK(app->shell().current() == page);
    }
    void check_no_errors() {
        const std::lock_guard lock(mutex);
        CHECK(errors == std::vector<std::string>{});
    }
};

constexpr const char* kPages[] = {"tracking", "settings", "algo", "settings_advanced", "wizard", "data", "bug"};
// Refuses the connection at once
constexpr const char* kNoCamera = "http://127.0.0.1:9/";

}  // namespace

TEST_CASE("the first start opens the setup wizard") {
    Running first([](Config& c) { c.settings.gui_setup_wizard_done = false; });
    first.frames();
    CHECK(first.app->shell().current() == "wizard");
    first.show("tracking");
    first.check_no_errors();
}

TEST_CASE("an older version's settings count as set up") {
    Running run([](Config& c) {
        c.settings.gui_setup_wizard_done = false;
        c.eye(EyeId::Right).capture_source = std::string(kNoCamera);
    });
    run.frames();
    CHECK(run.app->shell().current() == "tracking");
    CHECK(run.config.get()->settings.gui_setup_wizard_done);
}

TEST_CASE("every page opens, in every size, look and language") {
    struct Look {
        int width, height;
        bool light;
        const char* language;
    };
    std::vector<Look> looks{{900, 760, false, "en"}};
    if (std::getenv("ETVR_SHOTS")) {
        looks.clear();
        for (const char* language : {"en", "de", "ru", "ja"})
            for (const auto& [width, height] : {std::pair(720, 540), std::pair(900, 760), std::pair(1400, 900)})
                looks.push_back({width, height, width == 900, language});
    }
    for (const Look& look : looks) {
        Running run([](Config& c) { c.settings.gui_osc_vrcft_v2 = true; }, false, {look.width, look.height, look.light, look.language});
        for (const char* page : kPages) {
            run.show(page);
            run.frames(30);
            run.shot.keep(fmt::format("app-{}-{}-{}", page, look.width, look.language));
        }
        run.show("settings");
        cui_input_focus(run.shot.ctx(), false);
        run.frames(30);
        run.shot.keep(fmt::format("app-paused-{}-{}", look.width, look.language));
        run.check_no_errors();
        i18n::init("en");
    }
}

TEST_CASE("the preview and both footer groups fit at the minimum window size") {
    // Long texts in the font that comes with the app: others differ in width between computers
    Running run({}, false, {.width = 720, .height = 540, .language = "de"});
    run.show("algo");
    const auto preview = test::widget_rect(run.shot.ctx(), {"algo"}, "###preview");
    const auto help = test::widget_rect(run.shot.ctx(), {}, "###report");
    const auto settings = test::widget_rect(run.shot.ctx(), {}, "###advanced");
    CHECK(preview.h > 0);
    CHECK(help.h > 0);
    CHECK(help.y == settings.y);
    CHECK(help.x + help.w < settings.x);
    CHECK(preview.y + preview.h < help.y);
    i18n::init("en");
}

TEST_CASE("the opt-in face camera connects beside the eyes and is cropped in Advanced") {
    {
        Running defaults;
        defaults.frames();
        CHECK(test::widget_rect(defaults.shot.ctx(), {"tracking", "face source"}, "box").w == 0);
    }
    pipeline_test::FakeCameras cameras;
    Running run([](Config& c) {
        c.face_camera = config_from_json({{"settings", {{"gui_face_tracking", true}}}}).face_camera;
        c.left_eye.capture_source = 0;
    }, false, {.width = 720, .height = 540, .language = "de"}, &cameras);
    run.show("tracking");
    auto* ctx = run.shot.ctx();
    const auto click = [&](cui_rect at) {
        REQUIRE(at.w > 0);
        run.shot.move_to(at);
        run.frames(1);
        run.shot.press();
        run.frames(1);
        run.shot.release();
        run.frames(2);
    };
    const auto choose = [&](const char* camera) {
        click(test::widget_rect(ctx, {"tracking", "face source"}, "box"));
        cui_input_key(ctx, CUI_KEY_A, true, CUI_MOD_PRIMARY);
        run.frames(1);
        cui_input_key(ctx, CUI_KEY_A, false, 0);
        cui_input_key(ctx, CUI_KEY_NONE, false, 0);
        run.shot.type(camera);
        run.frames(2);
        click(test::widget_rect(ctx, {"tracking"}, "###connect"));
    };
    const auto saved = [&] { return run.config.get()->face_camera->capture_source; };
    run.shot.keep("face-empty");
    choose("0");  // the left eye's
    CHECK_FALSE(has_source(saved()));
    choose("2");
    CHECK(saved() == CaptureSource{2});
    const auto face_shown = [&] {  // the fake camera's light picture, at the right end of the row
        const cv::Mat pixels = run.shot.pixels();
        return pixels.at<cv::Vec4b>(100 * pixels.rows / 540, 680 * pixels.cols / 720)[0] > 120;
    };
    CHECK_FALSE(face_shown());
    CHECK(run.until(face_shown));
    CHECK(cameras.open_now == 2);
    run.shot.move(10, 10);
    run.frames(15);
    run.shot.keep("face-tracking");

    run.show(SettingsAdvancedPage::kId);
    click(test::widget_rect(ctx, {"settings_advanced"}, "camera group"));
    const auto rect = [&](const char* id) { return test::widget_rect(ctx, {"settings_advanced", "face"}, id); };
    REQUIRE(run.until([&] { return rect("crop").w > 0; }));
    const auto area = rect("crop");
    run.shot.move(area.x + area.w / 4, area.y + area.h / 4);
    run.frames(1);
    run.shot.press();
    run.frames(1);
    run.shot.move(area.x + area.w * 0.75f, area.y + area.h * 0.75f);
    run.frames(1);
    run.shot.release();
    run.frames(2);
    click(rect("turn right"));
    click(rect("flip h"));
    run.shot.move(10, 10);
    run.frames(15);
    run.shot.keep("face-crop");
    ConfigStore stored(run.folder.path());
    stored.load();
    const auto config = stored.get();
    REQUIRE(config->face_camera);
    CHECK(config->face_camera->capture_source == CaptureSource{2});
    CHECK(config->face_camera->rotation_angle == 270);
    CHECK(config->face_camera->next_flip_h);
    REQUIRE(config->face_camera->next_crop);
    CHECK(config->face_camera->next_crop->at(2) == doctest::Approx(0.5));
    CHECK_FALSE(config->settings.gui_next_crop_enabled);
    CHECK(config->left_eye.rotation_angle == 0);
    run.show("settings");
    CHECK(run.until([&] { return cameras.open_now == 1; }));  // the left eye's
    run.check_no_errors();
    i18n::init("en");
}

TEST_CASE("changing the page connects the cameras typed in") {
    Running run;
    run.frames();
    CHECK_FALSE(run.app->tracking().any_started());
    run.app->tracking().set_field(EyeId::Left, kNoCamera);
    run.show("settings");
    run.frames();
    CHECK(source_text(run.config.get()->eye(EyeId::Left).capture_source) == kNoCamera);
    CHECK(run.app->tracking().any_started());
    run.app->shutdown();
    CHECK_FALSE(run.app->tracking().any_started());
}

TEST_CASE("both tabs open the same advanced page and Back returns to the caller") {
    Running run([](Config& c) { c.settings.gui_osc_vrcft_v2 = true; });
    const auto press = [&](cui_rect rect) {
        REQUIRE(rect.w > 0);
        run.shot.move_to(rect);
        run.frames(1);
        run.shot.press();
        run.frames(1);
        run.shot.release();
        run.frames();
    };
    for (const char* tab : {"algo", "settings"}) {
        run.show(tab);
        CHECK(test::widget_rect(run.shot.ctx(), {}, "###vrcft").w == 0);
        press(test::widget_rect(run.shot.ctx(), {}, "###advanced"));
        CHECK(run.app->shell().current() == "settings_advanced");
        CHECK(test::widget_rect(run.shot.ctx(), {"settings_advanced"}, "tracking group").w > 0);
        CHECK(test::widget_rect(run.shot.ctx(), {"settings_advanced"}, "###accept").w == 0);
        press(test::widget_rect(run.shot.ctx(), {"settings_advanced"}, "###back"));
        CHECK(run.app->shell().current() == tab);
    }
    run.check_no_errors();
}

TEST_CASE("started in the background, the cameras wait for the window") {
    Running run([](Config& c) { c.settings.gui_background_mode = true; }, true);
    run.app->tracking().set_field(EyeId::Right, kNoCamera);
    run.frames();
    CHECK_FALSE(run.app->shell().visible());
    CHECK(run.app->tracking().paused());
    CHECK_FALSE(run.app->tracking().any_started());
    run.app->shell().show_window();
    CHECK(run.until([&] { return !run.app->tracking().paused(); }));
    CHECK(run.app->tracking().any_started());
}

TEST_CASE("the update check at the start waits for the window") {
    Running run([](Config& c) { c.settings.gui_background_mode = c.settings.gui_update_check = true; }, true);
    run.frames();
    run.app->shell().hide_window();  // without a tray icon it went to the taskbar
    const double start = now_s();
    run.until([&] { return now_s() > start + 2.2; });
    CHECK(run.update_checks == 0);
    run.app->shell().show_window();
    CHECK(run.until([&] { return run.update_checks > 0; }));
    CHECK(run.update_checks == 1);
}

TEST_CASE("the engine's messages for the user become dialogs") {
    Running run;
    run.frames();
    CHECK_FALSE(dialogs::active());
    std::thread([] { calibration_state::notify_user("status.no_camera"); }).join();
    run.frames(40);
    CHECK(dialogs::active());
    run.shot.keep("app-message");
}

TEST_CASE("the app shuts down once, quickly, with its settings saved") {
    Running run([](Config& c) { c.settings.gui_pyvrcft = true; });
    run.app->tracking().set_field(EyeId::Left, kNoCamera);
    run.show("settings");
    run.show("tracking");
    run.app->tracking().save_soon();
    fs::remove(run.config.file());
    const double begin = now_s();
    run.app->shutdown();
    CHECK(now_s() - begin < 5);
    CHECK(fs::exists(run.config.file()));
    run.app->shutdown();
    run.frames();  // what was posted before does nothing now
    CHECK_FALSE(run.app->tracking().any_started());
    calibration_state::notify_user("status.no_camera");
    run.frames(10);
    CHECK_FALSE(dialogs::active());
}
