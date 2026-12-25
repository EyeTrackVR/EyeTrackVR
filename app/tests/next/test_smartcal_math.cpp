#include "next/smartcal_math.hpp"

#include <cmath>
#include <fstream>

#include "core/log.hpp"
#include "doctest.h"

using namespace etvr;
using namespace etvr::smartcal;

namespace {

void check_near(double got, double want, double tolerance = 1e-9) {
    CAPTURE(got);
    CAPTURE(want);
    CHECK(std::abs(got - want) <= tolerance);
}
void check_near(cv::Point2d got, const Json& want) {
    check_near(got.x, want[0]);
    check_near(got.y, want[1]);
}

const std::string kLine =
    "[INFO] Gaze range: centre=(0, 0) m (0° elev)  ±1.73205 m (±30°) x +0.803848/-2.5173 m (15°..-40° elev)  coverage=0.7  "
    "cap=30° lat/15° up/40° down  lens-polygons=yes  ellipse-scale=1";

}  // namespace

TEST_CASE("the mapping, its checks and its clamp give Python's numbers") {
    std::ifstream file(ETVR_FIXTURES "/next/smartcal_math.json");
    REQUIRE(file);
    const Json golden = Json::parse(file);
    Settings settings;
    const Json& s = golden["settings"];
    settings.gui_gaze_yaw_max_deg = s["gui_gaze_yaw_max_deg"];
    settings.gui_gaze_pitch_up_deg = s["gui_gaze_pitch_up_deg"];
    settings.gui_gaze_pitch_down_deg = s["gui_gaze_pitch_down_deg"];
    settings.gui_model_variant = "BSB";
    settings.gui_model_size = "LARGE";
    std::vector<cv::Point2d> raw;
    for (const Json& r : golden["raw"]) raw.emplace_back(r[0], r[1]);

    for (size_t i = 0; i < raw.size(); ++i) check_near(current_gaze_tangents(std::nullopt, raw[i], settings), golden["uncalibrated"][i]);
    for (const Json& want : golden["cases"]) {
        const Transform t{want["w"], want["b"], want["warp"].is_null() ? "" : want["warp"].get<std::string>()};
        CAPTURE(want.dump());
        for (size_t i = 0; i < raw.size(); ++i) {
            check_near(current_gaze_tangents(t, raw[i], settings), want["tangents"][i]);
            check_near(gaze(t, raw[i], settings), want["gaze"][i]);
        }
        CHECK(transform_is_sane(t) == want["sane"].get<bool>());
        const bool angle = t.warp == kSpaceAngle;
        if (angle) CHECK(curve_stays_in_bounds(t) == want["in_bounds"].get<bool>());
        const Clamped clamped = angle ? clamp_angle_transform(t) : clamp_transform(t);
        CHECK(clamped.clamped == !want["clamped"].is_null());
        if (!clamped.clamped) {
            CHECK(clamped.transform == t);
            continue;
        }
        const auto w = want["clamped"][0].get<std::vector<double>>(), b = want["clamped"][1].get<std::vector<double>>();
        REQUIRE(clamped.transform.w.size() == w.size());
        for (size_t i = 0; i < w.size(); ++i) check_near(clamped.transform.w[i], w[i]);
        for (size_t i = 0; i < b.size(); ++i) check_near(clamped.transform.b[i], b[i]);
    }
    for (const Json& want : golden["saturation"]) {
        check_near(desaturate(want[0], want[1]), want[2]);
        check_near(resaturate(want[0], want[1]), want[3]);
    }
    const auto dots = dot_tangents({25.0, 12.0, -33.0, -2.0}, default_dots());
    REQUIRE(dots.size() == golden["dots"].size());
    for (size_t i = 0; i < dots.size(); ++i) check_near(dots[i], golden["dots"][i]);
}

