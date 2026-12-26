#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "core/calibration_state.hpp"
#include "core/log.hpp"
#include "golden_images.hpp"
#include "platform/private_files.hpp"
#include "platform/sound.hpp"
#include "support.hpp"
#include "trackers/osc_calibrate_filter.hpp"

using namespace etvr;

namespace {

// Both eyes on one store and a clock the test moves. The output filter lets everything through
struct Eyes {
    private_files::TempDir dir{"etvr-trackers-"};
    ConfigStore store{dir.path()};
    EyeFalloff pair;
    double now = 10;
    int chimes = 0;
    int dots = 0;
    std::unique_ptr<ClassicCalibration> left, right;

    explicit Eyes(bool calibrated = true) {
        for (EyeId eye : {EyeId::Left, EyeId::Right}) calibration_state::recenter_leave(eye);
        set_sound_hook([this](const std::filesystem::path& wav) {
            CHECK(wav.filename() == "completed.wav");
            ++chimes;
        });
        store.edit([&](Config& c) {
            c.settings.gui_min_cutoff = "1e12";
            c.settings.gui_NEXT = false;
            c.settings.gui_use_overlay_cal = false;
            c.eye_display_id = EyeId::Left;
            for (CameraConfig* camera : {&c.left_eye, &c.right_eye}) {
                if (!calibrated) continue;
                camera->calib_evecs = {{0.9, 0.1}, {0.1, 0.9}};
                camera->calib_axes = {20.0, 10.0};
                camera->calib_XOFF = camera->calib_YOFF = 100;
            }
        });
        const auto clock = [this] { return now; };
        left = std::make_unique<ClassicCalibration>(EyeId::Left, store, [this] { ++dots; }, pair, clock);
        right = std::make_unique<ClassicCalibration>(EyeId::Right, store, [this] { ++dots; }, pair, clock);
    }
    ~Eyes() { set_sound_hook({}); }

    ClassicGaze frame(ClassicCalibration& eye, std::optional<cv::Point2d> pupil) {
        now += 0.01;
        return eye.update(*store.get(), pupil, 0.8);
    }
    ClassicGaze frame(std::optional<cv::Point2d> pupil) { return frame(*left, pupil); }
    CameraConfig camera() const { return store.get()->left_eye; }
    bool saved() const { return std::filesystem::exists(store.file()); }
    void request_recenter() {
        calibration_state::request_recenter(store, [](double, const std::function<void()>&) {});
    }
    bool recentering() const { return store.get()->settings.gui_recenter_eyes; }
};

void check_gaze(const ClassicGaze& gaze, double x, double y) {
    CHECK(gaze.x == doctest::Approx(x));
    CHECK(gaze.y == doctest::Approx(y));
}

}  // namespace

