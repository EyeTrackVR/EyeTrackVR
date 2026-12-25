#include "calibration/gaze_range_check.hpp"

#include "calibration/next_smartcal.hpp"
#include "doctest.h"
#include "overlay_golden.hpp"
#include "run_env.hpp"
#include "scripted_overlay.hpp"

using namespace etvr;
using namespace etvr::test;
using Strings = std::vector<std::string>;

namespace {

smartcal::OverlayGazeRange range_of(const Json& values) { return {values[0], values[1], values[2], values[3]}; }

std::vector<TraceFrame> frames_of(const Json& eye) {
    std::vector<TraceFrame> frames;
    for (const Json& f : eye) frames.push_back({0.0, {f[0], f[1], f[2], 0.5}});
    return frames;
}

// Looks at the dot shown last, through a fit that hands the raw gaze on as tangents. off: how far beside it in y
ScriptedEye::Gaze follows(const Headset& headset, double off = 0.0) {
    return [&headset, off](double) {
        const cv::Point2d dot = headset.looks.empty() ? cv::Point2d() : headset.looks.back();
        const auto tangents = smartcal::dot_tangents({40.0, 15.0, -40.0, 0.0}, std::span(&dot, 1)).front();
        return smartcal::Sample{tangents.x, tangents.y + off, 0.8, 0.5};
    };
}
const smartcal::Transform kIdentity{{1.0, 0.0, 0.0, 1.0, 0.0, 1.0}, {0.0, 0.0}, "angle"};

}  // namespace

TEST_CASE("the dots and the overlay's flags are Python's") {
    const Json& golden = overlay_golden()["range_check"];
    const auto points = range_check::check_points();
    REQUIRE(points.size() == golden["points"].size());
    for (size_t i = 0; i < points.size(); ++i) {
        const Json& expected = golden["points"][i];
        CHECK(points[i].ray == expected[0].get<std::string>());
        CHECK(points[i].level == expected[1].get<double>());
        CHECK(points[i].dot == cv::Point2d(expected[2], expected[3]));
    }
    CHECK(range_check::overlay_range_args() == golden["args"].get<Strings>());
}

TEST_CASE("recorded gaze scores and reads as in Python") {
    const Json& golden = overlay_golden()["range_check"];
    const Settings settings = golden_settings();
    const auto points = range_check::check_points();
    for (const Json& expected : golden["cases"]) {
        const Json& fit = expected["fit"];
        const smartcal::Transform fitted{fit["w"].get<std::vector<double>>(), fit["b"].get<std::vector<double>>(), fit["warp"]};
        std::map<int, std::vector<std::vector<range_check::GazeSample>>> samples;
        for (const auto& [dot, eyes] : expected["frames"].items()) {
            samples[std::stoi(dot)] = {range_check::gaze_samples(frames_of(eyes[0]), fitted, 0.3, settings),
                                       range_check::gaze_samples(frames_of(eyes[1]), std::nullopt, 0.3, settings)};
        }
        const auto result = range_check::score(points, samples, range_of(expected["range"]), settings);
        CHECK(result.tracked == expected["tracked"].get<bool>());
        CHECK(result.max.error == doctest::Approx(expected["max"][0].get<double>()).epsilon(1e-9));
        CHECK(result.max.jitter == doctest::Approx(expected["max"][1].get<double>()).epsilon(1e-9));
        REQUIRE(result.rays.size() == expected["rays"].size());
        for (size_t r = 0; r < result.rays.size(); ++r) {
            const auto& ray = result.rays[r];
            const Json& wanted = expected["rays"][r];
            CHECK(ray.name == wanted[0].get<std::string>());
            CHECK(ray.verified_deg == doctest::Approx(wanted[1].get<double>()).epsilon(1e-9));
            CHECK(ray.shown_deg == doctest::Approx(wanted[2].get<double>()).epsilon(1e-9));
            REQUIRE(ray.points.size() == wanted[3].size());
            for (size_t p = 0; p < ray.points.size(); ++p) {
                const Json& point = wanted[3][p];
                CHECK(ray.points[p].score.has_value() == !point[2].is_null());
                if (!ray.points[p].score || point[2].is_null()) continue;
                CHECK(ray.points[p].score->error == doctest::Approx(point[2].get<double>()).epsilon(1e-8));
                CHECK(ray.points[p].score->jitter == doctest::Approx(point[3].get<double>()).epsilon(1e-8));
            }
        }
        for (const auto& [language, reports] : expected["reports"].items()) {
            i18n::init(language);
            CHECK(range_check::headset_report(result) == reports[0].get<std::string>());
            CHECK(range_check::log_report(result) == reports[1].get<std::string>());
        }
    }
    i18n::init("en");
    CHECK(range_check::headset_report(std::nullopt) == "The check stopped before it finished.");
    CHECK(range_check::log_report(std::nullopt, true) ==
          "The check could not be scored: the overlay did not report where it showed the dots.");
}

TEST_CASE("a gaze that is not a number misses its dot, as in Python") {
    const std::vector<range_check::GazeSample> samples(5, {{std::numeric_limits<double>::quiet_NaN(), 0.0}, true});
    const auto score = range_check::score_point(samples, {0.0, 0.0});
    REQUIRE(score);
    CHECK(score->error == doctest::Approx(180.0));
    CHECK(score->jitter == 0.0);
}

