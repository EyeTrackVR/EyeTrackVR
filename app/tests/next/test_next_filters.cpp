#include <array>
#include <memory>

#include "next/next_eye_coupling.hpp"
#include "next/next_eye_gaze.hpp"
#include "next/next_helpers.hpp"
#include "next/next_smooth.hpp"
#include "next/next_stereo_model.hpp"
#include "support.hpp"

using namespace etvr;
using namespace etvr::next_test;

namespace {

constexpr double kFloat = 1e-6;  // the golden file has 7 decimals of float32 values

EyesValid valid_from(const Json& json) { return {json[0], json[1]}; }

template <size_t N, class T = double>
std::array<T, N> values_from(const Json& json) {
    REQUIRE(json.size() == N);
    std::array<T, N> values;
    for (size_t i = 0; i < N; ++i) values[i] = json[i].get<T>();
    return values;
}

void check_eyes(const std::optional<EyeGaze>& got, const Json& want, const char* what) {
    REQUIRE(got.has_value() == !want.is_null());
    if (got) check_near(*got, want, kFloat, what);
}

void check_filter(const Json& golden) {
    StereoNextFilter filter(golden["tangents"], 10.0);
    for (const Json& row : golden["passes"]) {
        const double t = row[0];
        CAPTURE(t);
        NextOutputs outputs;
        outputs.values = row[1].get<std::vector<float>>();
        if (!row[3].is_null()) outputs.pupil = values_from<2, float>(row[3]);
        const SharedPass pass = filter.process(outputs, valid_from(row[2]), row[4], row[5], t);
        check_near(pass.result, row[6], kFloat, "result");
        check_eyes(pass.eye_gaze, row[7], "eye_gaze");
        check_eyes(pass.raw_eye_gaze, row[8], "raw_eye_gaze");
        check_eyes(pass.dfr_eye_gaze, row[9], "dfr_eye_gaze");
        REQUIRE(pass.pupil.has_value() == !row[10].is_null());
        for (const EyeId eye : {EyeId::Left, EyeId::Right}) {
            if (!pass.pupil) continue;
            const Json& want = row[10][eye == EyeId::Left ? 0 : 1];
            REQUIRE(pass.pupil_of(eye).has_value() == !want.is_null());
            if (!want.is_null()) CHECK(std::abs(*pass.pupil_of(eye) - want.get<double>()) <= kFloat);
        }
        check_near(std::array{pass.dfr_gaze->x, pass.dfr_gaze->y}, row[11], kFloat, "dfr_gaze");
    }
}

class Gain : public ExpressionTransform {
public:
    explicit Gain(double gain) : gain_(gain) {}
    Openness openness(double eyelid, double squeeze) const override {
        const double open = eyelid * (1.0 - squeeze);
        return {open, open * gain_};
    }
    double brow(double eyebrow) const override { return eyebrow * gain_; }

private:
    double gain_;
};

SharedPass pass_of(int64_t id, const std::array<float, 8>& result, bool both, double ts) {
    SharedPass pass;
    pass.pass_id = id;
    pass.result = result;
    pass.both_eyes = both;
    pass.ts = ts;
    return pass;
}

}  // namespace

TEST_CASE("the filters of the shared model give Python's numbers") {
    const Json golden = golden_json("next/filters.json");
    for (const Json& run : golden["stereo"]) check_filter(run);
    check_filter(golden["stereo_8"]);

    Smoother smoother;
    for (const Json& row : golden["smoother"]) {
        const EyesValid valid = valid_from(row[2]);
        check_near(smoother(row[0], values_from<12>(row[1]), valid.left, valid.right), row[3], kFloat, "smoother");
    }

    PerEyeGaze per_eye;
    SquintYHold hold;
    for (const Json& row : golden["per_eye"]) {
        const EyeGaze gaze = values_from<4, float>(row[1]);
        check_near(per_eye.update(gaze, valid_from(row[2]), row[3], row[4], row[0]), row[5], kFloat, "per eye");
    }
    const Json& signal = golden["smoother"];
    REQUIRE(signal.size() == golden["squint"].size());
    for (size_t i = 0; i < signal.size(); ++i) {
        const double y = hold.apply(signal[i][1][7], signal[i][1][1], signal[i][0]);
        CHECK(std::abs(y - golden["squint"][i].get<double>()) <= kFloat);
    }
}

