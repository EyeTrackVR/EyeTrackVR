#include "calibration/overlay_runs.hpp"

#include "doctest.h"
#include "fake_overlay.hpp"
#include "run_env.hpp"
#include "scripted_overlay.hpp"

using namespace etvr;
using namespace etvr::test;
using Strings = std::vector<std::string>;

namespace {

OverlayRuns::RefinementSource no_model() {
    return [] { return nullptr; };
}

RunTools tools_of(const FakeOverlay& fake) {
    RunTools tools = RunTools::real();
    tools.launch = fake.launcher();
    return tools;
}

}  // namespace

TEST_CASE("one run has the overlay until its program is gone, then the next may start") {
    RunEnv env;
    FakeOverlay fake;
    fake.signals = {0, 9};
    fake.linger_s = 0.5;
    OverlayRuns runs(env.config, no_model(), tools_of(fake));
    REQUIRE(runs.start_ellipse({}, true));
    CHECK(calibration_state::overlay_active());
    CHECK_FALSE(calibration_state::overlay_run());  // it can't be asked to stop
    CHECK_FALSE(runs.start_range_check({}, true));
    CHECK_FALSE(runs.start_gaze_preview(true));
    CHECK_FALSE(runs.gaze_preview_running());
    REQUIRE(wait_until([&] { return env.sounds() == Strings{"completed.wav"}; }));
    CHECK(calibration_state::overlay_active());  // its completion card is still up
    runs.wait();
    CHECK_FALSE(calibration_state::overlay_active());
    CHECK(fake.signal_port_free());
    CHECK(runs.start_ellipse({}, true));
    runs.wait();
    CHECK(env.notices().empty());
}

TEST_CASE("a missing overlay is only reported when the user asked") {
    RunEnv env;
    Headset headset;
    headset.missing = true;
    OverlayRuns runs(env.config, no_model(), headset.tools());
    for (const bool notify : {false, true}) {
        CHECK(runs.start_ellipse({}, notify));
        runs.wait();
        CHECK(runs.start_smartcal({}, notify));
        runs.wait();
        CHECK(runs.start_range_check({}, notify));
        runs.wait();
        CHECK(runs.start_gaze_preview(notify));
        runs.wait();
        CHECK_FALSE(runs.start_expression_refinement(notify));
    }
    CHECK(env.notices() == Strings{"status.overlay_missing", "status.overlay_missing", "status.overlay_missing", "status.overlay_missing",
                                   "refine.no_model"});
    CHECK_FALSE(calibration_state::overlay_active());
}

TEST_CASE("the preview runs from its start until it is stopped, and can be started again") {
    RunEnv env;
    FakeOverlay fake;
    fake.preview = true;
    OverlayRuns runs(env.config, no_model(), tools_of(fake));
    runs.stop_gaze_preview();  // left over from nothing: the next one is not affected
    for (int i = 0; i < 2; ++i) {
        REQUIRE(runs.start_gaze_preview(true));
        CHECK(runs.gaze_preview_running());
        CHECK(wait_until([&] {
            runs.feed_gaze_preview(EyeId::Left, {}, true);
            return fake.commands().size() >= 2;
        }));
        runs.stop_gaze_preview();
        runs.wait();
        CHECK_FALSE(runs.gaze_preview_running());
        CHECK(fake.commands().back() == "200");
        std::filesystem::remove(fake.folder() / "commands.txt");
    }
    CHECK(env.notices().empty());
}

TEST_CASE("the app's exit ends the run under way and starts nothing more") {
    RunEnv env;
    FakeOverlay fake;
    fake.signals = {0};
    fake.linger_s = 60.0;
    Headset headset;
    ScriptedEye eye(EyeId::Left, headset);
    OverlayRuns runs(env.config, no_model(), tools_of(fake));
    REQUIRE(runs.start_ellipse({&eye}, true));
    REQUIRE(wait_until([&] { return !fake.printed().empty(); }));
    const double started = now_s();
    runs.request_stop();
    CHECK(now_s() - started < 1.5);
    runs.stop();
    CHECK(now_s() - started < 3.0);
    CHECK_FALSE(calibration_state::overlay_active());
    CHECK_FALSE(runs.start_ellipse({}, true));
    CHECK_FALSE(calibration_state::overlay_active());
    CHECK(fake.signal_port_free());
}