TEST_CASE("only eyes with a gaze fit are scored, in the per-eye modes the dominant one") {
    Headset headset;
    ScriptedEye left(EyeId::Left, headset), right(EyeId::Right, headset), raw(EyeId::Right, headset);
    left.set_gaze_fit(kIdentity);
    right.set_gaze_fit(kIdentity);
    using Eyes = std::vector<CalibrationEye*>;
    Settings settings;
    CHECK(range_check::scored_eyes(Eyes{&left, &right}, settings) == Eyes{&left, &right});
    CHECK(range_check::scored_eyes(Eyes{&left, &raw}, settings) == Eyes{&left});
    CHECK(range_check::scored_eyes(Eyes{&raw}, settings) == Eyes{&raw});
    settings.gui_NEXT_gaze_mode = "independent";
    settings.gui_NEXT_dominant_eye = "right";
    CHECK(range_check::scored_eyes(Eyes{&left, &right}, settings) == Eyes{&right});
    CHECK(range_check::scored_eyes(Eyes{&left, &raw}, settings) == Eyes{&left});
}

TEST_CASE("the check runs in the headset and reports there") {
    RunEnv env;
    Headset headset;
    ScriptedEye eye(EyeId::Left, headset, follows(headset));
    eye.set_gaze_fit(kIdentity);
    CalibrationEye* eyes[] = {&eye};
    RunTools tools = headset.tools();
    tools.keep_going = [] { return true; };
    double result_shown = 0.0;
    headset.on_command = [&](const std::string& command) {
        if (command.rfind("50 Gaze range check|", 0) == 0) result_shown = headset.now;
    };
    gaze_range_check_overlay(eyes, env.config.get()->settings, true, tools);

    Strings expected{"110", "111 0.0000 0.0000", "98"};
    for (const auto& point : range_check::check_points()) {
        expected.push_back(fmt::format("111 {:.4f} {:.4f}", static_cast<float>(point.dot.x), static_cast<float>(point.dot.y)));
    }
    expected.push_back("119");
    const Strings& commands = headset.commands;
    REQUIRE(commands.size() == expected.size() + 3);
    CHECK(commands.front().rfind("50 Look at the dot|", 0) == 0);
    CHECK(Strings(commands.begin() + 1, commands.end() - 2) == expected);
    CHECK(commands[commands.size() - 2] ==
          "50 Gaze range check|Gaze stays within 2.0\xC2\xB0 of the dot out to:|up 15\xC2\xB0 of 15\xC2\xB0, down 40\xC2\xB0 of "
          "40\xC2\xB0, left 40\xC2\xB0 of 40\xC2\xB0, right 40\xC2\xB0 of 40\xC2\xB0|up left 32\xC2\xB0 of 32\xC2\xB0, up right "
          "32\xC2\xB0 of 32\xC2\xB0, down left 40\xC2\xB0 of 40\xC2\xB0, down right 40\xC2\xB0 of 40\xC2\xB0");
    CHECK(commands.back() == "200");
    CHECK(headset.now - result_shown == doctest::Approx(range_check::kSummaryS).epsilon(0.02));
    CHECK(headset.finished == 1);
    CHECK_FALSE(eye.tracing);
    CHECK(env.notices().empty());
}

TEST_CASE("the check says so when the overlay did not log its range") {
    RunEnv env;
    Headset headset;
    headset.log = "nothing about it";
    ScriptedEye eye(EyeId::Left, headset, follows(headset));
    CalibrationEye* eyes[] = {&eye};
    RunTools tools = headset.tools();
    tools.keep_going = [] { return true; };
    gaze_range_check_overlay(eyes, env.config.get()->settings, true, tools);
    REQUIRE(headset.commands.size() > 2);
    CHECK(headset.commands[headset.commands.size() - 2].rfind("50 The check could not be scored", 0) == 0);
}

TEST_CASE("a stop ends the check and closes the overlay") {
    RunEnv env;
    Headset headset;
    ScriptedEye eye(EyeId::Left, headset, follows(headset));
    CalibrationEye* eyes[] = {&eye};
    bool going = true;
    RunTools tools = headset.tools();
    tools.keep_going = [&] { return going; };
    int dots = 0;
    SUBCASE("while the dots are shown") {
        headset.on_command = [&](const std::string& command) {
            if (command.rfind("111", 0) == 0 && ++dots == 4) going = false;
        };
        gaze_range_check_overlay(eyes, env.config.get()->settings, true, tools);
        CHECK(dots == 4);
    }
    SUBCASE("while the result is shown") {
        double shown = 0.0;
        headset.on_command = [&](const std::string& command) {
            if (command.rfind("50 Gaze range check|", 0) != 0) return;
            going = false;
            shown = headset.now;
        };
        gaze_range_check_overlay(eyes, env.config.get()->settings, true, tools);
        CHECK(headset.now - shown < 0.5);
        CHECK(shown > 0.0);
    }
    CHECK(headset.commands.back() == "200");
    CHECK(headset.finished == 1);
    CHECK_FALSE(eye.tracing);
    CHECK(env.notices().empty());
}
