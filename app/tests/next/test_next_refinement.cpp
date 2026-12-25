#include "next/next_refinement.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>

#include "core/log.hpp"
#include "doctest.h"

using namespace etvr;
using namespace etvr::refinement;

namespace {

Json golden() {
    std::ifstream file(ETVR_FIXTURES "/next/refinement.json");
    REQUIRE(file);
    return Json::parse(file);
}

constexpr int kDim = 40, kChannels = 24, kHeight = 6, kWidth = 5;
constexpr std::array<int, 3> kTapShape = {kChannels, kHeight, kWidth};
const std::vector<cv::Point2d> kDots = {{0, 0},        {-0.475, 0}, {-0.35, 0.35},  {0, 0.475},  {0.35, 0.35}, {0.475, 0},
                                        {0.35, -0.35}, {0, -0.475}, {-0.35, -0.35}, {-0.95, 0},  {0, 0.95},    {0.95, 0},
                                        {0, -0.95},    {-0.4, 0.9}, {0.4, 0.9},     {0.4, -0.9}, {-0.4, -0.9}};

// The same inputs as tests/golden/next_refinement_golden.py
class Draw {
public:
    explicit Draw(uint64_t seed) : state_(seed) {}
    double uniform() {
        uint64_t x = state_ += 0x9E3779B97F4A7C15;
        x = (x ^ x >> 30) * 0xBF58476D1CE4E5B9;
        x = (x ^ x >> 27) * 0x94D049BB133111EB;
        x ^= x >> 31;
        return static_cast<double>(x >> 11) * 0x1p-53;
    }
    double noise() {
        const double a = uniform(), b = uniform(), c = uniform(), d = uniform();
        return a + b + c + d - 2.0;
    }
    std::vector<double> noise(size_t n) {
        std::vector<double> out(n);
        for (double& v : out) v = noise();
        return out;
    }

private:
    uint64_t state_;
};

struct Frame {
    cv::Point2d target, z;
    cv::Mat feat;  // 2 x kDim
    cv::Mat tap;   // 2 x kTapShape
};

std::vector<Frame> capture(Draw& draw, const std::vector<cv::Point2d>& dots, int per) {
    Draw mix(77);
    const auto proj = mix.noise(3 * 2 * kDim), chan = mix.noise(3 * kChannels);
    std::vector<Frame> out;
    for (const cv::Point2d dot : dots) {
        for (int i = 0; i < per; ++i) {
            const double tx = dot.x + 0.03 * draw.noise();
            const double ty = dot.y + 0.03 * draw.noise();
            const double lid = draw.uniform(), slip = draw.noise();
            Frame f{dot, {tx * (1 + 0.3 * ty) + 0.1 * slip, ty + 0.3 * tx * tx - 0.6 * lid - 0.05 * slip}, {}, {}};
            f.feat.create(2, kDim, CV_32F);
            for (int k = 0; k < 2 * kDim; ++k) {
                f.feat.ptr<float>()[k] =
                    static_cast<float>(tx * proj[k] + ty * proj[2 * kDim + k] + slip * proj[4 * kDim + k] + draw.noise());
            }
            f.tap.create(std::vector<int>{2, kChannels, kHeight, kWidth}, CV_32F);
            const double px = (tx + 1.1) / 2.2 * (kWidth - 1), py = (1.1 - ty) / 2.2 * (kHeight - 1);
            float* to = f.tap.ptr<float>();
            for (int eye = 0; eye < 2; ++eye) {
                for (int c = 0; c < kChannels; ++c) {
                    for (int y = 0; y < kHeight; ++y) {
                        for (int x = 0; x < kWidth; ++x) {
                            const double blob = std::exp(-((x - px) * (x - px) + (y - py) * (y - py)) / 1.5);
                            const double band = 1 / (1 + std::exp((y - lid * (kHeight - 1)) * 2.0));
                            *to++ = static_cast<float>(chan[3 * c] * blob + chan[3 * c + 1] * band + 0.3 * chan[3 * c + 2] +
                                                       0.1 * draw.noise());
                        }
                    }
                }
            }
            out.push_back(std::move(f));
        }
    }
    return out;
}

std::vector<double> vec_of(cv::Point2d z, double lid_right = 0.8) {
    const double x = std::tanh(z.x), y = std::tanh(z.y);
    return {0.5, 0.8, 0.0, 0.5, lid_right, 0.0, x, y, x, y, x, y};
}

PassRecord record(const Frame& f, double lid_right = 0.8, EyesValid valid = {}) {
    PassRecord out;
    out.vec = vec_of(f.z, lid_right);
    out.feat = f.feat;
    out.valid = valid;
    f.tap.convertTo(out.tap, CV_16F);
    return out;
}

void set_row(cv::Mat& m, int row, std::array<double, 2> values) { std::copy(values.begin(), values.end(), m.ptr<double>(row)); }

void check_near(double got, double want, double tolerance) {
    CAPTURE(got);
    CAPTURE(want);
    CHECK(std::abs(got - want) <= tolerance);
}

// The held-out errors of L3 come from 150 float32 training steps, so rounding shows there
void check_report(const FitReport& got, const Json& want) {
    CHECK(got.kind == want["kind"].get<std::string>());
    CHECK(got.frames == want["frames"].get<int>());
    CHECK(got.targets == want["targets"].get<int>());
    check_near(got.loto_none, want["loto_none"], 1e-12);
    check_near(got.loto_l1.value(), want["loto_l1"], 1e-9);
    check_near(got.alpha.value(), want["alpha"], 1e-9);
    CHECK(got.cv_l3.has_value() == !want["cv_l3"].is_null());
    if (!got.cv_l3) return;
    check_near(got.cv_base.value(), want["cv_base"], 1e-9);
    check_near(*got.cv_l3, want["cv_l3"], 1e-4);
}

// Frames between the dots and far past them, with both eyes, one eye, and without the spatial features
void check_refined(const GazeRefinement& state, const Json& want, double tolerance) {
    Draw draw(3);
    size_t row = 0;
    for (const Frame& f : capture(draw, {{0.2, 0.2}, {-0.6, -0.2}, {0.6, 0.5}, {1.6, -1.4}}, 3)) {
        for (const auto& [valid, with_tap] : {std::pair(EyesValid{true, true}, true), std::pair(EyesValid{true, false}, true),
                                              std::pair(EyesValid{false, true}, true), std::pair(EyesValid{true, true}, false)}) {
            const auto got = state.apply(vec_of(f.z), f.feat, valid, with_tap ? f.tap : cv::Mat());
            for (size_t i = 0; i < 6; ++i) check_near(got[6 + i], want[row][i], tolerance);
            ++row;
        }
    }
    CHECK(row == want.size());
}

// Shifts the gaze of a slot by a step in z
ResidualAdapter offset(double dx, double dy, int dim) {
    ResidualAdapter out;
    out.b = {dx, dy};
    out.U = cv::Mat::zeros(dim, 2, CV_64F);
    out.mu = cv::Mat::zeros(1, dim, CV_64F);
    out.sd = cv::Mat::ones(1, dim, CV_64F);
    return out;
}

NextRefinement::GazeState gaze_state(const char* model, double dx, double dy, int dim) {
    GazeRefinement state;
    state.model = model_key(model);
    state.feat_dim = dim;
    state.slots[0] = offset(dx, dy, 2 * dim);
    return std::make_shared<const GazeRefinement>(std::move(state));
}

NextOutputs outputs(int dim) {
    NextOutputs out;
    out.values = {0.5f, 0.7f, 0.0f, 0.5f, 0.7f, 0.0f, 0.25f, -0.4f, 0.2f, -0.3f, 0.3f, -0.5f};
    out.feat = cv::Mat::ones(2, dim, CV_32F);
    return out;
}

}  // namespace