TEST_CASE("fits of the wrong size or without finite numbers are refused") {
    CHECK_FALSE(transform_is_sane({{0.7, 0.0, 0.0, 1.1}, {0.0, 0.0}, "angle"}));
    CHECK_FALSE(transform_is_sane({{0.7, 0.0, 0.0, 1.1, 0.0, 0.6}, {0.0}, "angle"}));
    CHECK_FALSE(transform_is_sane({{}, {}, ""}));
    CHECK_FALSE(transform_is_sane({{1.0, 0.0, 0.0, NAN}, {0.0, 0.0}, ""}));
    CHECK_FALSE(transform_is_sane({{1.0, 0.0, 0.0, 1.0, 0.0, INFINITY}, {0.0, 0.0}, "angle"}));
    CHECK_FALSE(new_fit_is_sane({{1.6 * kAngleRef, 0.0, 0.0, 1.6 * kAngleRef, 0.0, 1.6 * kAngleRef, 0.8, 0.8}, {0.0, 0.0}, "angle"}));
}

TEST_CASE("a neutral is moved to its target and both ends stay") {
    CHECK(neutral_apply(0.6, 0.6, kLidTarget) == doctest::Approx(0.75));
    CHECK(neutral_apply(0.3, 0.6, kLidTarget) == doctest::Approx(0.375));
    CHECK(neutral_apply(0.8, 0.6, kLidTarget) == doctest::Approx(0.875));
    CHECK(neutral_apply(-1.0, 0.6, kLidTarget) == 0.0);
    CHECK(neutral_apply(2.0, 0.6, kLidTarget) == 1.0);
    CHECK(neutral_apply(2.0, std::nullopt, kLidTarget) == 2.0);
    CHECK(neutral_apply(0.4, 1.0, kLidTarget) == 0.4);
}

TEST_CASE("a calibration only counts for the model it was made on") {
    std::vector<std::string> warnings;
    log::set_sink([&](log::Level, std::string_view, std::string_view message) { warnings.emplace_back(message); });
    const Transform fit{{0.7, 0.0, 0.0, 1.1, 0.0, 0.6}, {0.0, 0.01}, "angle"};
    CameraConfig camera;
    CHECK(calibration_for_model(camera, "B", EyeId::Left) == Calibration{});
    CHECK(warnings.empty());

    claim_for_model(camera, "A");
    camera.next_smartcal_lid_neutral = 0.6;
    claim_for_model(camera, "A");
    store_fit(camera, fit, "norm");
    const Calibration stored = calibration_for_model(camera, "A", EyeId::Left);
    CHECK(stored == Calibration{fit, "norm", 0.6, std::nullopt});
    CHECK(stored == stored_calibration(camera));
    CHECK(calibration_for_model(camera, "B", EyeId::Left) == Calibration{});
    CHECK(warnings.size() == 1);

    claim_for_model(camera, std::nullopt);
    CHECK(camera.next_smartcal_w);
    claim_for_model(camera, "B");
    CHECK(camera.next_smartcal_model == "B");
    CHECK(stored_calibration(camera) == Calibration{});
    clear_calibration(camera);
    CHECK_FALSE(camera.next_smartcal_model);
    log::set_sink(nullptr);
}

TEST_CASE("the dot range is read from the overlay's log") {
    const auto range = parse_overlay_gaze_range("Overlay 0.4.0\n" + kLine + "\r\n[INFO] Done\n");
    REQUIRE(range);
    CHECK(range->yaw == 30.0);
    CHECK(range->top == 15.0);
    CHECK(range->bottom == -40.0);
    CHECK(range->centre == 0.0);

    std::string narrow = kLine;
    narrow.replace(narrow.find("30°"), 2, "25.0169");
    CHECK(parse_overlay_gaze_range(kLine + "\n" + narrow)->yaw == doctest::Approx(25.0169));
    CHECK(parse_overlay_gaze_range(narrow + "\nGaze range unknown\n")->yaw == doctest::Approx(25.0169));

    std::string garbled = kLine;
    for (size_t at; (at = garbled.find("°")) != std::string::npos;) garbled.replace(at, 2, "\xC3\x82\xEF\xBF\xBD");
    CHECK(parse_overlay_gaze_range(garbled)->yaw == 30.0);

    std::string impossible = kLine;
    impossible.replace(impossible.find("30°"), 2, "300");
    for (const std::string& log : {std::string(), std::string("[INFO] Done"), impossible}) CHECK_FALSE(parse_overlay_gaze_range(log));
}
