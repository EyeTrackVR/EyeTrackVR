#include <fstream>
#include <stdexcept>

#include "doctest.h"
#include "platform/relaunch.hpp"
#include "ui/settings_common.hpp"
#include "ui/settings_outputs.hpp"
#include "ui/settings_screen.hpp"

using namespace etvr;
using settings::SettingsForm;
using test::SettingsScreen;

namespace {

constexpr double kDelay = 0.03;

struct PlainPage final : settings::AdvancedPage {
    using AdvancedPage::AdvancedPage;
    int drawn = 0;
    void content(cui_ctx*) override { drawn++; }
};

}  // namespace

TEST_CASE("edits are saved together, once, when nothing changed for a moment") {
    SettingsScreen screen;
    std::vector<Json> heard, reported;
    screen.config.add_listener([&](const Json& changes) { heard.push_back(changes); });
    SettingsForm form(screen.config, [&](const Json& changes) { reported.push_back(changes); }, kDelay);
    screen.build = [](cui_ctx*) {};
    form.set("gui_babble_port", 1234);
    form.set("gui_babble", true);
    form.set("gui_babble_port", 1235);
    CHECK(form.get<int>("gui_babble_port") == 1235);
    CHECK(screen.settings().gui_babble_port == 8888);
    REQUIRE(screen.wait([&] { return !heard.empty(); }));
    sleep_s(2 * kDelay);
    screen.frames();
    const std::vector<Json> once{{{"gui_babble", true}, {"gui_babble_port", 1235}}};
    CHECK(heard == once);
    CHECK(reported == once);
    ConfigStore other(screen.folder.path());
    other.load();
    CHECK(other.get()->settings.gui_babble_port == 1235);
}

TEST_CASE("an edit taken back saves nothing, and leaving the page saves at once") {
    SettingsScreen screen;
    int saves = 0;
    {
        SettingsForm form(screen.config, [&](const Json&) { saves++; });
        form.set("gui_ROSC", false);
        form.set("gui_ROSC", true);
        form.flush();
        CHECK(saves == 0);
        form.set("gui_ROSC", false);
    }
    CHECK(saves == 1);
    CHECK_FALSE(screen.settings().gui_ROSC);
}

TEST_CASE("a setting changed elsewhere wins over an edit that waits") {
    SettingsScreen screen;
    SettingsForm form(screen.config);
    form.set("gui_osc_port", 9010);
    form.set("gui_babble", true);
    screen.config.update({{"gui_osc_port", 9100}});  // an OSC command, or another panel
    CHECK(form.get<int>("gui_osc_port") == 9100);
    form.flush();
    CHECK(screen.settings().gui_osc_port == 9100);
    CHECK(screen.settings().gui_babble);
}

TEST_CASE("a live edit acts at once and is still saved") {
    SettingsScreen screen;
    std::vector<Json> saved;
    SettingsForm form(screen.config, [&](const Json& changes) { saved.push_back(changes); });
    form.set_live("leap_lid_close_threshold_left", 0.4, [](Settings& s) { s.leap_lid_close_threshold_left = 0.4; });
    CHECK(screen.settings().leap_lid_close_threshold_left == 0.4);
    form.flush();
    form.flush();
    CHECK(saved == std::vector<Json>{{{"leap_lid_close_threshold_left", 0.4}}});
}

TEST_CASE("text that is no value stays in its field and holds nothing back") {
    SettingsScreen screen;
    SettingsForm form(screen.config, {}, kDelay);
    screen.build = [&](cui_ctx* ctx) {
        const auto column = ui::column(ctx, {.pad = 20, .gap = 10});
        form.entry(ctx, "gui_osc_port", settings::parse_port);
        form.entry(ctx, "gui_babble_port", settings::parse_port);
    };
    screen.frames(2);
    screen.type("gui_osc_port", "70000");
    screen.type("gui_babble_port", "8890");
    REQUIRE(screen.wait([&] { return screen.settings().gui_babble_port == 8890; }));
    CHECK(screen.settings().gui_osc_port == 9000);
    CHECK(form.get<int>("gui_osc_port") == 9000);
    // Corrected where it stands: the last digit goes
    screen.click(screen.control("gui_osc_port"));
    cui_input_key(screen.shot.ctx(), CUI_KEY_END, true, 0);
    screen.frames();
    cui_input_key(screen.shot.ctx(), CUI_KEY_BACKSPACE, true, 0);
    CHECK(screen.wait([&] { return screen.settings().gui_osc_port == 7000; }));
}