TEST_CASE("a gaze refinement saved by the Python app gives the same gaze and is written back byte for byte") {
    const Json want = golden()["gaze"];
    const std::string payload = want["payload"];
    const GazeRefinement state = GazeRefinement::from_payload(payload);
    CHECK(state.model == model_key("NEXT_TEST.onnx"));
    CHECK(state.feat_dim == kDim);
    CHECK(state.tap_shape == kTapShape);
    check_refined(state, want["refined"], 1e-6);
    CHECK(state.to_payload() == payload);
}

TEST_CASE("the gaze fit finds what the Python app finds") {
    const Json want = golden()["gaze"];
    constexpr int kPer = 12;
    std::map<int, std::vector<PassRecord>> frames;
    std::map<int, cv::Point2d> targets;
    Draw draw(57);
    int i = 0;
    for (const Frame& f : capture(draw, kDots, kPer)) {
        // Some frames that must not count: an eye closed or absent
        frames[i / kPer].push_back(record(f, i % kPer == 3 ? 0.1 : 0.8, {i % kPer != 6, true}));
        ++i;
    }
    for (int dot = 0; dot < static_cast<int>(kDots.size()); ++dot) {
        if (dot != 7) targets[dot] = {std::tanh(kDots[dot].x), std::tanh(kDots[dot].y)};
    }
    Draw again(2);
    for (const Frame& f : capture(again, {kDots[0]}, 8)) frames[20].push_back(record(f));
    targets[20] = targets[0];

    const GazeFit fit = fit_gaze_refinement(frames, targets, kGazeSlots, "NEXT_TEST.onnx", kDim, kTapShape);
    REQUIRE(fit.refinement);
    for (const GazeSlot slot : kGazeSlots) check_report(fit.reports.at(slot), want["reports"][std::string(slot_name(slot))]);
    // Python takes the channel mixes from a float32 covariance, whose rounding alone moves the gaze by 1e-3
    check_refined(*fit.refinement, want["refined"], 3e-3);
}