TEST_CASE("the eyes are synced as in Python, also for an eye that asks a pass late") {
    const Json golden = golden_json("next/filters.json")["coupling"];
    NextExpressionCoupler coupler;
    const SyncRange lid = lid_sync_range(kDefaultSync), brow = brow_sync_range(80);
    std::vector<SharedPass> passes;
    for (const Json& row : golden) {
        passes.push_back(pass_of(static_cast<int64_t>(passes.size()), values_from<8, float>(row[1]), row[2], row[0]));
    }
    coupler.publish(EyeId::Left, std::make_shared<Gain>(1.0));
    CHECK_FALSE(coupler.couple(EyeId::Left, passes[0], lid, brow));
    CHECK_FALSE(coupler.peer_openness(EyeId::Left, passes[0]));
    coupler.publish(EyeId::Right, std::make_shared<Gain>(0.9));
    const auto check = [&](EyeId eye, const SharedPass& pass, const Json& want) {
        const auto got = coupler.couple(eye, pass, lid, brow);
        REQUIRE(got);
        check_near(std::array{got->openness, got->brow}, want, kFloat, "coupled");
    };
    for (size_t i = 0; i < passes.size(); ++i) {
        CAPTURE(i);
        check(EyeId::Right, passes[i], golden[i][3]);
        if (i > 0) check(EyeId::Left, passes[i - 1], golden[i][4]);
    }
    const SharedPass wink = pass_of(1000, {0.5f, 0.2f, 0.0f, 0.5f, 0.8f, 0.5f, 0.0f, 0.0f}, true, 0.0);
    CHECK(*coupler.peer_openness(EyeId::Left, wink) == doctest::Approx(0.36));
    CHECK(*coupler.peer_openness(EyeId::Right, wink) == doctest::Approx(0.2));
}

TEST_CASE("the sync sliders: 0 is off, a wink always passes") {
    for (const auto range : {lid_sync_range, brow_sync_range}) {
        CHECK(coupling_weight(0.0, range(0)) == 0.0);
        CHECK(coupling_weight(0.15, range(kSyncMax)) == 1.0);
        CHECK(coupling_weight(-0.70, range(kSyncMax)) == 0.0);
    }
    CHECK(coupling_weight(0.19, {0.2, 0.2}) == 1.0);
    CHECK(coupling_weight(0.2, {0.2, 0.2}) == 0.0);
}

TEST_CASE("the gaze mode picks whose gaze an eye gets") {
    Settings settings;
    CHECK(gaze_mode_from_settings(settings) == GazeMode::Fused);
    CHECK(dominant_eye_from_settings(settings) == EyeId::Left);
    settings.gui_NEXT_gaze_mode = "Independent";
    settings.gui_NEXT_dominant_eye = "Right";
    CHECK(gaze_mode_from_settings(settings) == GazeMode::Independent);
    CHECK(dominant_eye_from_settings(settings) == EyeId::Right);
    settings.gui_NEXT_gaze_mode = "bogus";
    CHECK(gaze_mode_from_settings(settings) == GazeMode::Fused);

    const EyeGaze gaze{0.125f, 0.25f, 0.375f, 0.5f};
    const cv::Point2d left(0.125, 0.25), right(0.375, 0.5);
    CHECK(select_eye_gaze(gaze, EyeId::Left, GazeMode::Independent, EyeId::Right) == left);
    CHECK(select_eye_gaze(gaze, EyeId::Right, GazeMode::Independent, EyeId::Left) == right);
    CHECK(select_eye_gaze(gaze, EyeId::Left, GazeMode::Dominant, EyeId::Right) == right);
    CHECK(select_eye_gaze(gaze, EyeId::Right, GazeMode::Dominant, EyeId::Left) == left);
}
