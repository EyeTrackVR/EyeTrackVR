#include <algorithm>
#include <filesystem>
#include <memory>
#include <opencv2/imgproc.hpp>
#include <optional>
#include <string>

#include "calibration/overlay_runs.hpp"
#include "core/calibration_state.hpp"
#include "core/clock.hpp"
#include "core/ui_thread.hpp"
#include "doctest.h"
#include "ui/shot.hpp"
#include "ui/tracking_page.hpp"

using namespace etvr;
using test::Shot;

namespace {

// Gives the same drawn picture for ever, for a source that looks like a video file
struct DrawnCamera final : cv::VideoCapture {
    bool on = false;
    bool open(const cv::String&, int) override { return on = true; }
    bool open(const cv::String&, int, const std::vector<int>&) override { return on = true; }
    bool isOpened() const override { return on; }
    void release() override { on = false; }
    bool grab() override { return on; }
    bool retrieve(cv::OutputArray out, int) override { return read(out); }
    bool read(cv::OutputArray out) override {
        sleep_s(0.01);
        cv::Mat frame(240, 240, CV_8UC3, cv::Scalar::all(170));
        cv::circle(frame, {120, 120}, 30, cv::Scalar::all(20), cv::FILLED);
        frame.copyTo(out);
        return on;
    }
    double get(int) const override { return 0; }
    bool set(int, double) override { return true; }
};

struct Nav final : Navigator {
    std::string shown = "tracking";
    void show(std::string_view page) override { shown = page; }
    void back() override {}
    const std::string& current() const override { return shown; }
    void quit() override {}
};

struct Folder {
    std::filesystem::path path = std::filesystem::temp_directory_path() / "etvr-ui-tracking-page";
    Folder() {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~Folder() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

TrackingControllerDeps no_hardware() {
    TrackingControllerDeps deps;
    deps.eye.camera.new_capture = [] { return std::make_unique<DrawnCamera>(); };
    deps.searches = {.uvc = [] { return std::vector<UvcCamera>{}; },
                     .network = [] { return std::vector<std::string>{}; },
                     .serial = [](const std::vector<CaptureSource>&) {
                         return std::vector<std::pair<std::string, std::string>>{{"found camera", "found.mp4"}};
                     }};
    deps.steam_frame = false;
    deps.psvr2_supported = false;
    deps.timer_resolution = [](bool) {};
    return deps;
}

struct Window {
    Folder folder;
    ConfigStore store{folder.path};
    OscQueue queue{kOscQueueSize};
    OverlayRuns runs{store};
    TrackingController tracking{store, queue, no_hardware()};
    CalibrationActions actions{store, tracking, runs};
    Nav nav;
    bool setup_paused = false;
    TrackingPage page{{store, nav}, tracking, actions, [this] { return setup_paused; }};
    Shot shot{{.width = 900, .height = 700}};
    Shot::Build build = [this](cui_ctx* ctx) {
        ui_thread::drain();
        tracking.tick();
        page.frame(ctx);
    };

    explicit Window(bool next = false, std::optional<EyeId> cropping = std::nullopt) {
        store.edit([&](Config& c) { c.settings.gui_NEXT = next; });
        tracking.set_cropping(cropping);
        shot.frames(build, 3);
    }
    ~Window() { runs.stop(); }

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
    // The crop box's canvas of the left eye. Waits for its picture
    cui_rect crop_area() {
        cui_rect area{};
        const auto shown = [&] {
            shot.frames([&](cui_ctx* ctx) {
                build(ctx);
                cui_push_id_int(ctx, static_cast<int>(EyeId::Left));
                area = cui_get_rect(ctx, cui_make_id(ctx, "crop"));
                cui_pop_id(ctx);
            });
            return area.w > 0;
        };
        REQUIRE(wait(shown));
        shot.frames(build, 3);
        shown();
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

TEST_CASE("each mode shows its own buttons") {
    SUBCASE("tracking") {
        Window w;
        CHECK(w.rect("###cropping mode").w > 0);
        CHECK(w.rect("###crop left").w == 0);
        CHECK(w.rect("###calibrate").w > 0);
    }
    SUBCASE("cropping") {
        Window w(false, EyeId::Right);
        CHECK(w.rect("###cropping mode").w > 0);
        CHECK(w.rect("###crop left").w > 0);
        CHECK(w.rect("###calibrate").w == 0);
    }
    SUBCASE("NEXT has no cropping") {
        Window w(true, EyeId::Right);
        CHECK_FALSE(w.tracking.cropping());
        CHECK(w.rect("###cropping mode").w == 0);
        CHECK(w.rect("###calibrate").w > 0);
    }
}

TEST_CASE("cropping: one eye at a time, and the drawn box is stored") {
    Window w;
    w.tracking.set_sources("left.mp4", std::monostate{});
    w.click("###cropping mode");
    CHECK(w.tracking.cropping() == EyeId::Left);
    w.click("###crop right");
    CHECK(w.tracking.cropping() == EyeId::Right);
    w.click("###tracking mode");
    CHECK_FALSE(w.tracking.cropping());
    w.click("###cropping mode");  // the eye chosen last
    CHECK(w.tracking.cropping() == EyeId::Right);
    w.click("###crop left");

    w.drag({60, 80}, {160, 200});
    w.drop();
    check_roi(w, {60, 80, 100, 120});
}

TEST_CASE("the crop box on the picture is the stored one, also when something else stored it") {
    Window w;
    w.tracking.set_sources("left.mp4", std::monostate{});
    w.click("###cropping mode");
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
    w.click("###cropping mode");
    w.drag({20, 20}, {80, 80});
    w.page.on_hide();
    w.shot.release();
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
    CHECK(w.nav.shown == "wizard");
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
