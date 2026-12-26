#include <optional>

#include "core/runtime_state.hpp"
#include "doctest.h"
#include "ui/algo_page.hpp"
#include "ui/settings_advanced_page.hpp"
#include "ui/eyelid_tuning.hpp"
#include "ui/page_test.hpp"
#include "ui/shot.hpp"

using namespace etvr;
using test::Shot;
using Group = SettingsAdvancedPage::Group;
using test::widget_rect;

namespace {

struct Algo {
    test::TempConfig temp;
    test::FakeNavigator navigator;
    OscQueue queue{kOscQueueSize};
    TrackingController tracking{temp.config, queue};
    OverlayRuns runs{temp.config};
    DfrController dfr{temp.config};
    SettingsAdvancedPage advanced{{temp.config, navigator}, tracking, queue, dfr, {.restart = [](const auto&) {}, .steamvr = true}};
    AlgoPage page{{temp.config, navigator}, tracking, runs, advanced};
    Page* shown = &page;
    std::optional<Shot> shot;  // new for each page: CUI remembers where widgets were that are gone
    Shot::Build build = [this](cui_ctx* ctx) { shown->frame(ctx); };

    void open(Page& next, Group group = Group::Eyelids) {
        shown->on_hide();
        shown = &next;
        if (shown == &advanced) advanced.open(group);
        next.on_show();
        shot.emplace(test::ShotOptions{.width = 900, .height = 1200});
        shot->frames(build, 3);
    }
    void click(std::initializer_list<test::ScopeId> scopes, const char* id, cui_id salt = 0) {
        const cui_rect rect = widget_rect(shot->ctx(), scopes, id, salt);
        REQUIRE(rect.w > 0);
        shot->click(rect, build);
    }
    Settings settings() const { return temp.config.get()->settings; }
};

}  // namespace

TEST_CASE("the points of an eyelid bar") {
    CHECK(nearest_lid_point(10, 0, 30) == LidPoint::Close);
    CHECK(nearest_lid_point(20, 0, 30) == LidPoint::Widen);
    CHECK(nearest_lid_point(4, 5, 5) == LidPoint::Close);  // both in one place: the side decides
    CHECK(nearest_lid_point(6, 5, 5) == LidPoint::Widen);
    CHECK(drag_lid_point({0.1, 0.9}, LidPoint::Close, 0.256) == LidPoints{0.26, 0.9});
    CHECK(drag_lid_point({0.1, 0.9}, LidPoint::Close, 1.2) == LidPoints{0.88, 0.9});
    CHECK(drag_lid_point({0.1, 0.9}, LidPoint::Close, -1) == LidPoints{-0.3, 0.9});
    CHECK(drag_lid_point({0.1, 0.9}, LidPoint::Widen, 0) == LidPoints{0.1, 0.12});
    CHECK(drag_lid_point({0.1, 0.9}, LidPoint::Widen, 2) == LidPoints{0.1, 1.3});
}

TEST_CASE("an eyelid bar drags the nearest point, as far as the other one") {
    Shot shot({.width = 400, .height = 100});
    LidPoints points{0.1, 0.9};
    int changes = 0;
    const Shot::Build build = [&](cui_ctx* ctx) {
        const auto column = ui::column(ctx, {.width = CUI_FILL, .pad = 10});
        changes += eyelid_bar(ctx, "bar", points, 0.5);
    };
    shot.frames(build, 3);
    const cui_rect bar = widget_rect(shot.ctx(), {}, "bar");
    const auto move = [&](double value) {
        shot.move(bar.x + 4 + static_cast<float>((value - kLidBarMin) / (kLidBarMax - kLidBarMin)) * (bar.w - 8), bar.y + 10);
        shot.frames(build);
    };
    move(0.8);
    CHECK(changes == 0);
    shot.press();
    shot.frames(build);
    CHECK(points.widen == doctest::Approx(0.8).epsilon(0.02));
    CHECK(points.close == 0.1);
    move(0.05);
    CHECK(points == LidPoints{0.1, 0.12});
    shot.release();
    shot.frames(build);
    shot.keep("eyelid bar");
    changes = 0;
    move(0.6);
    CHECK(changes == 0);
}

