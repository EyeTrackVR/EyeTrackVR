#include <nlohmann/json.hpp>

#include "calibration/calibration_actions.hpp"

#include "core/ui_thread.hpp"
#include "doctest.h"
#include "osc/osc_message.hpp"
#include "../pipeline/fake_tracking.hpp"
#include "run_env.hpp"
#include "scripted_overlay.hpp"

using namespace etvr;
using namespace etvr::test;
using Strings = std::vector<std::string>;

namespace {

// The app without a camera. What needs a running eye is covered by the tests of the runs
struct Actions : RunEnv {
    Headset headset;
    OscQueue osc{kOscQueueSize};
    OverlayRuns runs{config, [] { return nullptr; }, headset.tools()};
    TrackingController tracking{config, osc};
    CalibrationActions actions{config, tracking, runs};

    void set(const Json& settings) { config.update(settings); }
};

}  // namespace

TEST_CASE("without a camera a calibration only tells the user why it did not start") {
    Actions t;
    t.actions.toggle_calibration();
    t.set({{"gui_NEXT", false}, {"gui_LEAP", true}});
    t.actions.toggle_calibration();
    t.actions.toggle_refinement();
    CHECK(t.notices() == Strings{"status.no_camera", "status.no_camera", "status.no_camera"});
    CHECK(t.headset.launches.empty());
    CHECK_FALSE(t.actions.calibrating());
}

TEST_CASE("NEXT attempts overlay calibration even if LEAP uses on-screen calibration") {
    Actions t;
    t.set({{"gui_use_overlay_cal", false}});
    t.actions.toggle_calibration();
    CHECK(t.notices() == Strings{"status.no_camera"});
    CHECK_FALSE(t.config.get()->settings.gui_use_overlay_cal);
}

TEST_CASE("both the button and OSC launch NEXT in the headset with an old overlay preference") {
    RunEnv env;
    env.config.update({{"gui_use_overlay_cal", false}});
    pipeline_test::FakeCameras cameras;
    OscQueue osc{kOscQueueSize};
    TrackingController tracking(env.config, osc, pipeline_test::simulated_tracking(cameras));
    Headset headset;
    headset.missing = true;
    OverlayRuns runs(env.config, [] { return nullptr; }, headset.tools());
    CalibrationActions actions(env.config, tracking, runs);
    tracking.set_sources("left.mp4", std::monostate{});
    REQUIRE(tracking.any_started());
    actions.toggle_calibration();
    runs.wait();
    REQUIRE(headset.launches.size() == 1);
    CHECK(env.notices() == Strings{kOverlayMissing});
    actions.osc_recalibrate({true});
    ui_thread::drain();
    runs.wait();
    REQUIRE(headset.launches.size() == 2);
    CHECK(headset.launches.front() == headset.launches.back());
    CHECK_FALSE(env.config.get()->settings.gui_use_overlay_cal);
    tracking.stop(5);
}

TEST_CASE("the button stops a Smart Calib and no other run") {
    using calibration_state::OverlayRun;
    Actions t;
    REQUIRE(calibration_state::begin_overlay_run(OverlayRun::Smartcal));
    CHECK(t.actions.calibrating());
    t.actions.osc_recalibrate({true});
    ui_thread::drain();
    CHECK(calibration_state::overlay_keep_going());  // OSC never stops one
    t.actions.toggle_calibration();
    CHECK_FALSE(calibration_state::overlay_keep_going());
    calibration_state::end_overlay_run();
    REQUIRE(calibration_state::begin_overlay_run(OverlayRun::Refine));
    CHECK_FALSE(t.actions.calibrating());
    t.actions.toggle_calibration();
    CHECK(calibration_state::overlay_keep_going());
    calibration_state::end_overlay_run();
}

TEST_CASE("the OSC trigger takes only a true, says nothing to the user, and ends with the actions") {
    Actions t;
    t.actions.osc_recalibrate({true});
    t.actions.osc_recalibrate({false});
    t.actions.osc_recalibrate({1.0});
    t.set({{"gui_use_overlay_cal", false}});
    t.actions.osc_recalibrate({true});
    ui_thread::drain();
    CHECK(t.notices().empty());
    {
        CalibrationActions gone(t.config, t.tracking, t.runs);
        gone.osc_recalibrate({true});
    }
    ui_thread::drain();
}

TEST_CASE("a stored refinement is cleared by the same button") {
    Actions t;
    CHECK(t.actions.refine_state() == CalibrationActions::RefineState{false, false});
    t.set({{"next_refine_expression", {{"model", "x"}}}});
    CHECK(t.actions.refine_state().refined);
    t.actions.toggle_refinement();
    CHECK_FALSE(t.actions.refine_state().refined);
    CHECK_FALSE(t.config.get()->settings.next_refine_expression);
    CHECK(t.notices().empty());
}
