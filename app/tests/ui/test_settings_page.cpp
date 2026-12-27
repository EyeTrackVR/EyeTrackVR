#include <atomic>

#include "doctest.h"
#include "osc/osc.hpp"
#include "ui/settings_page.hpp"
#include "ui/settings_advanced_page.hpp"
#include "ui/algo_page.hpp"
#include "ui/settings_outputs.hpp"
#include "ui/settings_screen.hpp"

using namespace etvr;
using dfr::State;
using test::SettingsScreen;
using Group = SettingsAdvancedPage::Group;

namespace {

// The page over engine objects that are not started
struct Fixture {
    SettingsScreen screen;
    OscQueue queue{kOscQueueSize};
    TrackingController tracking{screen.config, queue};
    OverlayRuns runs{screen.config};
    OscManager osc{screen.config, queue};
    DfrDeps dfr_deps = quiet();
    DfrController dfr{screen.config, dfr_deps};
    dfr::Status status{.state = State::Off, .game_key = "steam.app.546560", .game_name = "Half-Life: Alyx"};
    std::atomic<int> set_ups{0};
    std::function<paths::fs::path()> set_up = [] { return paths::fs::path(); };

    SettingsAdvancedPage advanced;
    SettingsPage page{screen.app, osc, advanced};

    explicit Fixture(const test::ShotOptions& options = {}, bool supported = true, TrackingDevicePickerDeps devices = {})
        : screen(options), advanced(screen.app, tracking, queue, dfr,
                                    {.restart = screen.restart, .steamvr = supported, .foveation = supported,
                                     .dfr = panel(), .device = std::move(devices)}) {}

    void open(Group group) {
        advanced.open(group);
        screen.show(advanced);
    }

    // Nothing of this PC: no processes, registry or companion
    static DfrDeps quiet() {
        DfrDeps deps;
        deps.registry = nullptr;
        deps.companion = [](dfr::Companion::OnMessage) {
            struct None final : dfr::Companion {
                void ensure(bool) override {}
                void stop() override {}
                uint64_t connection() const override { return 0; }
                bool send(const Json&) override { return false; }
            };
            return std::make_unique<None>();
        };
        const auto no = [] { return false; };
        deps.supported = [] { return true; };
        deps.steamvr_installed = deps.steamvr_running = deps.dfr_ui_running = deps.other_runtime = deps.driver_registered = no;
        deps.quad_views_installed = deps.gaze_ready = deps.xr_gaze_ready = no;
        deps.xr_apps = [] { return std::vector<xr_apps::XrApp>{}; };
        return deps;
    }
    DfrPanelDeps panel() {
        return {.windows = true, .linux_pc = false, .status = [this] { return status; },
                .set_up = [this](const paths::fs::path&, const std::function<void(dfr_setup::Step)>& progress) {
                    progress(dfr_setup::Step::Download);
                    set_ups++;
                    return set_up();
                }};
    }
    cui_id in_panel(const std::string& id) {
        const auto scope = ui::id_scope(screen.shot.ctx(), "dfr");
        return screen.button(id);
    }
    cui_id check_in_panel(const std::string& id) { return in_panel(id) ^ 0xC0EC0001u; }
    cui_id select_in_panel(const std::string& id) {
        const auto scope = ui::id_scope(screen.shot.ctx(), "dfr");
        return screen.control(id);
    }
};

}  // namespace

