// The production pages with camera frames from the fixture and a simulated PC and game.
#include <array>
#include <memory>
#include <opencv2/imgcodecs.hpp>

#include "doctest.h"
#include "pipeline/fake_tracking.hpp"
#include "ui/algo_page.hpp"
#include "ui/page_test.hpp"
#include "ui/settings_advanced_page.hpp"
#include "ui/settings_outputs.hpp"
#include "ui/settings_page.hpp"
#include "ui/shell.hpp"
#include "ui/shot.hpp"
#include "ui/tracking_page.hpp"

using namespace etvr;
namespace {

using Group = SettingsAdvancedPage::Group;

void render(const std::string& prefix, const test::ShotOptions& options) {
    test::Shot shot(options);
    test::TempConfig temp;
    auto& config = temp.config;
    config.update({{"gui_language", options.language}, {"gui_light_mode", options.light}});
    pipeline_test::FakeCameras cameras;
    cameras.picture = cv::imread(ETVR_FIXTURES "/trackers/eye_open.png");
    REQUIRE_FALSE(cameras.picture.empty());
    OscQueue queue{kOscQueueSize};
    OscManager osc(config, queue);
    TrackingController tracking(config, queue, pipeline_test::simulated_tracking(cameras));
    OverlayRuns runs(config);
    CalibrationActions actions(config, tracking, runs);
    DfrController dfr(config);
    Shell shell(config);
    const auto app = shell.context();
    SettingsPageDeps deps{.steamvr = true, .foveation = true,
                          .dfr = {.windows = true, .linux_pc = false, .status = [] {
                                      return dfr::Status{.state = dfr::State::Attached, .game_key = "steam.app.546560",
                                                         .game_name = "Half-Life: Alyx", .enabled = true, .steamvr = true};
                                  }}};
    auto page = std::make_unique<SettingsAdvancedPage>(app, tracking, queue, dfr, std::move(deps));
    auto& advanced = *page;
    shell.add_page("tracking", std::make_unique<TrackingPage>(app, tracking, actions, advanced));
    shell.add_page("settings", std::make_unique<SettingsPage>(app, osc, advanced));
    shell.add_page("algo", std::make_unique<AlgoPage>(app, tracking, runs, advanced));
    shell.add_page(SettingsAdvancedPage::kId, std::move(page));
    shell.set_help_buttons([](cui_ctx* ctx) {
        ui::button(ctx, tr("tracking.contribute_data_btn"), {.small = ui::small_footer(ctx), .id = "contribute"});
        ui::button(ctx, tr("tracking.bug_report_btn"), {.small = ui::small_footer(ctx), .id = "report"});
    });
    const auto frame = [&](cui_ctx* ctx) { shell.frame(ctx); };
    const auto rect = [&](const char* id) { return test::widget_rect(shot.ctx(), {shell.current().c_str()}, id); };
    const auto save = [&](const char* name, const char* control) {
        CAPTURE(prefix);
        CAPTURE(std::string(name));
        shot.raw_frames(frame, std::getenv("ETVR_SHOTS") ? 24 : 4);
        const cui_rect area = rect(control);
        CHECK(area.w > 0);
        CHECK(area.x >= 0);
        CHECK(area.x + area.w <= options.width);
        const bool groups = shell.current() == SettingsAdvancedPage::kId;
        const auto footer = test::widget_rect(shot.ctx(), {}, groups ? "###logs" : "###report");
        CHECK(footer.h > 0);
        CHECK(footer.y + footer.h <= options.height);
        CHECK(area.y + area.h <= footer.y);
        shot.keep(prefix + name);
    };
    constexpr std::array kHeaders{"tracking group", "camera group", "eyelids group", "connection group", "foveation group", "app group"};
    std::array<cui_rect, kHeaders.size()> closed{};
    const auto group = [&](Group which, const char* file) {
        advanced.open(which);
        save(file, which == Group::None ? "app group" : "expanded");
        // Opening a group moves only what is below it
        for (size_t i = 0; i < kHeaders.size(); i++) {
            CAPTURE(kHeaders[i]);
            const cui_rect now = rect(kHeaders[i]);
            if (which == Group::None) closed[i] = now;
            else if (i < static_cast<size_t>(which)) CHECK(now.y == closed[i].y);
            CHECK(now.h == closed[i].h);
        }
    };

    tracking.set_sources("left.mp4", "right.mp4");
    tracking.set_field(EyeId::Left, "USB camera 1");
    tracking.set_field(EyeId::Right, "USB camera 2");
    // Consume the initial preview while the two runners warm up.
    const auto wait_for = [&](const auto& ready) {
        const double end = now_s() + 10;
        while (!ready()) {
            if (now_s() >= end) FAIL("Simulated camera did not become ready");
            shot.raw_frames(frame);
            sleep_s(0.005);
        }
    };
    std::array<int, 2> seen{};
    wait_for([&] {
        while (auto message = queue.try_pop())
            if (auto* result = std::get_if<EyeInfoMessage>(&*message); result && result->info.info_type == EyeInfoOrigin::Next)
                ++seen[static_cast<size_t>(result->eye)];
        return seen[0] >= 5 && seen[1] >= 5;
    });
    save("1-tracking", "###refine");
    shell.show("settings");
    save("2-settings", "###check now");
    const auto colors = [&](const char* background, const char* text, const char* accent) {
        config.update({{"gui_color_background", background}, {"gui_color_text", text}, {"gui_color_accent", accent}});
    };
    colors("#10243a", "#e8f1ff", "#ffb454");
    save("17-colors", "###reset colors");
    shell.show("tracking");
    save("18-colors-tracking", "###refine");
    colors("#fff3e6", "", "");  // light by itself
    shell.show("settings");
    save("19-light-color", "###reset colors");
    colors("", "", "");
    shell.show("algo");
    save("3-algorithms", "###preview");
    group(Group::None, "4-advanced");
    config.update({{"gui_one_euro_manual", true}, {"gui_min_cutoff", "0.002500"}, {"gui_speed_coefficient", "1.2000"}});
    group(Group::Tracking, "5-tracking-group");
    config.update({{"gui_next_crop_enabled", true}});
    group(Group::Camera, "6-camera-view");
    config.update({{"leap_lid_close_threshold_left", 0.15}, {"leap_lid_close_threshold_right", 0.15}});
    group(Group::Eyelids, "7-eyelids-next");
    config.update({{"gui_NEXT", false}, {"gui_LEAP", true}, {"leap_lid_close_threshold_left", 0.10},
                   {"leap_lid_close_threshold_right", 0.10}});
    config.edit([](Config& c) { set_roi(c.left_eye, {12, 12, 168, 168}); });
    group(Group::Eyelids, "8-eyelids-leap");
    advanced.open(Group::Camera);
    wait_for([&] {
        return test::widget_rect(shot.ctx(), {SettingsAdvancedPage::kId, static_cast<int>(EyeId::Left)}, "crop").w > 0;
    });
    save("15-leap-camera", "expanded");
    const auto app_group = rect("app group");
    CHECK(app_group.y + app_group.h <= test::widget_rect(shot.ctx(), {}, "###logs").y);
    group(Group::Tracking, "16-leap-tracking");
    config.update({{"gui_NEXT", true}, {"gui_LEAP", false}});
    settings::set_output_mode(config, settings::OutputMode::VrcftV2);
    group(Group::Connection, "9-connection");
    group(Group::Foveation, "10-foveated");
    group(Group::App, "11-app");
    shell.show("settings");
    save("12-module", "###module");
    config.update({{"gui_NEXT_gaze_mode", "independent"}});
    shell.show("algo");
    save("13-manual", "###manual");
    settings::set_output_mode(config, settings::OutputMode::PyVrcft);
    config.update({{"gui_babble", true}});
    group(Group::Connection, "14-babble");
    shell.close_pages();
    tracking.stop(5);
}

}  // namespace

TEST_CASE("settings layout pictures") {
    render("", {.width = 900, .height = 760, .scale = 2});
    render("light-", {.width = 900, .height = 760, .light = true, .scale = 2});
    render("small-", {.width = 720, .height = 540, .scale = 2});
    render("de-", {.width = 720, .height = 540, .language = "de", .scale = 2});
    render("ru-light-", {.width = 900, .height = 760, .light = true, .language = "ru", .scale = 2});
    render("ja-", {.width = 900, .height = 760, .language = "ja", .scale = 2});
    i18n::init("en");
}