TEST_CASE("the ridge fit matches Python with fewer and with more frames than features, and drops what does not help") {
    const Json cases = golden()["l1"];
    for (const Json& want : cases) {
        const int per = want["per"], dim = want["dim"];
        Draw draw(10 + per);
        const auto rows = capture(draw, kDots, per);
        const int n = static_cast<int>(rows.size());
        cv::Mat z(n, 2, CV_64F), target(n, 2, CV_64F), features(n, dim, CV_64F);
        std::vector<int> groups;
        Draw z_noise(5), feature_noise(6);
        for (int i = 0; i < n; ++i) {
            groups.push_back(i / per);
            set_row(target, i, {rows[i].target.x, rows[i].target.y});
            set_row(z, i, {rows[i].z.x, rows[i].z.y});
            if (!want["signal"]) set_row(z, i, {rows[i].target.x + 0.03 * z_noise.noise(), rows[i].target.y + 0.03 * z_noise.noise()});
            for (int k = 0; k < dim; ++k) features.at<double>(i, k) = want["signal"] ? rows[i].feat.ptr<float>()[k] : feature_noise.noise();
        }
        const SlotFit fit = fit_gaze_slot(z, target, groups, features);
        check_report(fit.report, want["report"]);
        CHECK_FALSE(fit.l3);
        CHECK(fit.l1.has_value() == !want["deltas"].is_null());
        if (!fit.l1) continue;
        size_t row = 0;
        for (const int i : {0, n / 2, n - 1}) {
            std::vector<double> f(features.ptr<double>(i), features.ptr<double>(i) + dim);
            for (double& v : f) v *= 2.0;
            const auto got = fit.l1->delta({1.5 * z.at<double>(i, 0), 1.5 * z.at<double>(i, 1)}, f);
            REQUIRE(got);
            for (int c = 0; c < 2; ++c) check_near((*got)[c], want["deltas"][row][c], 1e-9);
            ++row;
        }
    }
}