TEST_CASE("theme colors apply while they are picked, and are saved, reset and changed with the mode") {
    Fixture f;
    f.screen.show(f.page);
    const cui_id picker = f.screen.control("gui_color_accent");
    const auto hue = [&] {  // in the popover, whose id cui_color_picker makes from its own
        const auto scope = ui::id_scope(f.screen.shot.ctx(), static_cast<int>(picker ^ 0xC010Eu));
        return f.screen.control("#hue");
    };
    CHECK_FALSE(f.screen.shown(hue()));
    f.screen.click(picker);
    f.screen.frames(20);
    REQUIRE(f.screen.shown(hue()));
    f.screen.shot.keep("20-picker");
    f.screen.click(hue());  // its middle
    const std::string accent = f.screen.settings().gui_color_accent;
    CHECK(theme::parse_color(accent));
    f.screen.frames(20);
    f.screen.shot.key(CUI_KEY_ESCAPE, f.screen.build);
    f.screen.frames(20);

    f.screen.config.update({{"gui_color_background", "#ffffff"}, {"gui_color_text", "#000000"}});
    CHECK(theme::Style(f.screen.settings()).light);  // so the other colors suit it
    f.screen.choose("theme", -1);
    CHECK_FALSE(f.screen.settings().gui_light_mode);
    CHECK(f.screen.settings().gui_color_background.empty());
    CHECK(f.screen.settings().gui_color_text.empty());
    CHECK(f.screen.settings().gui_color_accent == accent);
    f.screen.choose("theme", 1);
    CHECK(f.screen.settings().gui_light_mode);
    f.page.on_hide();
    ConfigStore saved(f.screen.folder.path());
    saved.load();
    CHECK(saved.get()->settings.gui_color_accent == accent);
    CHECK(saved.get()->settings.gui_light_mode);

    f.screen.click(f.screen.button("reset colors"));
    CHECK(f.screen.settings().gui_color_accent.empty());
    CHECK(f.screen.settings().gui_light_mode);
    CHECK(f.screen.restarts.empty());
}

TEST_CASE("any choice of theme colors can be read") {
    CHECK_FALSE(theme::parse_color(""));
    CHECK_FALSE(theme::parse_color("#12345"));
    CHECK_FALSE(theme::parse_color("#12345g"));
    CHECK(theme::color_text(*theme::parse_color("#0A1b2C")) == "#0a1b2c");
    const std::vector<std::string> picks{"", "#000000", "#ffffff", "#808080", "#ff0000", "#00ff00", "#0000ff", "#ffff00", "#18171c"};
    for (const std::string& background : picks)
        for (const std::string& text : picks)
            for (const std::string& accent : picks) {
                CAPTURE(background);
                CAPTURE(text);
                CAPTURE(accent);
                Settings settings;
                settings.gui_color_background = background;
                settings.gui_color_text = text;
                settings.gui_color_accent = accent;
                const theme::Palette p = theme::palette(theme::Style(settings));
                CHECK(theme::contrast(p.fg, p.bg) >= 4.4);
                CHECK(theme::contrast(p.muted, p.bg) >= 2.9);
                CHECK(theme::contrast(p.accent, p.bg) >= 2.9);
                CHECK(theme::contrast(p.on_accent, p.accent) >= 4);
            }
}

TEST_CASE("the window's drawing on the GPU restarts too") {
    Fixture f;
    f.open(Group::App);
    const bool before = f.screen.settings().gui_gpu_drawing;
    f.screen.click(f.screen.checkbox("gui_gpu_drawing"));
    CHECK(f.screen.settings().gui_gpu_drawing == !before);
    f.screen.shot.key(CUI_KEY_ENTER, f.screen.build);
    f.screen.frames(30);
    CHECK(f.screen.restarts.size() == 1);
}

TEST_CASE("picking a language restarts too") {
    Fixture f;
    f.screen.show(f.page);
    f.screen.click(f.screen.control("language"));
    f.screen.frames(20);
    f.screen.shot.key(CUI_KEY_DOWN, f.screen.build);
    f.screen.shot.key(CUI_KEY_ENTER, f.screen.build);
    f.screen.frames(30);
    CHECK(f.screen.settings().gui_language != "en");
    CHECK_FALSE(f.screen.settings().gui_language.empty());
    f.screen.shot.key(CUI_KEY_ENTER, f.screen.build);
    f.screen.frames(30);
    CHECK(f.screen.restarts.size() == 1);
}