TEST_CASE("both eyes give Python's output through a run, a recenter and every falloff mode") {
    const auto golden = golden_json("trackers/classic.json");
    Eyes eyes(false);
    eyes.now = golden["start"];
    eyes.store.edit([](Config& c) {
        c.settings.gui_min_cutoff = " 0.5 ";
        c.settings.gui_speed_coefficient = "0.9";
        c.settings.gui_flip_x_axis_right = true;
        c.settings.calibration_duration = 2;
        c.eye_display_id = EyeId::Both;
        for (CameraConfig* camera : {&c.left_eye, &c.right_eye}) {
            camera->roi_window_w = 200;
            camera->roi_window_h = 150;
        }
    });
    // Their filters start on the test's clock
    const auto clock = [&] { return eyes.now; };
    ClassicCalibration right(EyeId::Right, eyes.store, {}, eyes.pair, clock);
    ClassicCalibration left(EyeId::Left, eyes.store, {}, eyes.pair, clock);

    const auto& rows = golden["rows"];
    for (size_t row = 0; row < rows.size(); ++row) {
        const size_t i = row / 2;
        CAPTURE(row);
        if (row % 2 == 0) {
            eyes.now += 1 / 100.0;
            if (i == 20) right.start_run(), left.start_run();
            if (i == 300) eyes.request_recenter();
            if (i == 400 || i == 1000 || i == 1200 || i == 1350) {
                eyes.store.edit([i](Config& c) {
                    c.settings.gui_outer_side_falloff = i == 400;
                    c.settings.gui_left_eye_dominant = i == 1000;
                    c.settings.gui_right_eye_dominant = i == 1200;
                    c.settings.gui_flip_y_axis = i == 1350;
                });
            }
        }
        const auto& r = rows[row];
        ClassicCalibration& eye = row % 2 == 0 ? right : left;
        const ClassicGaze gaze = eye.update(*eyes.store.get(), cv::Point2d(r[0], r[1]), r[2]);
        REQUIRE(std::abs(gaze.x - r[3].get<double>()) < 1e-7);
        REQUIRE(std::abs(gaze.y - r[4].get<double>()) < 1e-7);
        REQUIRE(std::abs(gaze.velocity - r[5].get<double>()) < 1e-6);
        REQUIRE(gaze.dfr);
        REQUIRE(std::abs(gaze.dfr->x - r[6].get<double>()) < 1e-7);
        REQUIRE(std::abs(gaze.dfr->y - r[7].get<double>()) < 1e-7);
        const auto latch = eyes.pair.latched_eye();
        REQUIRE((latch ? static_cast<int>(*latch) : -1) == (r[8].is_null() ? -1 : r[8].get<int>()));
    }
    const auto config = eyes.store.get();
    for (const EyeId eye : {EyeId::Right, EyeId::Left}) {
        const auto& fit = golden["fits"][eye == EyeId::Left ? 1 : 0];
        CHECK((*config->eye(eye).calib_axes)[0] == doctest::Approx(fit[0][0].get<double>()).epsilon(1e-9));
        CHECK((*config->eye(eye).calib_axes)[1] == doctest::Approx(fit[0][1].get<double>()).epsilon(1e-9));
        CHECK(*config->eye(eye).calib_XOFF == doctest::Approx(fit[1].get<double>()));
        CHECK(*config->eye(eye).calib_YOFF == doctest::Approx(fit[2].get<double>()));
    }
}

TEST_CASE("a run without samples keeps the saved fit and only moves the centre") {
    Eyes eyes;
    eyes.left->start_run();
    eyes.now += 60;
    eyes.frame(cv::Point2d(120, 130));
    CHECK_FALSE(eyes.left->run_active());
    CHECK(eyes.camera().calib_axes == std::vector<double>{20, 10});
    CHECK(eyes.camera().calib_XOFF == 120);
    CHECK(eyes.camera().calib_YOFF == 130);
    CHECK(eyes.saved());
    CHECK(eyes.chimes == 0);
}

TEST_CASE("a run keeps the old calibration in effect until it saves its own") {
    Eyes eyes;
    const ClassicGaze before = eyes.frame(cv::Point2d(110, 100));
    eyes.left->start_run();
    for (int x = 90; x <= 110; x += 5) {
        for (int y = 80; y <= 120; y += 10) eyes.frame(cv::Point2d(x, y));
    }
    const ClassicGaze during = eyes.frame(cv::Point2d(110, 100));
    check_gaze(during, before.x, before.y);
    CHECK_FALSE(eyes.saved());
    eyes.store.edit([](Config& c) { c.left_eye.next_classic_calibration_active = true; });

    eyes.now += 60;
    eyes.frame(cv::Point2d(300, 300));  // no part of it
    CHECK((*eyes.camera().calib_axes)[0] < (*eyes.camera().calib_axes)[1]);
    CHECK(eyes.camera().calib_evecs == std::vector<std::vector<double>>{{1, 0}, {0, 1}});
    CHECK(*eyes.camera().calib_XOFF == doctest::Approx(100).epsilon(0.01));
    CHECK_FALSE(eyes.camera().next_classic_calibration_active);
    CHECK(eyes.saved());
    CHECK(eyes.chimes == 1);
}