TEST_CASE("a frame that is not finite does not spoil the fit, and too few dots give none") {
    Draw draw(1);
    const auto rows = capture(draw, kDots, 4);
    const auto fit = [&](int first, int n) {
        cv::Mat z(n, 2, CV_64F), target(n, 2, CV_64F), features(n, 2 * kDim, CV_64F);
        std::vector<int> groups;
        for (int i = 0; i < n; ++i) {
            const Frame& f = rows[std::max(first + i, 0)];
            groups.push_back(first + i < 0 ? 0 : (first + i) / 4);
            set_row(target, i, {f.target.x, f.target.y});
            set_row(z, i, {first + i < 0 ? NAN : f.z.x, f.z.y});
            for (int k = 0; k < 2 * kDim; ++k) features.at<double>(i, k) = f.feat.ptr<float>()[k];
        }
        return fit_gaze_slot(z, target, groups, features).report;
    };
    const FitReport clean = fit(0, 68), spoiled = fit(-3, 71);
    CHECK(clean.kind == "l1");
    CHECK(spoiled.frames == 68);
    CHECK(spoiled.loto_l1 == clean.loto_l1);
    const FitReport few = fit(0, 16);
    CHECK(few.kind == "none");
    CHECK(few.targets == 4);
    CHECK_FALSE(few.loto_l1);
}

TEST_CASE("the expression refinement is fitted, stored and applied as in Python") {
    const Json want = golden()["expression"];
    Draw draw(4);
    StepFrames steps;
    for (const std::string step : {kStepNeutral, kStepClosed, kStepPupilBright, kStepPupilDim}) {
        for (int i = 0; i < 24; ++i) {
            const auto n = draw.noise(8);
            const double x = step == kStepNeutral ? 0.3 * n[0] : 0.0, y = step == kStepNeutral ? 0.3 * n[1] : 0.0;
            const bool closed = step == kStepClosed || i % 6 == 5;
            const double left = closed ? 0.06 : 0.62 + 0.1 * std::min(y, 0.0), right = closed ? 0.5 : 0.7 - 0.05 * x;
            const double pupil = step == kStepPupilBright ? 0.3 : step == kStepPupilDim ? 0.62 : 0.5;
            PassRecord frame;
            frame.vec = {0.42 + 0.02 * n[2], left + 0.02 * n[3], 0.1, 0.58 + 0.02 * n[4], right + 0.02 * n[5], 0.2, x, y};
            frame.valid = {i != 7, true};
            frame.pupil = {pupil + 0.02 * n[6], pupil + 0.02 * n[7]};
            steps[step].push_back(std::move(frame));
        }
    }
    const auto fitted = fit_expression_refinement(steps, "NEXT_TEST.onnx", kDim);
    REQUIRE(fitted);
    const Json a = fitted->to_json().flatten(), b = want["state"].flatten();
    REQUIRE(a.size() == b.size());
    for (const auto& [key, value] : b.items()) {
        CAPTURE(key);
        if (value.is_number_float()) {
            check_near(a.at(key), value, 1e-10);
        } else {
            CHECK(a.at(key) == value);
        }
    }

    const ExpressionRefinement loaded = ExpressionRefinement::from_json(want["state"]);
    size_t row = 0;
    for (const auto& eye : {loaded.left, loaded.right}) {
        REQUIRE(eye);
        for (const auto& [brow, lid, x, y] : {std::array{0.42, 0.62, 0.0, 0.0}, std::array{0.0, 0.05, 0.1, -0.3},
                                              std::array{0.9, 0.95, -2.0, 1.0}, std::array{0.6, 0.4, 0.2, 0.2}}) {
            const Expression out = eye->apply({brow, lid, 0.1}, {x, y});
            const double got[] = {out.brow,
                                  out.lid,
                                  out.squeeze,
                                  eye->apply_pupil(0.2, true, lid),
                                  eye->apply_pupil(0.45, true, lid),
                                  eye->apply_pupil(0.7, true, lid)};
            for (size_t i = 0; i < 6; ++i) check_near(got[i], want["applied"][row][i], 1e-12);
            ++row;
        }
        CHECK(eye->apply_pupil(0.1, false, 0.8) == 0.1);
        CHECK(eye->apply({0.4, 0.6, 0.0}, {NAN, NAN}).lid == eye->apply({0.4, 0.6, 0.0}, {0.0, 0.0}).lid);
    }
    StepFrames blinks = steps;
    blinks[kStepNeutral].resize(9);
    CHECK_FALSE(fit_expression_refinement(blinks, "NEXT_TEST.onnx", kDim));
}