TEST_CASE("the smoothing slider sets the filter, unless its values are typed") {
    Fixture f;
    AlgoPage page(f.screen.app, f.tracking, f.runs, f.advanced);
    f.screen.show(page);
    const auto more = [&] {
        const auto scope = ui::id_scope(f.screen.shot.ctx(), "gui_smoothing_intensity");
        const auto button = ui::id_scope(f.screen.shot.ctx(), "more");
        return f.screen.control(CUI_ICON_PLUS);
    }();
    f.screen.click(more);
    page.on_hide();
    CHECK(f.screen.settings().gui_smoothing_intensity == 51);
    CHECK(f.screen.settings().gui_min_cutoff == "0.002858");
    CHECK(f.screen.settings().gui_speed_coefficient == "1.4955");

    f.screen.config.update({{"gui_one_euro_manual", true}, {"gui_min_cutoff", "0.5"}});
    f.screen.frames(3);
    REQUIRE(f.screen.shown(f.screen.button("manual")));
    f.screen.click(f.screen.button("manual"));
    CHECK(f.screen.pages.page == SettingsAdvancedPage::kId);
    page.on_hide();
    f.screen.show(f.advanced);
    CHECK(f.screen.shown(f.screen.control("gui_min_cutoff")));
    CHECK(f.screen.settings().gui_smoothing_intensity == 51);
    CHECK(f.screen.settings().gui_min_cutoff == "0.5");
}

TEST_CASE("typed filter values are saved as typed, and forgotten with the override") {
    Fixture f;
    f.screen.config.update({{"gui_one_euro_manual", true}});
    f.open(Group::Tracking);
    f.screen.type("gui_min_cutoff", "0.10");
    f.screen.type("gui_speed_coefficient", "-1");
    f.screen.click(f.screen.control("connection group"));
    f.screen.type("gui_osc_address", "bad host");
    f.screen.type("gui_osc_port", "9005");
    f.screen.shot.keep("settings-rejected");
    f.advanced.on_hide();
    CHECK(f.screen.settings().gui_min_cutoff == "0.10");
    CHECK(f.screen.settings().gui_speed_coefficient == "1.5250");
    CHECK(f.screen.settings().gui_osc_address == "127.0.0.1");
    CHECK(f.screen.settings().gui_osc_port == 9005);
    f.open(Group::Connection);
    f.screen.type("gui_osc_address", " auto ");
    f.screen.click(f.screen.control("tracking group"));
    f.screen.click(f.screen.checkbox("gui_one_euro_manual"));
    f.advanced.on_hide();
    CHECK(f.screen.settings().gui_osc_address == "auto");
    CHECK(f.screen.settings().gui_min_cutoff == "0.003162");
}

TEST_CASE("Babble needs the pyVRCFT output") {
    Fixture f;
    f.screen.show(f.page);
    f.screen.click(f.screen.checkbox("gui_babble"));
    f.page.on_hide();
    CHECK(f.screen.settings().gui_babble);
    Fixture native;
    settings::set_output_mode(native.screen.config, settings::OutputMode::Native);
    native.screen.config.update({{"gui_babble", true}});
    native.screen.show(native.page);
    CHECK_FALSE(native.screen.shown(native.screen.checkbox("gui_babble")));
    CHECK(native.screen.settings().gui_babble);
    CHECK(native.page.style().refresh_hz == 0);
    native.open(Group::Connection);
    CHECK_FALSE(native.screen.shown(native.screen.control("gui_babble_port")));
    f.open(Group::Connection);
    CHECK(f.screen.shown(f.screen.control("gui_babble_port")));
}

TEST_CASE("game settings follow support and the sharing switch") {
    Fixture without({}, false);
    without.screen.show(without.page);
    CHECK_FALSE(without.screen.shown(without.screen.checkbox("gui_foveation_gaze")));
    CHECK_FALSE(without.screen.shown(without.screen.checkbox("gui_openvr_autostart")));
    without.open(Group::App);
    CHECK_FALSE(without.screen.shown(without.screen.control("foveation group")));
    CHECK_FALSE(without.screen.shown(without.screen.checkbox("gui_vr_dashboard")));

    Fixture f;
    f.screen.config.update({{"gui_foveation_gaze", false}});
    f.open(Group::None);
    CHECK_FALSE(f.screen.shown(f.screen.control("foveation group")));
    f.screen.show(f.page);
    f.screen.click(f.screen.checkbox("gui_foveation_gaze"));
    f.page.on_hide();
    CHECK_FALSE(f.screen.shown(f.check_in_panel("auto")));
    f.open(Group::Foveation);
    CHECK(f.screen.shown(f.check_in_panel("auto")));
}

