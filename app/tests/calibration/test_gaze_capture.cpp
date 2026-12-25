#include "calibration/gaze_capture.hpp"
#include "doctest.h"
#include "overlay_golden.hpp"
#include "scripted_overlay.hpp"

using namespace etvr;
using namespace etvr::test;

TEST_CASE("blinks are judged against the usual lid of the run, as in Python") {
    for (const Json& entry : overlay_golden()["open_lid"]) CHECK(open_lid(entry[0].get<std::vector<double>>()) == entry[1].get<double>());
}

TEST_CASE("waiting for a resting gaze decides as Python does") {
    for (const Json& expected : overlay_golden()["gaze_waits"]) {
        Headset headset;
        const auto recorded = [&](size_t eye) {
            // Frame by frame, handed out by index: the recording's times are rounded
            return [frames = expected["eyes"][eye].get<std::vector<std::vector<double>>>()](double time) {
                size_t i = 0;
                while (i + 1 < frames.size() && frames[i + 1][0] <= time) ++i;
                return smartcal::Sample{frames[i][1], frames[i][2], frames[i][3], 0.5};
            };
        };
        const auto times = [&](size_t eye) {
            std::vector<double> at;
            for (const Json& frame : expected["eyes"][eye]) at.push_back(frame[0]);
            return at;
        };
        ScriptedEye left(EyeId::Left, headset, recorded(0)), right(EyeId::Right, headset, recorded(1));
        left.frame_times = times(0);
        right.frame_times = times(1);
        CalibrationEye* eyes[] = {&left, &right};
        const RunTools tools = headset.tools();
        GazeTrace trace(eyes, tools.now, tools.sleep);
        for (const Json& wait : expected["waits"]) {
            const double rest = wait["rest"].is_null() ? kSettleS : wait["rest"].get<double>();
            CHECK(trace.wait_until_resting(wait["timeout"], rest) == wait["rested"].get<bool>());
            const double now = headset.now;
            CHECK(now == doctest::Approx(wait["now"].get<double>()).epsilon(1e-12));
            const auto stretch = trace.steadiest_stretch();
            CHECK(stretch.has_value() == !wait["stretch"].is_null());
            if (stretch && !wait["stretch"].is_null()) {
                CHECK(stretch->first == doctest::Approx(wait["stretch"][0].get<double>()).epsilon(1e-12));
                CHECK(stretch->second == doctest::Approx(wait["stretch"][1].get<double>()).epsilon(1e-12));
            }
            CHECK(trace.open_lid(left) == doctest::Approx(wait["open_lids"][0].get<double>()).epsilon(1e-12));
            CHECK(trace.open_lid(right) == doctest::Approx(wait["open_lids"][1].get<double>()).epsilon(1e-12));
            CHECK(trace.scatter(now - 0.3, now) == doctest::Approx(wait["scatter"].get<double>()).epsilon(1e-9));
        }
    }
}

TEST_CASE("an eye without frames does not hold up the other, and two silent ones never rest") {
    Headset headset;
    ScriptedEye steady(EyeId::Left, headset, [](double) { return smartcal::Sample{0.1, 0.2, 0.8, 0.5}; });
    ScriptedEye stalled(EyeId::Right, headset);
    CalibrationEye* both[] = {&steady, &stalled};
    const RunTools tools = headset.tools();
    GazeTrace trace(both, tools.now, tools.sleep);
    CHECK(trace.wait_until_resting(1.0));
    CHECK(headset.now.load() == doctest::Approx(100.2).epsilon(1e-3));
    CalibrationEye* silent[] = {&stalled};
    GazeTrace idle(silent, tools.now, tools.sleep);
    CHECK_FALSE(idle.wait_until_resting(0.5));
    CHECK_FALSE(idle.steadiest_stretch());
}

TEST_CASE("frames the model gave no numbers for do not keep a steady gaze from resting") {
    Headset headset;
    int frame = 0;
    ScriptedEye eye(EyeId::Left, headset, [&](double) {
        return ++frame % 4 ? smartcal::Sample{0.1, 0.2, 0.8, 0.5} : smartcal::Sample{NAN, NAN, NAN, NAN};
    });
    CalibrationEye* eyes[] = {&eye};
    const RunTools tools = headset.tools();
    GazeTrace trace(eyes, tools.now, tools.sleep);
    CHECK(trace.wait_until_resting(1.0));
    CHECK(trace.scatter(100.0) == doctest::Approx(0.0));
    CHECK(trace.open_lid(eye) == kOpenLid);
}

TEST_CASE("a stop ends the wait, and closing hands the traces over once") {
    Headset headset;
    ScriptedEye eye(EyeId::Left, headset, [](double t) { return smartcal::Sample{std::fmod(t * 10.0, 1.0), 0.0, 0.8, 0.5}; });
    CalibrationEye* eyes[] = {&eye};
    const RunTools tools = headset.tools();
    GazeTrace trace(eyes, tools.now, tools.sleep);
    CHECK_FALSE(trace.wait_until_resting(15.0, 0.8, [&] { return headset.now < 101.0; }));
    CHECK(headset.now < 101.1);
    CHECK_FALSE(trace.steadiest_stretch());
    const auto traces = trace.close();
    CHECK(traces.at(EyeId::Left).size() >= 100);
    CHECK_FALSE(eye.tracing);
    CHECK(trace.close().empty());
}
