#include "next/smartcal_fit.hpp"

#include <cmath>
#include <fstream>
#include <random>

#include "doctest.h"

using namespace etvr;
using namespace etvr::smartcal;

namespace {

void check_near(double got, double want, double tolerance = 1e-8) {
    CAPTURE(got);
    CAPTURE(want);
    CHECK(std::abs(got - want) <= tolerance);
}
void check_near(const std::vector<double>& got, const Json& want) {
    REQUIRE(got.size() == want.size());
    for (size_t i = 0; i < got.size(); ++i) check_near(got[i], want[i]);
}
void check_near(const std::vector<cv::Point2d>& got, const Json& want) {
    REQUIRE(got.size() == want.size());
    for (size_t i = 0; i < got.size(); ++i) {
        check_near(got[i].x, want[i][0]);
        check_near(got[i].y, want[i][1]);
    }
}
void check_optional(const std::optional<double>& got, const Json& want) {
    REQUIRE(got.has_value() == !want.is_null());
    if (got) check_near(*got, want.get<double>());
}
void check_dropped(const std::vector<std::pair<int, double>>& got, const Json& want) {
    REQUIRE(got.size() == want.size());
    for (size_t i = 0; i < got.size(); ++i) {
        CHECK(got[i].first == want[i][0].get<int>());
        check_near(got[i].second, want[i][1].get<double>());
    }
}

std::vector<cv::Point2d> points(const Json& json) {
    std::vector<cv::Point2d> out;
    for (const Json& p : json) out.emplace_back(p[0], p[1]);
    return out;
}
std::vector<cv::Point2d> dots() { return {default_dots().begin(), default_dots().end()}; }

EyeCapture capture_of(const Json& samples, double min_open_lid) {
    EyeCapture capture;
    capture.min_open_lid = min_open_lid;
    capture.unrested = {1, 3};
    for (const auto& [dot, list] : samples.items()) {
        for (const Json& s : list) capture.samples[std::stoi(dot)].push_back({s[0], s[1], s[2], s[3]});
    }
    return capture;
}
// Five frames on each dot, as raw reads them
template <class Raw>
EyeCapture capture_of(Raw raw) {
    EyeCapture capture;
    const auto tangents = dot_tangents({}, default_dots());
    for (size_t dot = 0; dot < tangents.size(); ++dot) {
        const cv::Point2d gaze = raw(static_cast<int>(dot), tangents[dot]);
        capture.samples[static_cast<int>(dot)].assign(5, {gaze.x, gaze.y, 0.7, 0.5});
    }
    return capture;
}

Json golden() {
    std::ifstream file(ETVR_FIXTURES "/next/smartcal_fit.json");
    REQUIRE(file);
    return Json::parse(file);
}

}  // namespace

