#include <algorithm>
#include <opencv2/core.hpp>
#include <optional>
#include <string>

#include "calibration/overlay_runs.hpp"
#include "core/calibration_state.hpp"
#include "core/clock.hpp"
#include "core/ui_thread.hpp"
#include "doctest.h"
#include "pipeline/fake_tracking.hpp"
#include "platform/private_files.hpp"
#include "ui/page_test.hpp"
#include "ui/shot.hpp"
#include "ui/tracking_page.hpp"
#include "ui/settings_advanced_page.hpp"

using namespace etvr;
using test::Shot;

namespace {

TrackingControllerDeps no_hardware(pipeline_test::FakeCameras& cameras) {
    auto deps = pipeline_test::simulated_tracking(cameras);
    deps.searches = {.uvc = [] { return std::vector<UvcCamera>{}; },
                     .network = [] { return std::vector<std::string>{}; },
                     .serial = [](const std::vector<CaptureSource>&) {
                         return std::vector<std::pair<std::string, std::string>>{{"found camera", "found.mp4"}};
                     }};
    return deps;
}

struct Window {
    private_files::TempDir folder{"etvr-ui-"};
    ConfigStore store{folder.path()};
    OscQueue queue{kOscQueueSize};
    OverlayRuns runs{store};
    pipeline_test::FakeCameras cameras;
    TrackingController tracking{store, queue, no_hardware(cameras)};
    CalibrationActions actions{store, tracking, runs};
    test::FakeNavigator nav;
    bool setup_paused = false;
    DfrController dfr{store};
    SettingsAdvancedPage advanced{{store, nav}, tracking, queue, dfr};
    TrackingPage page{{store, nav}, tracking, actions, advanced, [this] { return setup_paused; }};
    Shot shot{{.width = 900, .height = 700}};
    Shot::Build build = [this](cui_ctx* ctx) {
        ui_thread::drain();
        tracking.tick();
        if (nav.page == SettingsAdvancedPage::kId)
            advanced.frame(ctx);
        else
            page.frame(ctx);
    };

    explicit Window(bool next = false, std::optional<EyeId> cropping = std::nullopt) {
        store.edit([&](Config& c) {
            c.settings.gui_NEXT = next;
            c.settings.gui_LEAP = !next;
        });
        tracking.set_cropping(cropping);
        shot.frames(build, 3);
    }
    ~Window() { runs.stop(); }

    void edit_crop() {
        advanced.open(SettingsAdvancedPage::Group::Camera);
        shot.frames(build, 12);
    }

    // Zero-sized when it was never on the page
    cui_rect rect(const char* id, const char* scope = nullptr) {
        cui_rect out{};
        shot.frames(
            [&](cui_ctx* ctx) {
                build(ctx);
                if (scope) cui_push_id(ctx, scope);
                out = cui_get_rect(ctx, cui_make_id(ctx, id));
                if (scope) cui_pop_id(ctx);
            },
            2);
        return out;
    }
    void click(const char* id) {
        const cui_rect at = rect(id);
        REQUIRE(at.w > 0);
        shot.click(at, build);
        shot.frames(build, 2);
    }
    // Draws until it is true. For what the engine's threads bring
    template <typename Condition>
    bool wait(Condition&& done) {
        const double end = now_s() + 5;
        while (!done()) {
            if (now_s() > end) return false;
            shot.frames(build);
            sleep_s(0.005);
        }
        return true;
    }
    // CUI remembers the last rectangle after switching eyes. Wait for a live resize handle.
    cui_rect crop_area() {
        cui_rect area{};
        const cv::Rect box = roi_of(store.get()->left_eye);
        REQUIRE(wait([&] {
            area = test::widget_rect(shot.ctx(), {static_cast<int>(EyeId::Left)}, "crop");
            if (area.w <= 0) return false;
            const float scale = (area.w - 12) / 240;
            shot.move(area.x + 6 + static_cast<float>(box.x + box.width / 2) * scale, area.y + 6 + static_cast<float>(box.y) * scale);
            shot.frames(build);
            return cui_get_cursor(shot.ctx()) == CUI_CURSOR_RESIZE_NS;
        }));
        return area;
    }
    // Presses at one point of the 240 by 240 camera picture and moves to another. It lies 6 points inside the area
    void drag(cv::Point2f from, cv::Point2f to) {
        const cui_rect area = crop_area();
        const float scale = (area.w - 12) / 240;
        shot.move(area.x + 6 + from.x * scale, area.y + 6 + from.y * scale);
        shot.frames(build);
        shot.press();
        shot.frames(build);
        shot.move(area.x + 6 + to.x * scale, area.y + 6 + to.y * scale);
        shot.frames(build, 2);
    }
    void drop() {
        shot.release();
        shot.frames(build, 2);
    }
    CaptureSource source(EyeId eye) { return store.get()->eye(eye).capture_source; }
};

void check_roi(Window& w, cv::Rect expected) {
    const cv::Rect roi = roi_of(w.store.get()->left_eye);
    CHECK(std::abs(roi.x - expected.x) <= 1);
    CHECK(std::abs(roi.y - expected.y) <= 1);
    CHECK(std::abs(roi.width - expected.width) <= 2);
    CHECK(std::abs(roi.height - expected.height) <= 2);
}

}  // namespace

TEST_CASE("a typed source waits for Connect") {
    Window w;
    const cui_rect left = w.rect("box", "left source");
    REQUIRE(left.w > 0);
    w.shot.click({left.x + 10, left.y, 40, 30}, w.build);
    w.shot.type("typed.mp4");
    w.shot.frames(w.build, 2);
    CHECK(w.tracking.fields().left == "typed.mp4");
    CHECK_FALSE(has_source(w.source(EyeId::Left)));
    w.click("###connect");
    CHECK(w.source(EyeId::Left) == CaptureSource("typed.mp4"));
    CHECK(w.wait([&] { return w.tracking.eye(EyeId::Left).started(); }));
    CHECK_FALSE(w.tracking.eye(EyeId::Right).started());
}

