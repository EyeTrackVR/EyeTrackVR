#include "calibration/overlay_calibration.hpp"

#include "doctest.h"
#include "overlay_golden.hpp"
#include "run_env.hpp"
#include "scripted_overlay.hpp"

using namespace etvr;
using namespace etvr::test;
using Strings = std::vector<std::string>;

namespace {

// What the overlay logs on a Quest 3 with Virtual Desktop's FOV Tangent at 85%
constexpr const char* kNarrowedRangeLine =
    "[INFO] Gaze range: centre=(0, 0) m (0\xC2\xB0 elev)  \xC2\xB1" "1.47621 m (\xC2\xB1" "26.2\xC2\xB0) x +0.803848/-2.5173 m "
    "(15\xC2\xB0..-40\xC2\xB0 elev)  coverage=0.7  cap=30\xC2\xB0 lat/15\xC2\xB0 up/40\xC2\xB0 down  lens-polygons=yes  ellipse-scale=1\n";

struct EllipseRun : RunEnv {
    EllipseRun() {
        config.edit([](Config& c) { c.settings.calib_mode = "next"; });
        headset.log = kNarrowedRangeLine;
    }
    void run(bool notify = true) {
        CalibrationEye* eyes[] = {&left, &right};
        overlay_ellipse_calibrate(eyes, config, notify, headset.tools());
        CHECK_FALSE(left.sampling);
        CHECK_FALSE(right.sampling);
        CHECK(headset.closed == 1);
    }
    std::string mode() const { return config.get()->settings.calib_mode; }

    Headset headset;
    ScriptedEye left{EyeId::Left, headset}, right{EyeId::Right, headset};
};

}  // namespace

TEST_CASE("the ellipse grows with how far the dots were pulled in, as in Python") {
    for (const Json& entry : overlay_golden()["ellipse_scale"]) {
        const auto range = entry[0].get<std::array<double, 4>>();
        const auto scale = ellipse_range_scale(smartcal::OverlayGazeRange{range[0], range[1], range[2], range[3]});
        CHECK(scale.first == doctest::Approx(entry[1][0].get<double>()).epsilon(1e-12));
        CHECK(scale.second == doctest::Approx(entry[1][1].get<double>()).epsilon(1e-12));
    }
    CHECK(ellipse_range_scale(std::nullopt) == std::pair(1.0, 1.0));
    CHECK(ellipse_range_scale(smartcal::OverlayGazeRange{}) == std::pair(1.0, 1.0));
}

TEST_CASE("a finished ellipse run fits and saves each eye that has samples") {
    EllipseRun t;
    t.headset.signals = {0, 9};
    t.right.samples_when_sampling = 1;
    t.run();
    REQUIRE(t.left.ellipse_scale);
    CHECK(t.left.ellipse_scale->first == doctest::Approx(1.1733).epsilon(1e-4));  // tan 30 / tan 26.2
    CHECK(t.left.ellipse_scale->second == doctest::Approx(1.0));
    CHECK_FALSE(t.right.ellipse_scale);
    CHECK(t.mode() == "classic");
    CHECK(t.sounds() == Strings{"completed.wav"});
    CHECK(t.headset.finished == 1);
    CHECK(t.headset.launches == std::vector<Strings>{{"ellipse"}});
}

TEST_CASE("an ellipse fit whose settings can't be written is not announced") {
    EllipseRun t;
    t.block_settings_file();
    t.headset.signals = {0, 9};
    t.run();
    CHECK(t.left.ellipse_scale);
    CHECK(t.right.ellipse_scale);
    CHECK(t.sounds().empty());
    CHECK(t.headset.finished == 1);
}

TEST_CASE("an ellipse run cut short is only fitted after the opening orbit") {
    EllipseRun t;
    t.headset.signals = {0};
    t.headset.exit_after_signals = 1;
    SUBCASE("too early") {
        t.run();
        CHECK_FALSE(t.left.ellipse_scale);
        CHECK(t.mode() == "next");
        CHECK(t.sounds().empty());
    }
    SUBCASE("after it") {
        t.headset.signals = {0, 5};
        t.headset.on_signal = [&](int32_t signal) {
            if (signal == 5) t.headset.now = t.headset.now + 9.0;
        };
        t.run();
        CHECK(t.left.ellipse_scale);
        CHECK(t.mode() == "classic");
        CHECK(t.sounds() == Strings{"completed.wav"});
    }
    CHECK(t.notices().empty());  // it came up: SteamVR runs
    CHECK(t.headset.finished == 0);
}

TEST_CASE("an ellipse run that never came up tells only a user who asked") {
    EllipseRun t;
    t.headset.signals.clear();
    t.headset.exit_after_signals = 1;
    SUBCASE("asked") {
        t.run(true);
        CHECK(t.notices() == Strings{"status.steamvr_not_running"});
    }
    SUBCASE("not asked") {
        t.run(false);
        CHECK(t.notices().empty());
    }
    CHECK(t.left.samples == 0);
    CHECK_FALSE(t.left.ellipse_scale);
}

TEST_CASE("the centre dot ends the recenter whether or not the overlay came up") {
    RunEnv env;
    env.config.edit([](Config& c) { c.settings.gui_recenter_eyes = true; });
    Headset headset;
    headset.signals = {0};
    SUBCASE("shown") {}
    SUBCASE("no overlay") { headset.missing = true; }
    ScriptedEye eye(EyeId::Left, headset);
    SUBCASE("an eye is still recentering") {
        calibration_state::recenter_arm(EyeId::Right);
        center_overlay_calibrate(eye, env.config, headset.tools());
        CHECK(env.config.get()->settings.gui_recenter_eyes);
        calibration_state::recenter_leave(EyeId::Right);
    }
    center_overlay_calibrate(eye, env.config, headset.tools());
    CHECK_FALSE(env.config.get()->settings.gui_recenter_eyes);
    CHECK(eye.calibrations_stopped >= 1);
    CHECK(headset.launches.front() == Strings{"center"});
}