TEST_CASE("captures are fitted with Python's numbers") {
    const Json want_all = golden();
    const auto star = points(want_all["star"]);
    for (const Json& want : want_all["cases"]) {
        CAPTURE(want["name"].get<std::string>());
        const auto layout = want["layout"] == "star" ? star : dots();
        const Json& r = want["range"];
        const auto tangents = dot_tangents({r[0], r[1], r[2], r[3]}, layout);
        const EyeCapture capture = capture_of(want["samples"], 0.3);
        Settings settings;
        settings.gui_model_variant = want["variant"];
        std::optional<Transform> current;
        if (!want["current"].is_null()) current = Transform{want["current"][0], want["current"][1], "angle"};

        if (const Json& steps = want["steps"]; !steps.is_null()) {
            const Medians medians = dot_medians(capture, static_cast<int>(layout.size()));
            const Saturation saturation = choose_saturation(medians, tangents, layout, true);
            CHECK(saturation == steps["saturation"].get<Saturation>());
            check_near(heldout_errors_deg(medians, tangents, layout, saturation), steps["heldout"]);
            const KeptDots kept = drop_inconsistent_dots(medians, tangents, layout, saturation);
            std::vector<int> ids;
            for (const auto& [dot, raw] : kept.kept) ids.push_back(dot);
            CHECK(ids == steps["kept"].get<std::vector<int>>());
            check_dropped(kept.dropped, steps["dropped"]);
        }

        const EyeFit got = fit_eye(capture, current, tangents, layout, settings);
        REQUIRE(got.fit.has_value() == !want["w"].is_null());
        if (got.fit) {
            check_near(got.fit->w, want["w"]);
            check_near(got.fit->b, want["b"]);
            CHECK(got.fit->warp == "angle");
        }
        const Json result = to_json(got.result);
        const Json& w = want["result"];
        CHECK(result.size() == w.size());
        for (const char* key : {"eye", "dots_total", "outcome", "reason", "dots_used", "unrested", "full_fit"}) {
            CAPTURE(key);
            CHECK(result[key] == w[key]);
        }
        check_dropped(got.result.dropped, w["dropped"]);
        check_optional(got.result.fit_error, w["fit_error"]);
        check_optional(got.result.heldout_mean, w["heldout_mean"]);
        check_optional(got.result.heldout_worst, w["heldout_worst"]);
        check_optional(got.result.current_mean, w["current_mean"]);

        const Neutrals neutrals = fit_neutrals(capture);
        check_optional(neutrals.lid, want["lid"]);
        check_optional(neutrals.brow, want["brow"]);
    }

    const Json& chosen = want_all["chosen"];
    Medians medians;
    for (const auto& [dot, raw] : chosen["medians"].items()) medians[std::stoi(dot)] = {raw[0], raw[1]};
    check_near(heldout_errors_deg(medians, dot_tangents({}, star), star, std::nullopt), chosen["heldout"]);
}

TEST_CASE("a dot without a gaze reading or with too few open-eyed frames is left out") {
    EyeCapture capture = capture_of([](int, cv::Point2d t) { return cv::Point2d{1.3 * t.x, 0.9 * t.y}; });
    capture.samples[9][2].x = NAN;
    capture.samples[4].back().lid = 0.1;
    capture.samples[99] = capture.samples[0];
    const Medians medians = dot_medians(capture, 18);
    CHECK(medians.size() == 16);
    CHECK_FALSE(medians.contains(9));
    CHECK_FALSE(medians.contains(4));
    const auto tangents = dot_tangents({}, default_dots());
    const EyeFit got = fit_eye(capture, std::nullopt, tangents, default_dots(), {});
    CHECK(got.result.outcome == Outcome::Applied);
    CHECK(got.result.dots_used == 16);
}

TEST_CASE("a current calibration that reads nothing does not hide the new fit") {
    const auto raw = [](int, cv::Point2d t) { return cv::Point2d{1.3 * t.x, 0.9 * t.y}; };
    const Transform broken{{NAN, 0.0, 0.0, 0.9, 0.0, 0.9}, {0.0, 0.0}, "angle"};
    const EyeFit got = fit_eye(capture_of(raw), broken, dot_tangents({}, default_dots()), default_dots(), {});
    REQUIRE(got.fit);
    CHECK_FALSE(got.result.current_mean);
    CHECK(gaze_fit_applied(std::vector{EyeResult{}, got.result}));
    CHECK_FALSE(gaze_fit_applied(std::vector{EyeResult{}}));
}

TEST_CASE("neutrals outside of what a relaxed face reads are not kept") {
    EyeCapture capture = capture_of([](int, cv::Point2d t) { return t; });
    for (auto& [dot, samples] : capture.samples) {
        for (Sample& sample : samples) sample.lid = 0.1;
    }
    const Neutrals got = fit_neutrals(capture);
    CHECK_FALSE(got.lid);
    CHECK(got.brow == 0.5);
}