TEST_CASE("a source picked from the list connects at once") {
    Window w;
    w.click("###scan");
    REQUIRE(w.wait([&] { return w.tracking.source_choices().size() > 1; }));
    const cui_rect right = w.rect("box", "right source");
    w.shot.click({right.x + right.w - 28, right.y, 26, 30}, w.build);
    w.shot.frames(w.build, 30);
    // Below "No camera selected"
    w.shot.click({right.x + 20, right.y + 30 + 6 + 5 + 33, 60, 30}, w.build);
    w.shot.frames(w.build, 3);
    CHECK(w.tracking.fields().right == "found camera");
    CHECK(w.source(EyeId::Right) == CaptureSource("found.mp4"));
}

TEST_CASE("LEAP shows a shortcut to a missing crop, and NEXT has no LEAP editor") {
    SUBCASE("a set crop needs no shortcut") {
        Window w;
        w.tracking.set_sources("left.mp4", std::monostate{});
        CHECK(w.rect("###crop").w == 0);
        CHECK(w.rect("###crop left").w == 0);
        CHECK(w.rect("###calibrate").w > 0);
    }
    SUBCASE("a missing right crop opens that eye") {
        Window w;
        w.tracking.set_sources(std::monostate{}, "right.mp4");
        w.store.edit([](Config& c) { set_roi(c.right_eye, {}); });
        w.click("###crop");
        CHECK(w.nav.page == SettingsAdvancedPage::kId);
        CHECK(w.tracking.cropping() == EyeId::Right);
        CHECK(w.rect("###crop left").w > 0);
        w.advanced.on_hide();
        CHECK_FALSE(w.tracking.cropping());
    }
    SUBCASE("NEXT has no LEAP cropping mode") {
        Window w(true, EyeId::Right);
        CHECK_FALSE(w.tracking.cropping());
        CHECK(w.rect("###crop").w == 0);
        CHECK(w.rect("###calibrate").w > 0);
        w.edit_crop();
        CHECK(w.rect("###crop left").w == 0);
        CHECK_FALSE(w.tracking.cropping());
    }
}

TEST_CASE("cropping: one eye at a time, and the drawn box is stored") {
    Window w;
    w.tracking.set_sources("left.mp4", std::monostate{});
    w.edit_crop();
    CHECK(w.tracking.cropping() == EyeId::Left);
    w.click("###crop right");
    CHECK(w.tracking.cropping() == EyeId::Right);
    w.advanced.on_hide();
    CHECK_FALSE(w.tracking.cropping());
    w.edit_crop();
    CHECK(w.tracking.cropping() == EyeId::Right);
    w.click("###crop left");

    w.drag({60, 80}, {160, 200});
    w.drop();
    check_roi(w, {60, 80, 100, 120});
}

TEST_CASE("the crop box on the picture is the stored one, also when something else stored it") {
    Window w;
    w.tracking.set_sources("left.mp4", std::monostate{});
    w.edit_crop();
    w.drag({30, 30}, {90, 90});
    w.drop();
    w.store.edit([](Config& c) { set_roi(c.left_eye, {60, 60, 60, 60}); });
    w.drag({120, 120}, {180, 200});  // by its corner
    w.drop();
    check_roi(w, {60, 60, 120, 140});
}

TEST_CASE("a crop box being drawn when the page goes away is not stored") {
    Window w;
    w.tracking.set_sources("left.mp4", std::monostate{});
    w.store.edit([](Config& c) { set_roi(c.left_eye, {100, 100, 60, 60}); });
    w.edit_crop();
    w.drag({20, 20}, {80, 80});
    w.advanced.on_hide();
    w.shot.release();
    w.edit_crop();
    w.crop_area();
    check_roi(w, {100, 100, 60, 60});
}

TEST_CASE("the buttons: recenter without an eye tells the user, the wizard opens, refine needs a running NEXT") {
    Window w;
    std::string told;
    calibration_state::set_user_notifier([&](std::string_view key) { told = key; });
    w.click("###recenter");
    calibration_state::set_user_notifier({});
    CHECK(told == "status.no_camera");
    CHECK(w.rect("###refine").w == 0);
    CHECK(w.page.style().refresh_hz == 0);  // nothing live to show
    w.click("###wizard");
    CHECK(w.nav.page == "wizard");
}

TEST_CASE("the wizard's button stands out while setup waits to be continued") {
    Window w;
    const cui_rect button = w.rect("###wizard");
    const auto fill = [&] {
        w.shot.frames(w.build, 30);
        return w.shot.pixels().at<cv::Vec4b>(static_cast<int>(button.y + 5), static_cast<int>(button.x + 10));
    };
    const cv::Vec4b before = fill();
    w.setup_paused = true;
    CHECK(fill() != before);
    w.setup_paused = false;
    CHECK(fill() == before);
}

TEST_CASE("the pictures stand still while another window has the keyboard") {
    Window w;
    w.tracking.set_sources("left.mp4", std::monostate{});
    REQUIRE(w.wait([&] { return w.tracking.any_started(); }));
    w.shot.frames(w.build, 2);
    CHECK(w.page.style().refresh_hz == TrackingPage::kRefreshHz);
    cui_input_focus(w.shot.ctx(), false);
    w.shot.frames(w.build, 2);
    CHECK(w.page.style().refresh_hz == 0);
}