TEST_CASE("a run that ends while the overlay's run samples takes effect at once") {
    Eyes eyes;
    eyes.left->start_run();
    for (int i = 0; i < 40; ++i) eyes.frame(cv::Point2d(i % 2 ? 90 : 110, i % 4 < 2 ? 98 : 102));
    eyes.left->set_collecting(true);
    eyes.now += 60;
    check_gaze(eyes.frame(cv::Point2d(90, 100)), 0.5, 0);
}

TEST_CASE("a cancelled run changes nothing") {
    Eyes eyes;
    eyes.left->start_run();
    for (int i = 0; i < 5; ++i) eyes.frame(cv::Point2d(90 + i, 100));
    eyes.left->cancel_run();
    eyes.now += 60;
    check_gaze(eyes.frame(cv::Point2d(92, 100)), 0.5, 0);
    CHECK_FALSE(eyes.saved());
}

TEST_CASE("an eye without a usable calibration looks straight ahead and says so once") {
    for (const bool broken : {false, true}) {
        Eyes eyes(broken);
        if (broken) eyes.store.edit([](Config& c) { c.left_eye.calib_axes = {0.0, 0.0}; });
        int errors = 0;
        log::set_sink([&](log::Level level, std::string_view module, std::string_view) {
            errors += level == log::Level::Error && module == "osc_calibrate_filter";
        });
        for (int i = 0; i < 3; ++i) check_gaze(eyes.frame(cv::Point2d(110, 95)), 0, 0);
        log::set_sink(nullptr);
        CHECK(errors == 1);
    }
}

TEST_CASE("without a pupil the last output is repeated") {
    Eyes eyes;
    const ClassicGaze last = eyes.frame(cv::Point2d(110, 96));
    CHECK(last.x != 0);
    const ClassicGaze repeated = eyes.frame(std::nullopt);
    check_gaze(repeated, last.x, last.y);
    CHECK(repeated.dfr == last.dfr);
}

TEST_CASE("x flips per eye, y for both, and only the output for foveation goes past 1") {
    Eyes eyes;
    eyes.store.edit([](Config& c) {
        c.settings.gui_flip_x_axis_left = true;
        c.settings.gui_flip_y_axis = true;
    });
    check_gaze(eyes.frame(*eyes.left, cv::Point2d(108, 96)), 0.5, -0.5);
    check_gaze(eyes.frame(*eyes.right, cv::Point2d(108, 96)), -0.5, -0.5);
    const ClassicGaze far = eyes.frame(*eyes.left, cv::Point2d(132, 100));
    CHECK(far.x == doctest::Approx(1));
    CHECK(far.dfr->x == doctest::Approx(2));
}

TEST_CASE("a filter setting that is no number yet leaves the filter alone") {
    Eyes eyes;
    eyes.frame(cv::Point2d(100, 100));
    eyes.store.edit([](Config& c) { c.settings.gui_min_cutoff = "0.0x"; });
    check_gaze(eyes.frame(cv::Point2d(92, 100)), 0.5, 0);
}

TEST_CASE("a recenter settles for 0.2 s, then saves once") {
    for (const bool overlay : {false, true}) {
        Eyes eyes;
        eyes.store.edit([&](Config& c) { c.settings.gui_use_overlay_cal = overlay; });
        eyes.request_recenter();
        eyes.frame(cv::Point2d(110, 115));
        CHECK(eyes.recentering());
        CHECK_FALSE(eyes.saved());
        CHECK(eyes.dots == 0);
        eyes.now += 0.3;
        check_gaze(eyes.frame(cv::Point2d(120, 125)), 0, 0);
        for (int i = 0; i < 3; ++i) eyes.frame(cv::Point2d(92, 100));
        CHECK_FALSE(eyes.recentering());
        CHECK(eyes.camera().calib_XOFF == 120);
        CHECK(eyes.camera().calib_YOFF == 125);
        CHECK(eyes.camera().calib_axes == std::vector<double>{20, 10});
        CHECK(eyes.saved());
        CHECK(eyes.chimes == 1);
        CHECK(eyes.dots == (overlay ? 1 : 0));
    }
}