namespace {

constexpr int kFeatures = 8;

// Passes of a model whose gaze slips, with features that tell by how much
struct Session {
    std::mt19937 random{11};
    std::vector<double> mix = [] {
        std::mt19937 random(12);
        std::normal_distribution<double> normal;
        std::vector<double> out(3 * 2 * kFeatures);
        for (double& v : out) v = normal(random);
        return out;
    }();
    std::vector<refinement::PassRecord> passes;
    std::vector<refinement::CaptureEvent> events;

    void look(cv::Point2d raw, int count, double start) {
        std::normal_distribution<double> normal;
        for (int i = 0; i < count; ++i) {
            const double slip = normal(random);
            const double x = std::tanh(std::atanh(raw.x) + 0.3 * slip), y = std::tanh(std::atanh(raw.y) - 0.2 * slip);
            refinement::PassRecord pass;
            pass.t = start + 0.01 * i;
            pass.vec = {0.5, 0.8, 0.0, 0.5, 0.8, 0.0, x, y, x, y, x, y};
            pass.feat.create(2, kFeatures, CV_32F);
            for (int k = 0; k < 2 * kFeatures; ++k) {
                pass.feat.ptr<float>()[k] =
                    static_cast<float>(raw.x * mix[k] + raw.y * mix[2 * kFeatures + k] + slip * mix[4 * kFeatures + k]);
            }
            passes.push_back(std::move(pass));
        }
    }
};

}  // namespace

TEST_CASE("the gaze refinement is fitted against the mapping of the run") {
    const std::vector<cv::Point2d> layout = {{0, 0},     {-0.5, 0},    {0.5, 0},    {0, 0.5},   {0, -0.5},
                                             {0.5, 0.5}, {-0.5, -0.5}, {0.5, -0.5}, {-0.5, 0.5}};
    const Transform fit{{0.8, 0.0, 0.0, 0.5, 0.0, 0.5}, {0.02, -0.01}, "angle"};
    const auto raw_for = [&](cv::Point2d tangents) { return cv::Point2d{(tangents.x - 0.02) / 0.8, (tangents.y + 0.01) / 0.5}; };
    Session session;
    const auto tangents = dot_tangents({}, layout);
    for (size_t dot = 0; dot < tangents.size(); ++dot) {
        const double start = 10.0 * static_cast<double>(dot);
        session.look(raw_for(tangents[dot]), 8, start);
        session.events.push_back({start - 0.001, "capture", static_cast<int>(dot)});
        session.events.push_back({start + 1.0, "captured", static_cast<int>(dot)});
    }
    const NextRefinement model("m.onnx", kFeatures);
    const std::vector<FittedEye> eyes = {{EyeId::Left, fit}, {EyeId::Right, fit}};
    Settings settings;
    const auto fitted = [&](std::span<const FittedEye> of) {
        return fit_session_gaze_refinement(model, of, settings, session.passes, session.events, {}, layout);
    };

    const auto state = fitted(eyes);
    REQUIRE(state);
    CHECK(state->slots[0]);
    const cv::Point2d target{0.15, -0.12};
    Session check;
    check.look(raw_for(target), 30, 0.0);
    double before = 0.0, after = 0.0;
    for (const auto& pass : check.passes) {
        const auto off = [&](const std::vector<double>& vec) {
            const cv::Point2d error = apply(fit, {vec[6], vec[7]}) - target;
            return std::abs(error.x) + std::abs(error.y);
        };
        before += off(pass.vec);
        after += off(state->apply(pass.vec, pass.feat, pass.valid));
    }
    CHECK(after < 0.5 * before);

    // In the per-eye modes only the dominant eye's gaze and mapping count
    settings.gui_NEXT_gaze_mode = "dominant";
    settings.gui_NEXT_dominant_eye = "right";
    const auto right = fitted(eyes);
    REQUIRE(right);
    CHECK(right->slots[2]);
    CHECK_FALSE(right->slots[0]);
    CHECK_FALSE(right->slots[1]);
    CHECK_FALSE(fitted(std::vector<FittedEye>{{EyeId::Left, fit}, {EyeId::Right, std::nullopt}}));
}