TEST_CASE("the foveated rendering panel shows what applies to the game") {
    for (int i = 0; i < dfr::kStateCount; i++) {
        // A new one each: CUI remembers where a control was after it is gone
        Fixture f({.width = 900, .height = 1000});
        const State state = f.status.state = static_cast<State>(i);
        const std::string name = dfr::state_key(state);
        CAPTURE(name);
        f.open(Group::Foveation);
        const bool setup = dfr::is_setup_state(state), usable = !setup && !dfr::has_no_switch(state);
        CHECK(f.screen.shown(f.check_in_panel("auto")) == !setup);
        CHECK(f.screen.shown(f.check_in_panel("enable")) == usable);
        CHECK(f.screen.shown(f.select_in_panel("quality")) == usable);
        CHECK(f.screen.shown(f.select_in_panel("method")) == (!setup && state != State::Blocked));
        CHECK(f.screen.shown(f.in_panel("set up")) == dfr::can_set_up(state));
        CHECK(f.screen.shown(f.in_panel("retry")) == (state == State::AttachFailed));
    }
    Fixture f;
    f.status = {.state = State::NoGame, .quad_views = false, .injection = false};  // no SteamVR
    f.open(Group::Foveation);
    CHECK_FALSE(f.screen.shown(f.check_in_panel("auto")));
    CHECK(f.screen.shown(f.in_panel("set up")));  // Quad-Views-Foveated is still worth adding
}

TEST_CASE("a game's switch turns the gaze on and is saved for that game") {
    Fixture f({.width = 900, .height = 1000});
    f.open(Group::Foveation);
    f.screen.click(f.check_in_panel("enable"));
    REQUIRE(f.screen.wait([&] { return f.dfr.game_settings(f.status.game_key).enabled; }));
    CHECK(f.dfr.game_settings(f.status.game_key).mode == "balanced");
    f.screen.click(f.check_in_panel("invert"));
    CHECK(f.screen.wait([&] { return f.dfr.game_settings(f.status.game_key).invert_y; }));
    CHECK(f.dfr.game_settings(f.status.game_key).enabled);
    f.screen.click(f.check_in_panel("auto"));
    CHECK(f.screen.wait([&] { return f.screen.settings().gui_dfr_auto_enable; }));
}

TEST_CASE("setting up runs once at a time and says why it failed") {
    Fixture f({.width = 900, .height = 1000});
    f.status = {.state = State::ToolMissing, .quad_views = false};
    std::atomic<bool> go{false};
    f.set_up = [&]() -> paths::fs::path {
        while (!go) sleep_s(0.002);
        throw dfr_setup::SetupError(dfr_setup::Failure::SteamVrRunning);
    };
    f.open(Group::Foveation);
    f.screen.click(f.in_panel("set up"));
    REQUIRE(f.screen.wait([&] { return f.set_ups == 1; }));
    f.screen.click(f.in_panel("set up"));
    CHECK(f.set_ups == 1);
    CHECK_FALSE(dialogs::active());
    f.screen.frames(5);
    f.screen.shot.keep("settings-setting-up");
    go = true;
    CHECK(f.screen.wait([] { return dialogs::active(); }));
}

