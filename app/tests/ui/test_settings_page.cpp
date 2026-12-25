#include <atomic>

#include "doctest.h"
#include "osc/osc.hpp"
#include "ui/settings_page.hpp"
#include "ui/settings_screen.hpp"

using namespace etvr;
using dfr::State;
using test::SettingsScreen;

namespace {

// The page over engine objects that are not started
struct Fixture {
    SettingsScreen screen;
    OscQueue queue{4};
    OscManager osc{screen.config, queue};
    DfrDeps dfr_deps = quiet();
    DfrController dfr{screen.config, dfr_deps};
    dfr::Status status{.state = State::Off, .game_key = "steam.app.546560", .game_name = "Half-Life: Alyx"};
    std::atomic<int> set_ups{0};
    std::function<paths::fs::path()> set_up = [] { return paths::fs::path(); };

    explicit Fixture(const test::ShotOptions& options = {}) : screen(options) {}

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
    SettingsPage page(bool foveation = true, bool windows = true) {
        return SettingsPage(screen.app, osc, dfr,
                            {.restart = screen.restart,
                             .foveation = foveation,
                             .dfr = {.windows = windows, .linux_pc = !windows, .status = [this] { return status; },
                                     .set_up = [this](const paths::fs::path&, const std::function<void(dfr_setup::Step)>& progress) {
                                         progress(dfr_setup::Step::Download);
                                         set_ups++;
                                         return set_up();
                                     }}});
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

TEST_CASE("the theme is saved at once, and the app restarts once the note is closed") {
    Fixture f;
    SettingsPage page = f.page();
    f.screen.show(page);
    f.screen.click(f.screen.checkbox("gui_light_mode"));
    CHECK(f.screen.settings().gui_light_mode);
    f.screen.frames(30);
    CHECK(f.screen.restarts.empty());
    f.screen.shot.key(CUI_KEY_ENTER, f.screen.build);
    f.screen.frames(30);
    CHECK(f.screen.restarts == std::vector<std::vector<std::string>>{{}});
}

TEST_CASE("the window's drawing on the GPU restarts too") {
    Fixture f;
    f.screen.config.update({{"gui_advanced_acknowledged", true}});
    SettingsAdvancedPage page(f.screen.app, f.screen.restart);
    f.screen.show(page);
    const bool before = f.screen.settings().gui_gpu_drawing;
    f.screen.click(f.screen.checkbox("gui_gpu_drawing"));
    CHECK(f.screen.settings().gui_gpu_drawing == !before);
    f.screen.shot.key(CUI_KEY_ENTER, f.screen.build);
    f.screen.frames(30);
    CHECK(f.screen.restarts.size() == 1);
}

TEST_CASE("picking a language restarts too") {
    Fixture f;
    SettingsPage page = f.page();
    f.screen.show(page);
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
    SettingsPage page = f.page();
    f.screen.show(page);
    const auto more = [&] {
        const auto scope = ui::id_scope(f.screen.shot.ctx(), "intensity");
        const auto button = ui::id_scope(f.screen.shot.ctx(), "more");
        return f.screen.control(CUI_ICON_PLUS);
    }();
    f.screen.click(more);
    page.on_hide();
    CHECK(f.screen.settings().gui_smoothing_intensity == 51);
    CHECK(f.screen.settings().gui_min_cutoff == "0.002858");
    CHECK(f.screen.settings().gui_speed_coefficient == "1.4955");

    f.screen.config.update({{"gui_one_euro_manual", true}, {"gui_min_cutoff", "0.5"}});
    f.screen.click(more);
    page.on_hide();
    CHECK(f.screen.settings().gui_smoothing_intensity == 52);
    CHECK(f.screen.settings().gui_min_cutoff == "0.5");
}

TEST_CASE("typed filter values are saved as typed, and forgotten with the override") {
    Fixture f;
    f.screen.config.update({{"gui_advanced_acknowledged", true}, {"gui_one_euro_manual", true}});
    SettingsAdvancedPage page(f.screen.app, f.screen.restart);
    f.screen.show(page);
    f.screen.type("gui_min_cutoff", "0.10");
    f.screen.type("gui_speed_coefficient", "-1");
    f.screen.type("gui_osc_address", "bad host");
    f.screen.type("gui_osc_port", "9005");
    f.screen.shot.keep("settings-rejected");
    page.on_hide();
    CHECK(f.screen.settings().gui_min_cutoff == "0.10");
    CHECK(f.screen.settings().gui_speed_coefficient == "1.5250");
    CHECK(f.screen.settings().gui_osc_address == "127.0.0.1");
    CHECK(f.screen.settings().gui_osc_port == 9005);
    f.screen.type("gui_osc_address", " auto ");
    f.screen.click(f.screen.checkbox("gui_one_euro_manual"));
    page.on_hide();
    CHECK(f.screen.settings().gui_osc_address == "auto");
    CHECK(f.screen.settings().gui_min_cutoff == "0.003162");
}

TEST_CASE("Babble needs the pyVRCFT output") {
    Fixture f;
    SettingsPage page = f.page();
    f.screen.show(page);
    f.screen.click(f.screen.checkbox("gui_babble"));
    page.on_hide();
    CHECK(f.screen.settings().gui_babble);
    f.screen.config.update({{"gui_pyvrcft", false}, {"gui_vrc_native", true}});
    f.screen.frames(2);
    f.screen.click(f.screen.checkbox("gui_babble"));
    page.on_hide();
    CHECK(f.screen.settings().gui_babble);
}

TEST_CASE("the foveated rendering section is only there where it works, and its panel while it is on") {
    Fixture f({.width = 900, .height = 1000});
    f.screen.config.update({{"gui_foveation_gaze", false}});
    {
        SettingsPage without = f.page(false);
        f.screen.show(without);
        CHECK_FALSE(f.screen.shown(f.screen.checkbox("gui_foveation_gaze")));
    }
    SettingsPage page = f.page();
    f.screen.show(page);
    CHECK_FALSE(f.screen.shown(f.check_in_panel("auto")));
    f.screen.click(f.screen.checkbox("gui_foveation_gaze"));
    CHECK(f.screen.shown(f.check_in_panel("auto")));
}

TEST_CASE("the foveated rendering panel shows what applies to the game") {
    for (int i = 0; i < dfr::kStateCount; i++) {
        // A new one each: CUI remembers where a control was after it is gone
        Fixture f({.width = 900, .height = 1000});
        const State state = f.status.state = static_cast<State>(i);
        const std::string name = dfr::state_key(state);
        CAPTURE(name);
        SettingsPage page = f.page();
        f.screen.show(page);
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
    SettingsPage page = f.page();
    f.screen.show(page);
    CHECK_FALSE(f.screen.shown(f.check_in_panel("auto")));
    CHECK(f.screen.shown(f.in_panel("set up")));  // Quad-Views-Foveated is still worth adding
}

TEST_CASE("a game's switch turns the gaze on and is saved for that game") {
    Fixture f({.width = 900, .height = 1000});
    SettingsPage page = f.page();
    f.screen.show(page);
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
    SettingsPage page = f.page();
    f.screen.show(page);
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

TEST_CASE("settings pictures") {
    struct Look {
        const char* name;
        test::ShotOptions options;
    };
    for (const auto& [name, options] : {Look{"en-dark", {.width = 900, .height = 760}},
                                        Look{"de-dark", {.width = 720, .height = 540, .language = "de"}},
                                        Look{"ru-light", {.width = 900, .height = 760, .light = true, .language = "ru"}},
                                        Look{"ja-light", {.width = 1400, .height = 900, .light = true, .language = "ja"}}}) {
        Fixture f(options);
        f.screen.config.update({{"gui_language", options.language}, {"gui_light_mode", options.light}});
        f.status.enabled = true;
        f.status.state = State::AttachFailed;
        SettingsPage page = f.page();
        SettingsAdvancedPage advanced(f.screen.app, f.screen.restart);
        f.screen.show(page);
        f.screen.frames(30);
        f.screen.shot.keep(std::string("settings-") + name);
        f.screen.show(advanced);
        f.screen.shot.keep(std::string("settings-notice-") + name);
        f.screen.config.update({{"gui_advanced_acknowledged", true}});
        f.screen.frames(30);
        f.screen.shot.keep(std::string("settings-advanced-") + name);
        CHECK(f.screen.shown(f.screen.checkbox("gui_background_mode")));
    }
}