TEST_CASE("process corrects the model's outputs in place and records them as they were") {
    constexpr int kD = 8;
    NextRefinement live("m.onnx", kD, std::array{2, 3, 3});
    live.set_gaze(gaze_state("m.onnx", 0.1, 0.2, kD));
    ExpressionRefinement expression;
    expression.model = "m.onnx";
    expression.left = EyeExpressionRefinement{LidSurface{{0.7}, 0.1, std::nullopt}, 0.4, std::array{0.3, 0.6}};
    live.set_expression(std::make_shared<const ExpressionRefinement>(expression));
    CHECK(live.expression_active(EyeId::Left));
    CHECK_FALSE(live.expression_active(EyeId::Right));

    const NextOutputs raw = outputs(kD);
    NextOutputs out = raw;
    out.pupil = {0.3f, 0.3f};
    out.tap = cv::Mat(std::vector<int>{2, 2, 3, 3}, CV_32F, cv::Scalar(0.5));
    live.start_recording();
    live.process(out, -1.0, {}, 12.5);
    // The model's y points down, the refinement's up
    check_near(out.values[6], std::tanh(std::atanh(0.25) + 0.1), 1e-6);
    check_near(out.values[7], -std::tanh(std::atanh(0.4) + 0.2), 1e-6);
    CHECK(out.values[8] == raw.values[8]);
    check_near(out.values[1], kLidNeutral, 1e-6);
    check_near(out.values[0], kBrowNeutral + 0.5 * (0.5 - 0.4) / 0.6, 1e-6);
    CHECK(out.values[4] == raw.values[4]);
    check_near(out.pupil->at(0), kPupilBrightTarget, 1e-6);
    CHECK(out.pupil->at(1) == 0.3f);

    const auto recorded = live.stop_recording();
    REQUIRE(recorded.size() == 1);
    CHECK(recorded[0].t == 12.5);
    check_near(recorded[0].vec[7], 0.4, 1e-6);
    CHECK(recorded[0].lid(EyeId::Left) == doctest::Approx(0.7));
    CHECK(recorded[0].tap.type() == CV_16F);
    CHECK(recorded[0].tap.size[2] == 3);

    live.suspend_gaze(true);
    live.suspend_expression(true);
    CHECK_FALSE(live.expression_active(EyeId::Left));
    out = raw;
    live.process(out, -1.0, {}, 13.0);
    CHECK(out.values == raw.values);
    CHECK(live.stop_recording().empty());
}

TEST_CASE("an absent eye gives the fused gaze to the correction of the eye that is there") {
    GazeRefinement state;
    state.slots = {offset(0.3, 0.0, 8), offset(0.0, 0.2, 4), offset(5.0, 0.0, 4)};
    const cv::Mat feat = cv::Mat::zeros(2, 4, CV_32F);
    const std::vector<double> vec(12, 0.0);
    const auto left = state.apply(vec, feat, {true, false});
    CHECK(left[6] == 0.0);
    CHECK(left[7] == doctest::Approx(std::tanh(0.2)));
    CHECK(left[9] == left[7]);
    CHECK(left[10] == 0.0);
    CHECK(state.apply(vec, feat, {false, true})[6] == doctest::Approx(std::tanh(kMaxGazeDz)));
    CHECK(state.apply(vec, feat, {false, false}) == vec);
    CHECK(state.apply(vec, {}, {}) == vec);
}