TEST_CASE("OpenVINO is downloaded before it is chosen, and a failed download changes nothing") {
    std::atomic<bool> fails = true;
    Event finish;  // the download ends only when the question is gone
    TrackingDevicePickerDeps deps;
    deps.devices = {TrackingDevice::Automatic, TrackingDevice::OpenVino};
    deps.installed = [] { return false; };
    deps.install = [&](const Event&, const pinned::Progress& progress) {
        progress(1, 2);
        finish.wait_for(10);
        if (fails) throw std::runtime_error("no network");
    };
    Fixture f({}, true, deps);
    f.screen.config.update({{"gui_use_gpu", true}});
    f.open(Group::Tracking);
    f.screen.shot.keep("settings-advanced-device");
    const auto choose = [&] {
        f.screen.click(f.screen.control("tracking device"));
        f.screen.frames(20);
        f.screen.shot.key(CUI_KEY_DOWN, f.screen.build);  // CPU
        f.screen.shot.key(CUI_KEY_DOWN, f.screen.build);
        f.screen.shot.key(CUI_KEY_ENTER, f.screen.build);
        f.screen.frames(30);
        REQUIRE(dialogs::active());
        f.screen.shot.key(CUI_KEY_ENTER, f.screen.build);  // Yes
        REQUIRE(f.screen.wait([] { return !dialogs::active(); }));
        finish.set();
        REQUIRE(f.screen.wait([] { return dialogs::active(); }));  // that it failed, or the note about the restart
        finish.clear();
        f.screen.frames(30);
    };
    choose();
    CHECK(f.screen.settings().gui_tracking_device == "auto");
    f.screen.shot.key(CUI_KEY_ENTER, f.screen.build);
    f.screen.frames(30);
    CHECK(f.screen.restarts.empty());
    fails = false;
    choose();
    CHECK(f.screen.settings().gui_tracking_device == "openvino");
    f.screen.shot.key(CUI_KEY_ENTER, f.screen.build);
    f.screen.frames(30);
    CHECK(f.screen.restarts.size() == 1);
}

TEST_CASE("CPU stays available alone and preserves the stored acceleration provider") {
    Fixture f({}, true, {.devices = {TrackingDevice::Automatic}});
    f.screen.config.update({{"gui_use_gpu", false}, {"gui_tracking_device", "gpu"}});
    f.open(Group::Tracking);
    REQUIRE(f.screen.shown(f.screen.control("tracking device")));
    CHECK_FALSE(f.screen.shown(f.screen.checkbox("gui_use_gpu")));
    CHECK_FALSE(f.screen.settings().gui_use_gpu);
    CHECK(f.screen.settings().gui_tracking_device == "gpu");
    f.screen.choose("tracking device", -1);
    CHECK(f.screen.settings().gui_use_gpu);
    CHECK(f.screen.settings().gui_tracking_device == "auto");
    CHECK_FALSE(dialogs::active());
    f.screen.choose("tracking device", 1);
    CHECK_FALSE(f.screen.settings().gui_use_gpu);
    CHECK(f.screen.settings().gui_tracking_device == "auto");
    CHECK_FALSE(dialogs::active());
    CHECK(f.screen.restarts.empty());
}

TEST_CASE("CPU works immediately even when a different provider was saved") {
    Fixture f({}, true, {.devices = {TrackingDevice::Automatic, TrackingDevice::Gpu}});
    f.screen.config.update({{"gui_use_gpu", true}, {"gui_tracking_device", "gpu"}});
    f.open(Group::Tracking);
    f.screen.choose("tracking device", -1);
    CHECK_FALSE(f.screen.settings().gui_use_gpu);
    CHECK(f.screen.settings().gui_tracking_device == "gpu");
    CHECK_FALSE(dialogs::active());
    f.screen.choose("tracking device", 1);
    CHECK(f.screen.settings().gui_use_gpu);
    CHECK(f.screen.settings().gui_tracking_device == "gpu");
    REQUIRE(dialogs::active());
    f.screen.shot.key(CUI_KEY_ENTER, f.screen.build);
    f.screen.frames(30);
    CHECK(f.screen.restarts.size() == 1);
}

TEST_CASE("the output select preserves saved V1 and silent configurations until an explicit choice") {
    for (const bool v1 : {false, true}) {
        Fixture f;
        f.screen.config.update({{"gui_pyvrcft", false}, {"gui_osc_vrcft_v1", v1}, {"gui_use_module", false}});
        std::vector<Json> changes;
        f.screen.config.add_listener([&](const Json& fields) { changes.push_back(fields); });
        f.screen.show(f.page);
        f.page.on_hide();
        CHECK(f.screen.settings().gui_osc_vrcft_v1 == v1);
        CHECK_FALSE(f.screen.settings().gui_use_module);
        CHECK_FALSE(f.screen.settings().gui_pyvrcft);
        CHECK(changes.empty());
        f.screen.choose("output", 1);  // Down selects the first item from the placeholder
        REQUIRE(changes.size() == 1);
        CHECK(changes.front().size() == 5);
        CHECK(f.screen.settings().gui_pyvrcft);
        CHECK_FALSE(f.screen.settings().gui_osc_vrcft_v1);
        f.screen.choose("output", 1);
        CHECK(f.screen.settings().gui_use_module);
        CHECK(f.screen.settings().gui_osc_vrcft_v2);
        CHECK_FALSE(f.screen.settings().gui_pyvrcft);
        CHECK(f.screen.shown(f.screen.button("module")));
        f.screen.choose("output", 1);
        CHECK(f.screen.settings().gui_vrc_native);
        CHECK_FALSE(f.screen.settings().gui_osc_vrcft_v2);
        CHECK_FALSE(f.screen.settings().gui_use_module);
        CHECK(changes.size() == 3);
    }
}