TEST_CASE("what can't be saved is in use, but without the chime") {
    Eyes eyes;
    std::filesystem::create_directories(eyes.store.file() / "in the way");
    eyes.left->start_run();
    for (int i = 0; i < 40; ++i) eyes.frame(cv::Point2d(i % 2 ? 90 : 110, i % 4 < 2 ? 98 : 102));
    eyes.now += 60;
    eyes.frame(cv::Point2d(90, 100));
    CHECK_FALSE(eyes.left->run_active());
    CHECK(eyes.camera().calib_axes != std::vector<double>{20, 10});

    eyes.request_recenter();
    eyes.frame(cv::Point2d(110, 115));
    eyes.now += 0.3;
    eyes.frame(cv::Point2d(120, 125));
    CHECK_FALSE(eyes.recentering());
    CHECK(eyes.camera().calib_XOFF == 120);
    CHECK(eyes.chimes == 0);
}

TEST_CASE("an eye that finished keeps its centre while it waits for the other") {
    Eyes eyes;
    eyes.store.edit([](Config& c) { c.eye_display_id = EyeId::Both; });
    eyes.request_recenter();
    eyes.frame(cv::Point2d(110, 100));
    eyes.now += 0.3;
    const ConfigPtr old = eyes.store.get();
    eyes.frame(cv::Point2d(112, 100));  // done
    eyes.frame(cv::Point2d(140, 100));
    CHECK(eyes.recentering());
    eyes.frame(*eyes.right, cv::Point2d(90, 100));
    eyes.now += 0.3;
    eyes.frame(*eyes.right, cv::Point2d(91, 100));
    CHECK_FALSE(eyes.recentering());
    CHECK(eyes.camera().calib_XOFF == 112);
    CHECK(eyes.store.get()->right_eye.calib_XOFF == 91);
    CHECK(eyes.chimes == 1);
    // A snapshot from before the other eye closed the request does not start it over
    eyes.left->update(*old, cv::Point2d(140, 100), 0.8);
    CHECK(eyes.camera().calib_XOFF == 112);
}

TEST_CASE("an eye cut off in the middle of a recenter starts the next one afresh") {
    Eyes eyes;
    eyes.request_recenter();
    eyes.frame(cv::Point2d(110, 115));  // then its camera drops out
    eyes.store.edit([](Config& c) { c.settings.gui_recenter_eyes = false; });
    eyes.now += 60;
    eyes.request_recenter();
    eyes.frame(cv::Point2d(110, 115));
    CHECK(eyes.recentering());
    eyes.now += 0.3;
    eyes.frame(cv::Point2d(112, 115));
    CHECK_FALSE(eyes.recentering());
    CHECK(eyes.camera().calib_XOFF == 112);
}

TEST_CASE("the overlay's run samples while told to and saves a scaled fit") {
    Eyes eyes;
    CHECK_FALSE(eyes.left->fit_and_save());
    CHECK_FALSE(eyes.saved());
    eyes.frame(cv::Point2d(50, 50));  // not collecting yet
    eyes.left->clear_samples();
    eyes.left->set_collecting(true);
    for (int i = 0; i < 40; ++i) eyes.frame(cv::Point2d(i % 2 ? 90 : 110, i % 4 < 2 ? 98 : 102));
    eyes.left->set_collecting(false);
    eyes.frame(cv::Point2d(50, 50));
    CHECK(eyes.left->sample_count() == 40);

    CHECK(eyes.left->fit_and_save(2.0, 1.5));
    CHECK((*eyes.camera().calib_axes)[0] == doctest::Approx(50));
    CHECK((*eyes.camera().calib_axes)[1] == doctest::Approx(7.5));
    CHECK(eyes.camera().calib_XOFF == 100);
    CHECK(eyes.saved());
    check_gaze(eyes.frame(cv::Point2d(120, 100)), -0.5, 0);
}