TEST_CASE("what fields accept") {
    const auto bad = [](const settings::Parse& parse, const char* typed) {
        try {
            parse(typed);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    CHECK(settings::parse_port("1") == 1);
    CHECK(settings::parse_port(" 65535 ") == 65535);
    for (const char* typed : {"0", "-1", "65536", "", "abc", "9000x", "99999999999"}) CHECK_MESSAGE(bad(settings::parse_port, typed), typed);
    CHECK(settings::parse_float(" 0.25 ") == 0.25);
    CHECK(settings::parse_float("-1e-3") == -0.001);
    CHECK(settings::parse_float(".5") == 0.5);
    CHECK(settings::parse_float("5.") == 5.0);
    for (const char* typed : {"nan", "inf", "-Infinity", "", " ", "abc", "1,5", "0x10", "1e999"})
        CHECK_MESSAGE(bad(settings::parse_float, typed), typed);
    CHECK(bad(settings::parse_float, (std::string(1023, '1') + "x").c_str()));
    CHECK(settings::parse_ipv4("192.168.0.255") == "192.168.0.255");
    for (const char* typed : {"", "1.2.3", "1.2.3.4.5", "1.2.3.256", "1.2.3.04", "1.2.3.4 ", "1.2.3.", "localhost"})
        CHECK_MESSAGE(bad(settings::parse_ipv4, typed), typed);
}

TEST_CASE("the smoothing slider's filter values are the ones older releases store") {
    using Pair = std::pair<std::string, std::string>;
    CHECK(settings::one_euro_params(0) == Pair{"0.500000", "3.0000"});
    CHECK(settings::one_euro_params(33) == Pair{"0.017687", "2.0265"});
    CHECK(settings::one_euro_params(50) == Pair{"0.003162", "1.5250"});
    CHECK(settings::one_euro_params(99) == Pair{"0.000022", "0.0795"});
    CHECK(settings::one_euro_params(100) == Pair{"0.000020", "0.0500"});
    const Settings defaults;
    CHECK(settings::one_euro_params(defaults.gui_smoothing_intensity) == Pair{defaults.gui_min_cutoff, defaults.gui_speed_coefficient});
}

TEST_CASE("one output at a time") {
    using settings::OutputMode;
    SettingsScreen screen;
    SettingsForm form(screen.config);
    CHECK(settings::output_mode(form) == OutputMode::PyVrcft);
    for (const OutputMode mode : {OutputMode::VrcftV2, OutputMode::Native, OutputMode::VrcftV1, OutputMode::PyVrcft}) {
        settings::set_output_mode(form, mode);
        form.flush();
        const Settings& s = screen.settings();
        CHECK(settings::output_mode(form) == mode);
        CHECK(s.gui_pyvrcft + s.gui_vrc_native + s.gui_osc_vrcft_v1 + s.gui_osc_vrcft_v2 == 1);
        CHECK(s.gui_use_module == (mode == OutputMode::VrcftV1 || mode == OutputMode::VrcftV2));
    }
}

TEST_CASE("the advanced notice is asked once, for every advanced page") {
    SettingsScreen screen;
    PlainPage first(screen.app, "settings", "First", screen.restart), second(screen.app, "algo", "Second", screen.restart);
    screen.show(first);
    CHECK(first.drawn == 0);
    screen.click(screen.button("back"));
    CHECK(screen.pages.page == "settings");
    screen.click(screen.button("accept"));
    CHECK(screen.settings().gui_advanced_acknowledged);
    CHECK(first.drawn > 0);
    screen.show(second);
    CHECK(second.drawn > 0);
    screen.click(screen.button("back"));
    CHECK(screen.pages.page == "algo");
}

TEST_CASE("clearing the settings asks, deletes them for good and restarts") {
    SettingsScreen screen;
    screen.config.update({{"gui_advanced_acknowledged", true}, {"gui_osc_port", 9100}}, true);
    screen.config.update({{"gui_osc_port", 9200}}, true);
    REQUIRE(paths::fs::exists(screen.config.backup_file()));
    std::vector<std::vector<std::string>> restarts;
    PlainPage page(screen.app, "settings", "Advanced", [&](const std::vector<std::string>& args) {
        restarts.push_back(args);
        screen.config.update({{"gui_osc_port", 9300}}, true);  // shutting down saves once more
    });
    screen.show(page);
    screen.click(screen.button("clear"));
    screen.frames(30);
    screen.shot.key(CUI_KEY_ENTER, screen.build);  // Return is No
    screen.frames(40);
    CHECK(restarts.empty());
    CHECK(paths::fs::exists(screen.config.file()));

    screen.click(screen.button("clear"));
    screen.frames(30);
    screen.click(screen.dialog_button("yes"));
    screen.frames(40);
    CHECK(restarts == std::vector<std::vector<std::string>>{{relaunch::kClearedArg}});
    CHECK_FALSE(paths::fs::exists(screen.config.file()));
    CHECK_FALSE(paths::fs::exists(screen.config.backup_file()));
}