TEST_CASE("the tracker is picked on the advanced page, and NEXT's options are only there for NEXT") {
    Algo t;
    t.open(t.page);
    const auto has = [&](std::initializer_list<test::ScopeId> scopes, const char* id, cui_id salt = 0) {
        return widget_rect(t.shot->ctx(), scopes, id, salt).w > 0;
    };
    CHECK(has({}, "model size"));
    CHECK_FALSE(has({}, "###redo"));

    t.temp.config.edit([](Config& c) {
        c.settings.gui_NEXT = false;
        c.settings.gui_LEAP = true;
    });
    t.open(t.page);
    t.shot->frames(t.build, 3);
    CHECK_FALSE(has({}, "model size"));
    t.shot->keep("algo leap");
    CHECK_FALSE(has({}, "###redo"));
    t.open(t.advanced);
    CHECK(has({}, "calibration_duration"));
    CHECK_FALSE(has({}, "###gui_NEXT_calib_lids_brows", test::kCheckboxId));
    t.click({}, "###redo");
    const ConfigPtr config = t.temp.config.get();
    CHECK(config->left_eye.leap_calib_request_seq == 1);
    CHECK(config->right_eye.leap_calib_request_seq == 1);
    t.click({}, "###redo");  // still says that it restarts
    CHECK(t.temp.config.get()->left_eye.leap_calib_request_seq == 1);

    t.open(t.advanced);
    CHECK(t.settings().gui_LEAP);
    CHECK_FALSE(t.settings().gui_NEXT);
    CHECK_FALSE(has({}, "###gui_NEXT_lid", test::kCheckboxId));
    CHECK_FALSE(has({}, "###gui_pupil_dilation", test::kCheckboxId));
    CHECK_FALSE(has({"gui_thresh_add", "more"}, CUI_ICON_PLUS));
    t.shot->keep("algo advanced");

    t.open(t.advanced, Group::Tracking);
    CHECK(has({}, "###gui_use_overlay_cal", test::kCheckboxId));
    CHECK_FALSE(has({}, "###gui_NEXT_squint_y_hold", test::kCheckboxId));
    const auto choose = [&](cui_key key) {
        t.click({}, "tracker");
        t.shot->frames(t.build, 20);
        t.shot->key(key, t.build);
        t.shot->key(CUI_KEY_ENTER, t.build);
        t.shot->frames(t.build, 30);
    };
    choose(CUI_KEY_UP);
    CHECK(t.temp.saved().gui_NEXT);
    CHECK_FALSE(t.temp.saved().gui_LEAP);
    t.open(t.advanced, Group::Tracking);
    CHECK_FALSE(has({}, "###gui_use_overlay_cal", test::kCheckboxId));
    CHECK(has({}, "###gui_NEXT_squint_y_hold", test::kCheckboxId));
    choose(CUI_KEY_DOWN);
    CHECK_FALSE(t.temp.saved().gui_NEXT);
    CHECK(t.temp.saved().gui_LEAP);
}

TEST_CASE("only the non-fused NEXT modes need a dominant eye") {
    Algo t;
    for (const std::string mode : {"fused", "independent", "dominant"}) {
        t.temp.config.update({{"gui_NEXT_gaze_mode", mode}});
        t.open(t.page);
        CHECK((widget_rect(t.shot->ctx(), {}, "dominant eye").w > 0) == (mode != "fused"));
        CHECK(t.page.style().refresh_hz == 0);
    }
    t.open(t.advanced);
    CHECK(widget_rect(t.shot->ctx(), {}, "calibration_duration").w == 0);
    CHECK(widget_rect(t.shot->ctx(), {}, "###gui_NEXT_calib_lids_brows", test::kCheckboxId).w > 0);
    CHECK(widget_rect(t.shot->ctx(), {}, "###redo").w == 0);
    t.temp.config.edit([](Config& c) { c.left_eye.capture_source = "hmd://left"; });
    t.open(t.advanced, Group::Tracking);
    for (const char* id : {"camera group", "tracker", "tracking device"})
        CHECK(widget_rect(t.shot->ctx(), {}, id).w == 0);
}

TEST_CASE("values of an older settings file are stored as the page shows them") {
    Algo t;
    t.temp.config.edit([](Config& c) {
        c.settings.gui_NEXT = false;
        c.settings.gui_model_variant = "BSB LARGE";
        c.settings.gui_model_size = "";
        c.settings.gui_NEXT_gaze_mode = "?";
        c.settings.gui_gaze_scale_x = 3;
        c.settings.calibration_duration = 20;
    });
    t.open(t.page);
    t.page.on_hide();
    const Settings s = t.temp.saved();
    CHECK(s.gui_NEXT);
    CHECK(s.gui_model_variant == "BSB");
    CHECK(s.gui_model_size == "LARGE");
    CHECK(s.gui_NEXT_gaze_mode == "fused");
    CHECK(s.gui_gaze_scale_x == 2);
    CHECK(s.leap_calibration_duration == 20);
}

TEST_CASE("eyelid points act at once and are saved after") {
    Algo t;
    t.open(t.advanced);
    const int left = static_cast<int>(EyeId::Left);
    const char* key = "leap_lid_close_threshold_left";
    t.click({left, key, "more"}, CUI_ICON_PLUS);
    CHECK(t.settings().leap_lid_close_threshold_left == 0.15);
    CHECK_FALSE(std::filesystem::exists(t.temp.config.file()));

    t.click({left, key}, key);
    t.shot->key(CUI_KEY_END, t.build);
    t.shot->type("x");
    t.shot->frames(t.build, 2);
    CHECK(t.settings().leap_lid_close_threshold_left == 0.15);  // "0.15x" is no number
    t.shot->key(CUI_KEY_BACKSPACE, t.build);
    t.shot->type("5");
    t.shot->frames(t.build, 2);
    CHECK(t.settings().leap_lid_close_threshold_left == 0.155);
    t.advanced.on_hide();
    CHECK(t.temp.saved().leap_lid_close_threshold_left == 0.155);

    t.open(t.advanced);
    t.click({}, "###reset lids");
    CHECK(t.settings().leap_lid_close_threshold_left == kDefaultLidCloseThreshold);
}

TEST_CASE("the sync sliders step by 5 and keep a value between") {
    Algo t;
    t.temp.config.edit([](Config& c) { c.settings.gui_NEXT_lid_sync = 57; });
    t.open(t.advanced);
    t.advanced.on_hide();
    CHECK(t.settings().gui_NEXT_lid_sync == 57);
    t.open(t.advanced);
    t.click({"gui_NEXT_lid_sync", "more"}, CUI_ICON_PLUS);
    t.advanced.on_hide();
    CHECK(t.settings().gui_NEXT_lid_sync == 62);
}

TEST_CASE("the advanced page's title follows a new language") {
    Algo t;
    i18n::init("en");
    const std::string english = t.advanced.title();
    i18n::init("de");  // as the setup wizard does
    CHECK(t.advanced.title() != english);
    CHECK(t.advanced.title() == tr("settings_base.advanced_page_title"));
    i18n::init("en");
}