TEST_CASE("stored refinements are taken over once, and unusable or foreign ones are off") {
    std::vector<std::string> lines;
    log::set_sink([&](log::Level, std::string_view, std::string_view message) { lines.emplace_back(message); });
    const std::string payload = golden()["old_payload"];
    NextRefinement live("NEXT_TEST.onnx", 4);
    Settings settings;
    settings.next_refine_gaze = payload;
    settings.next_refine_expression = Json{{"format", 1}, {"model", "NEXT_TEST.onnx"}};
    live.sync(settings);
    live.sync(settings);
    CHECK(lines.size() == 1);  // the old expression format
    CHECK_FALSE(live.expression());
    const auto state = live.gaze();
    REQUIRE(state);
    CHECK(live.matches(*state));
    // Without held ranges, as it was fitted
    const auto& adapter = state->slots[0];
    REQUIRE(adapter);
    CHECK_FALSE(adapter->x_range);
    const auto step = adapter->delta({1.0, 0.0}, std::vector<double>(8, 0.0));
    check_near((*step)[0], -0.4, 1e-6);
    check_near((*step)[1], -0.2, 1e-6);
    CHECK_FALSE(GazeRefinement::from_payload(state->to_payload()).slots[0]->f_range);

    NextRefinement other("NEXT_OTHER.onnx", 4);
    other.sync(settings);
    CHECK(other.gaze());
    NextOutputs out = outputs(4);
    other.process(out, -1.0, {}, 0.0);
    CHECK(out.values == outputs(4).values);
    CHECK_FALSE(other.matches(*other.gaze()));
    CHECK(lines.size() == 3);  // the mismatch once, the format again

    settings.next_refine_gaze->at(40) ^= 1;
    live.sync(settings);
    CHECK_FALSE(live.gaze());
    for (const std::string& bad :
         {settings.next_refine_gaze.value(), payload.substr(4), payload + "=", std::string("TlhS"), std::string()}) {
        CHECK_THROWS_AS(GazeRefinement::from_payload(bad), std::runtime_error);
    }
    log::set_sink(nullptr);
}

TEST_CASE("a mapping is inverted where it can be") {
    const auto mapping = [](cv::Point2d p) { return cv::Point2d(0.8 * p.x + 0.1 * p.y, 0.5 * std::sinh(p.y)); };
    const auto found = invert_mapping(mapping, mapping({0.3, -0.6}), {0.0, 0.0});
    REQUIRE(found);
    check_near(found->x, 0.3, 1e-4);
    check_near(found->y, -0.6, 1e-4);
    CHECK_FALSE(invert_mapping(mapping, {5.0, 0.0}, {0.0, 0.0}));
    CHECK_FALSE(invert_mapping([](cv::Point2d) { return cv::Point2d(NAN, 0.0); }, {0.0, 0.0}, {0.0, 0.0}));
}

TEST_CASE("capture windows pair up by dot") {
    const std::vector<CaptureEvent> events = {{0.0, "ready", true}, {1.0, "capture", 0},  {1.5, "captured", 0}, {2.0, "capture", 1},
                                              {3.0, "capture", 0},  {3.5, "captured", 0}, {4.0, "captured", 2}, {5.0, "end", nullptr}};
    const auto windows = capture_windows(events);
    REQUIRE(windows.size() == 1);
    CHECK(windows.at(0) == std::vector<std::pair<double, double>>{{1.0, 1.5}, {3.0, 3.5}});
}

TEST_CASE("the guided run prompts, settles, captures and collects the frames of each step") {
    using Kind = CaptureAction::Kind;
    CHECK(expression_steps().size() == 6);
    CHECK(expression_steps(true).back().name == kStepPupilDim);
    ExpressionCaptureController run({{"a", "text.a", {0.5, 0.0}, 1.0, 2.0}, {"b", "text.b", {}, 0.0, 0.0}});
    auto actions = run.tick(10.0);
    REQUIRE(actions.size() == 2);
    CHECK(actions[0].value == "text.a");
    CHECK(actions[1].dot.x == 0.5);
    CHECK(run.tick(11.0).empty());  // the settle time starts here
    CHECK(run.tick(11.9).empty());
    actions = run.tick(12.0);
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].kind == Kind::Capture);
    actions = run.tick(14.0);
    REQUIRE(actions.size() == 3);
    CHECK(actions[0].kind == Kind::Captured);
    CHECK(actions[1].value == "text.b");
    actions = run.tick(15.0);
    REQUIRE(actions.size() == 3);
    CHECK(actions[2].kind == Kind::Done);
    CHECK(run.done());
    CHECK(run.step() == nullptr);

    std::vector<PassRecord> frames(6);
    for (int i = 0; i < 6; ++i) frames[i].t = 11.0 + i;
    const StepFrames steps = run.step_frames(frames);
    CHECK(steps.at("a").size() == 3);
    CHECK(steps.at("b").size() == 1);
}