TEST_CASE("one advanced group opens at a time and leaving a group saves edits") {
    Fixture f;
    f.open(Group::None);
    const auto group = [&](const char* name) { return f.screen.control(std::string(name) + " group"); };
    CHECK(f.advanced.style().refresh_hz == 0);
    const float closed = cui_get_rect(f.screen.shot.ctx(), group("app")).y;
    CHECK_FALSE(f.screen.shown(f.screen.control("gui_osc_address")));
    CHECK_FALSE(f.screen.shown(f.screen.control("tracker")));
    f.screen.click(group("connection"));
    REQUIRE(f.screen.shown(f.screen.control("gui_osc_address")));
    f.screen.type("gui_osc_address", "auto");
    f.screen.click(group("foveation"));
    CHECK(f.screen.settings().gui_osc_address == "auto");
    CHECK(f.advanced.style().refresh_hz > 0);
    f.screen.click(group("tracking"));
    CHECK(f.advanced.style().refresh_hz == 0);
    REQUIRE(f.screen.shown(f.screen.control("tracker")));
    f.screen.click(group("tracking"));
    CHECK(cui_get_rect(f.screen.shot.ctx(), group("app")).y == closed);
    f.screen.shot.key(CUI_KEY_ENTER, f.screen.build);
    f.screen.frames(3);
    CHECK(cui_get_rect(f.screen.shot.ctx(), group("app")).y != closed);
}

TEST_CASE("Quest tracking hides local camera and hardware controls until a local source is added") {
    Fixture f;
    f.screen.config.edit([](Config& c) { c.left_eye.capture_source = "hmd://left"; });
    f.open(Group::Tracking);
    CHECK_FALSE(f.screen.shown(f.screen.control("camera group")));
    CHECK_FALSE(f.screen.shown(f.screen.control("tracker")));
    CHECK_FALSE(f.screen.shown(f.screen.control("tracking device")));
    CHECK(f.screen.shown(f.screen.checkbox("gui_one_euro_manual")));
    f.screen.config.edit([](Config& c) { c.right_eye.capture_source = "right.mp4"; });
    f.screen.frames(3);
    CHECK(f.screen.shown(f.screen.control("camera group")));
    CHECK(f.screen.shown(f.screen.control("tracker")));
    CHECK(f.screen.shown(f.screen.control("tracking device")));
}

TEST_CASE("module output needs an OSC address only while receiving") {
    Fixture f;
    settings::set_output_mode(f.screen.config, settings::OutputMode::VrcftV2);
    f.screen.config.update({{"gui_ROSC", false}});
    f.open(Group::Connection);
    CHECK_FALSE(f.screen.shown(f.screen.control("gui_osc_address")));
    CHECK_FALSE(f.screen.shown(f.screen.control("gui_osc_receiver_port")));
    CHECK_FALSE(f.screen.shown(f.screen.checkbox("gui_osc_oscquery")));
    CHECK(f.screen.shown(f.screen.control("gui_VRCFTModuleIPAddress")));
    f.screen.click(f.screen.checkbox("gui_ROSC"));
    CHECK(f.screen.shown(f.screen.control("gui_osc_address")));
    CHECK(f.screen.shown(f.screen.control("gui_osc_receiver_port")));
    CHECK(f.screen.shown(f.screen.checkbox("gui_osc_oscquery")));
    f.screen.click(f.screen.checkbox("gui_ROSC"));
    f.advanced.on_hide();
    CHECK_FALSE(f.screen.settings().gui_ROSC);
}
