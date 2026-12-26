// NEXT for one eye: calibration, recenter and the choice of model. Whole sequences are in test_eye_processor_golden.cpp
#include <opencv2/imgproc.hpp>

#include "../next/next_helpers.hpp"
#include "core/calibration_state.hpp"
#include "core/log.hpp"
#include "next/next_stereo_model.hpp"
#include "pipeline/next_processing.hpp"
#include "platform/private_files.hpp"
#include "set_camera.hpp"

using namespace etvr;
using next_test::fake_model;
using next_test::FakeModel;
using next_test::FakeSession;

namespace {

// Straight through, and with the centre moved
smartcal::Transform fit_moved_by(double x) { return {{1, 0, 0, 1, 0, 1}, {x, 0}, "angle"}; }

struct Rig {
    private_files::TempDir dir{"etvr-pipeline-"};
    ConfigStore store{dir.path()};
    double now = 10.0;
    std::string model_file = "models/NEXT_A.onnx";
    std::shared_ptr<FakeModel> own = fake_model(3, 8, {0.5f, 0.8f, 0, 0, 0});
    std::shared_ptr<StereoNextCoordinator> shared;  // nullptr: each eye has its own model
    std::shared_ptr<StereoNextCoordinator> remote;
    std::int64_t generation = 0;
    int runners = 0;
    std::vector<std::function<void()>> scheduled;

    // With tangents from the model and limits of 45 degrees the output gaze is the model's
    Rig() {
        own->metadata["gaze_space"] = "tan";
        set({{"gui_NEXT", true}, {"gui_gaze_yaw_max_deg", 45.0}, {"gui_gaze_pitch_up_deg", 45.0}, {"gui_gaze_pitch_down_deg", 45.0}});
        store.edit([](Config& config) { config.eye_display_id = EyeId::Both; });
        calibration_state::clear_recenter_shared_centre();
    }
    ~Rig() { log::set_sink(nullptr); }

    void set(const Json& settings) { store.update(settings); }
    void set_camera(EyeId eye, const Json& fields) { pipeline_test::set_camera(store, eye, fields); }
    std::function<double()> clock() {
        return [this] { return now; };
    }
    NextModels models() {
        NextModels out;
        out.coordinator = [this](std::string_view, bool) { return shared; };
        out.generation = [this] { return generation; };
        out.remote = [this](const auto&) { return remote; };
        out.runner = [this](const std::string&, bool, EyeId eye) {
            ++runners;
            return std::make_unique<NextRunner>(eye, NextSession(model_file, std::make_unique<FakeSession>(own)), clock());
        };
        return out;
    }
    std::shared_ptr<StereoNextCoordinator> coordinator(const std::shared_ptr<FakeModel>& model) {
        return std::make_shared<StereoNextCoordinator>(NextSession("models/NEXT_TWO.onnx", std::make_unique<FakeSession>(model)),
                                                       StereoNextCoordinator::Options{clock(), 0.0});
    }
    void request_recenter() {
        calibration_state::request_recenter(store, [this](double, std::function<void()> work) { scheduled.push_back(std::move(work)); });
    }
    bool recentering() const { return store.get()->settings.gui_recenter_eyes; }
};

const cv::Mat kPicture(16, 16, CV_8UC3, cv::Scalar::all(90));

struct Eye {
    Rig& rig;
    NextProcessing next;
    std::shared_ptr<NextExpressionCoupler> coupler;
    NextEyeState last;

    Eye(Rig& rig, EyeId id, std::shared_ptr<NextExpressionCoupler> coupler = nullptr)
        : rig(rig), next(id, rig.store, rig.models(), rig.clock()), coupler(std::move(coupler)) {
        next.infer(kPicture, rig.now, *rig.store.get());
    }
    NextEyeState apply(NextFrame frame) {
        frame.coupler = coupler;
        return last = next.apply(frame, *rig.store.get());
    }
    cv::Point2d look(double x, double y = 0.0, std::optional<cv::Point2d> recenter_gaze = std::nullopt) {
        NextFrame frame;
        frame.output = {x, y, 0.5, 0.8, 0.0};
        frame.raw_gaze = {x, y};
        frame.recenter_gaze = recenter_gaze;
        apply(frame);
        return {last.x, last.y};
    }
    NextEyeState face(double eyelid, double brow = 0.5, double squeeze = 0.0) {
        NextFrame frame;
        frame.output = {0, 0, brow, eyelid, squeeze};
        return apply(frame);
    }
};

// Both eyes on one shared model
struct Pair : Rig {
    std::shared_ptr<NextExpressionCoupler> coupler = std::make_shared<NextExpressionCoupler>();
    Eye left{*this, EyeId::Left, coupler};
    Eye right{*this, EyeId::Right, coupler};

    void recenter_at(double x) {
        request_recenter();
        for (int i = 0; i < 3; ++i, now += 0.15) {
            left.look(x);
            right.look(x);
        }
        REQUIRE_FALSE(recentering());
    }
};

void check_gaze(cv::Point2d got, double x, double y = 0.0) {
    INFO("got " << got.x << ", " << got.y);
    CHECK(got.x == doctest::Approx(x).epsilon(1e-9));
    CHECK(got.y == doctest::Approx(y).epsilon(1e-9));
}

}  // namespace

// ---- Calibration

TEST_CASE("each eye's gaze is mirrored by its own switch, and y for both") {
    Rig rig;
    rig.set({{"gui_flip_x_axis_left", true}});
    Eye left(rig, EyeId::Left), right(rig, EyeId::Right);
    check_gaze(left.look(0.25, 0.6), -0.25, 0.6);
    check_gaze(right.look(0.25, 0.6), 0.25, 0.6);
    rig.set({{"gui_flip_x_axis_left", false}, {"gui_flip_x_axis_right", true}, {"gui_flip_y_axis", true}});
    check_gaze(left.look(0.25, 0.6), 0.25, -0.6);
    check_gaze(right.look(0.25, 0.6), -0.25, -0.6);
}

TEST_CASE("the avatar's gaze ends at 1, foveation's goes on a little") {
    Rig rig;
    Eye eye(rig, EyeId::Left);
    check_gaze(eye.look(1.8, -1.5), 1.0, -1.0);
    check_gaze({eye.last.dfr_x, eye.last.dfr_y}, 1.8, -1.5);
    eye.look(1e9);
    CHECK(eye.last.dfr_x == kNextDfrGazeLimit);
}

TEST_CASE("a fit is only used for the kind of gaze it was made on") {
    struct Case {
        const char* model;
        Json fit;
        bool used;
    };
    for (const Case& c : {Case{"norm", nullptr, true}, {"norm", "norm", true}, {"tan", "tan", true}, {"tan", nullptr, false},
                          {"tan", "norm", false}, {"norm", "tan", false}}) {
        CAPTURE(c.model);
        CAPTURE(c.fit.dump());
        Rig rig;
        rig.own->metadata["gaze_space"] = c.model;
        const double plain = Eye(rig, EyeId::Left).look(0.2).x;
        rig.set_camera(EyeId::Left, {{"next_smartcal_w", {1, 0, 0, 1, 0, 1}},
                                     {"next_smartcal_b", {0.1, 0}},
                                     {"next_smartcal_warp", "angle"},
                                     {"next_smartcal_gaze_space", c.fit},
                                     {"next_smartcal_model", "NEXT_A.onnx"}});
        int warnings = 0;
        log::set_sink([&](log::Level level, auto, auto) { warnings += level == log::Level::Warning; });
        Eye eye(rig, EyeId::Left);
        for (int i = 0; i < 3; ++i) check_gaze(eye.look(0.2), c.used ? 0.3 : plain);
        CHECK(warnings == (c.used ? 0 : 1));
    }
}

TEST_CASE("a calibration is in effect on the model it was made on, and only there") {
    Rig rig;
    rig.set_camera(EyeId::Left, {{"next_smartcal_w", {1, 0, 0, 1, 0, 1}},
                                 {"next_smartcal_b", {0.1, 0}},
                                 {"next_smartcal_warp", "angle"},
                                 {"next_smartcal_gaze_space", "tan"},
                                 {"next_smartcal_lid_neutral", 0.6},
                                 {"next_smartcal_brow_neutral", 0.4},
                                 {"next_smartcal_model", "NEXT_A.onnx"}});
    const smartcal::Calibration stored{fit_moved_by(0.1), "tan", 0.6, 0.4};
    NextProcessing next(EyeId::Left, rig.store, rig.models(), rig.clock());
    const auto on_model = [&](const char* file) {
        rig.model_file = file;
        next.unload();
        next.prepare(rig.store.get()->settings);
        next.infer(kPicture, rig.now, *rig.store.get());
        return next.smart_calibration();
    };
    CHECK(on_model("models/NEXT_A.fp16.onnx") == stored);
    CHECK(on_model("models/NEXT_B.onnx") == smartcal::Calibration{});
    CHECK(rig.store.get()->left_eye.next_smartcal_model == "NEXT_A.onnx");  // kept for when that model is back
    CHECK(on_model("models/NEXT_A.onnx") == stored);

    // A part made on the new model replaces all of the old one's
    on_model("models/NEXT_B.onnx");
    next.set_lid_neutral(0.7);
    next.set_gaze_fit(fit_moved_by(-0.1));
    const smartcal::Calibration made{fit_moved_by(-0.1), "tan", 0.7, std::nullopt};
    CHECK(next.smart_calibration() == made);
    CHECK(smartcal::stored_calibration(rig.store.get()->left_eye) == made);
    CHECK(rig.store.get()->left_eye.next_smartcal_model == "NEXT_B.onnx");
    next.clear_smart_calibration();
    CHECK(next.smart_calibration() == smartcal::Calibration{});
    CHECK(smartcal::stored_calibration(rig.store.get()->left_eye) == smartcal::Calibration{});
}

TEST_CASE("a degenerate stored fit is removed, the neutral lid stays") {
    Rig rig;
    rig.set_camera(EyeId::Right, {{"next_smartcal_w", {0, 0, 0, 0, 0, 0}}, {"next_smartcal_b", {0, 0}}, {"next_smartcal_warp", "angle"},
                                  {"next_smartcal_lid_neutral", 0.6}, {"next_smartcal_model", "NEXT_A.onnx"}});
    Eye eye(rig, EyeId::Right);
    const smartcal::Calibration want{std::nullopt, std::nullopt, 0.6, std::nullopt};
    CHECK(eye.next.smart_calibration() == want);
    CHECK_FALSE(rig.store.get()->right_eye.next_smartcal_w);
    CHECK_FALSE(rig.store.get()->right_eye.next_smartcal_b);
}

TEST_CASE("the neutral lid and brow, the squeeze and the lid thresholds") {
    Rig rig;
    Eye eye(rig, EyeId::Left);
    CHECK(eye.face(0.5, 0.25).openness == doctest::Approx(0.5));
    eye.next.set_lid_neutral(0.5);
    eye.next.set_brow_neutral(0.25);
    CHECK(eye.face(0.5, 0.25).openness == doctest::Approx(0.75));
    CHECK(eye.last.eyebrow == doctest::Approx(0.5));
    CHECK(eye.face(1.0, 1.0).openness == doctest::Approx(1.0));
    CHECK(eye.last.eyebrow == doctest::Approx(1.0));
    CHECK(eye.face(0.05, 0.0).openness == 0.0);  // nearly shut is shut

    rig.set({{"gui_NEXT_calib_lids_brows", false}});
    CHECK(eye.face(0.5, 0.25).openness == doctest::Approx(0.5));
    CHECK(eye.last.eyebrow == doctest::Approx(0.25));
    CHECK(eye.face(0.6, 0.5, 0.5).openness == doctest::Approx(0.3));
    CHECK(eye.last.squeeze == 0.5);

    rig.set({{"leap_lid_close_threshold_left", 0.2}, {"leap_lid_widen_threshold_left", 0.6}});
    CHECK(eye.face(0.4).openness == doctest::Approx(0.375));
    CHECK(eye.face(0.2).openness == 0.0);
    CHECK(eye.face(1.0).openness == doctest::Approx(0.95));
}

// ---- Recenter

TEST_CASE("one recenter request centres both eyes once") {
    Pair eyes;
    eyes.recenter_at(0.2);
    check_gaze(eyes.left.look(0.2), 0.0);
    check_gaze(eyes.right.look(0.2), 0.0);
    // Looking away later is a gaze, not a new centre; foveation has the same centre
    check_gaze(eyes.left.look(0.5, 0.1), 0.3, 0.1);
    check_gaze(eyes.right.look(0.5, 0.1), 0.3, 0.1);
    check_gaze({eyes.right.last.dfr_x, eyes.right.last.dfr_y}, 0.3, 0.1);
    CHECK(eyes.right.last.raw_x == doctest::Approx(0.5));
}

TEST_CASE("the first eye that is done waits for the other, and both take one centre") {
    Pair eyes;
    eyes.request_recenter();
    eyes.left.look(0.2);
    eyes.now += 0.3;
    eyes.left.look(0.2);
    CHECK(eyes.recentering());  // the right eye had no frame yet
    eyes.left.look(0.9);        // what it looks at while waiting is not its centre
    eyes.right.look(0.2);
    eyes.now += 0.3;
    eyes.right.look(0.3);
    CHECK_FALSE(eyes.recentering());
    check_gaze(eyes.left.look(0.4), 0.2);
    check_gaze(eyes.right.look(0.4), 0.2);
}

TEST_CASE("an eye that is the only one does not wait") {
    Pair eyes;
    eyes.store.edit([](Config& config) { config.eye_display_id = EyeId::Left; });
    eyes.request_recenter();
    eyes.left.look(0.2);
    eyes.now += 0.25;
    eyes.left.look(0.2);
    CHECK_FALSE(eyes.recentering());
}

TEST_CASE("an eye whose camera was out takes the centre when it returns") {
    // With a gaze per eye it keeps how far the two differ
    for (const bool per_eye : {false, true}) {
        CAPTURE(per_eye);
        Pair eyes;
        const auto dominant = per_eye ? std::optional(cv::Point2d(0.1, 0.0)) : std::nullopt;
        eyes.request_recenter();
        for (int i = 0; i < 12; ++i, eyes.now += 0.1) eyes.left.look(0.1, 0.0, dominant);
        CHECK_FALSE(eyes.recentering());  // it waited a second, no longer
        check_gaze(eyes.right.look(0.3, 0.0, dominant), 0.2);
    }
}

TEST_CASE("an eye cut off in the middle of a request starts the next one afresh") {
    Pair eyes;
    eyes.request_recenter();
    eyes.left.look(0.2);
    eyes.scheduled.at(0)();  // nobody finished it
    eyes.now += 60;
    eyes.request_recenter();
    eyes.left.look(0.3);
    CHECK(eyes.recentering());
}

TEST_CASE("a gaze past the avatar's limits can be the centre") {
    Pair eyes;
    eyes.recenter_at(1.2);
    check_gaze(eyes.left.look(1.2), 0.0);
    check_gaze({eyes.left.last.dfr_x, eyes.left.last.dfr_y}, 0.0);
}

TEST_CASE("a changed gaze calibration drops the recenter, and only that") {
    Pair eyes;
    for (Eye* eye : {&eyes.left, &eyes.right}) eye->next.set_gaze_fit(fit_moved_by(0.0));
    eyes.recenter_at(0.1);
    eyes.left.next.set_gaze_fit(fit_moved_by(0.0));
    check_gaze(eyes.left.look(0.1), 0.0);
    // The centre is a place to look at: it stays there with other limits
    eyes.set({{"gui_flip_x_axis_left", true}, {"gui_gaze_yaw_max_deg", 25.0}});
    check_gaze(eyes.left.look(0.1), 0.0);
    eyes.set({{"gui_flip_x_axis_left", false}, {"gui_gaze_yaw_max_deg", 45.0}});

    for (Eye* eye : {&eyes.left, &eyes.right}) eye->next.set_gaze_fit(fit_moved_by(-0.1));
    for (int i = 0; i < 2; ++i) {
        check_gaze(eyes.left.look(0.1), 0.0);
        check_gaze(eyes.right.look(0.3), 0.2);
    }

    eyes.recenter_at(0.4);
    eyes.set({{"next_refine_gaze", "new"}});
    check_gaze(eyes.left.look(0.4), 0.3);
}

TEST_CASE("a calibration's recording has the gaze before calibration and recenter") {
    Pair eyes;
    eyes.left.next.set_gaze_fit(fit_moved_by(0.2));
    eyes.recenter_at(0.1);
    CHECK(eyes.left.next.trace_size() == 0);
    eyes.left.next.start_trace();
    const double start = eyes.now;
    for (int i = 0; i < 3; ++i, eyes.now += 1) eyes.left.look(0.4, 0.1 * i);
    CHECK(eyes.left.next.trace(start + 1, start + 1.5).size() == 1);
    const auto frames = eyes.left.next.stop_trace();
    REQUIRE(frames.size() == 3);
    CHECK(frames[1].time == start + 1);
    const smartcal::Sample& sample = frames[1].sample;
    CHECK((sample.x == 0.4 && sample.y == 0.1 && sample.lid == 0.8 && sample.brow == 0.5));
    CHECK(eyes.left.next.stop_trace().empty());
}

// ---- Squint

TEST_CASE("while the lids hide the pupil the gaze's height is held, but not for a wink") {
    // The left eye shuts, the right one stays open
    for (const bool independent : {false, true}) {
        CAPTURE(independent);
        Pair eyes;
        const char* mode = independent ? "independent" : "fused";
        eyes.set({{"gui_NEXT_squint_y_hold", true}, {"gui_NEXT_gaze_mode", mode}, {"gui_NEXT_lid_sync", 0}});
        const auto frame = [&](std::int64_t id, float lid, double y) {
            auto pass = std::make_shared<SharedPass>();
            pass->pass_id = id;
            pass->result = {0.5f, lid, 0, 0.5f, 0.9f, 0, 0, 0};
            NextFrame out;
            out.served = pass;
            out.output = {0, y, 0.5, 0.9, 0};
            eyes.right.apply(out);
            out.output.eyelid = lid;
            return eyes.left.apply(out).y;
        };
        frame(0, 0.9f, 0.5);
        eyes.now += 0.01;
        CHECK(frame(1, 0.0f, -0.5) == doctest::Approx(independent ? 0.5 : -0.5).epsilon(0.1));
    }
}

// ---- Models

TEST_CASE("frames from before the picture was turned or cut anew are forgotten") {
    const cv::Mat dark(16, 32, CV_8UC3, cv::Scalar::all(20)), bright(16, 32, CV_8UC3, cv::Scalar::all(200));
    for (const bool shared : {false, true}) {
        CAPTURE(shared);
        Rig rig;
        auto model = shared ? fake_model(12, 8, std::vector<float>(12, 0.1f)) : fake_model(6, 8, std::vector<float>(5, 0.1f));
        model->metadata = {{"preprocess", "rgb-raw-0-255"}, {"temporal_frames", "2"}, {"frame_stride", "1"}};
        if (shared) model->metadata["hybrid"] = "per-eye-gaze";
        rig.own = model;
        if (shared) rig.shared = rig.coordinator(model);
        rig.set({{"gui_next_crop_enabled", true}});
        NextProcessing next(EyeId::Left, rig.store, rig.models(), rig.clock());
        const auto sees_dark = [&](const cv::Mat& picture) {
            rig.now += 0.01;
            next.infer(picture, rig.now, *rig.store.get());
            return std::count(model->input.begin(), model->input.end(), 20.0f) > 0;
        };
        sees_dark(dark);
        CHECK(sees_dark(bright));
        for (const Json& change : {Json{{"rotation_angle", 90}}, {{"next_crop", {0, 0, 0.5, 0.5}}}, {{"next_flip_v", true}}}) {
            CAPTURE(change.dump());
            for (int i = 0; i < 4; ++i) sees_dark(dark);
            rig.set_camera(EyeId::Left, change);
            CHECK_FALSE(sees_dark(bright));
        }
        for (int i = 0; i < 4; ++i) sees_dark(dark);
        rig.set({{"gui_setup_mode", "bigscreen"}});
        CHECK_FALSE(sees_dark(bright));
    }
}

TEST_CASE("the preview has the cut and turned picture, also of a gray camera") {
    Rig rig;
    rig.set({{"gui_setup_mode", "frame"}, {"gui_next_crop_enabled", true}});
    rig.set_camera(EyeId::Right, {{"rotation_angle", 90}, {"next_crop", {0.25, 0.0, 0.5, 1.0}}, {"next_flip_h", true}});
    cv::Mat raw(64, 80, CV_8UC1), want;
    cv::randu(raw, 0, 256);
    cv::rotate(raw(cv::Rect(20, 0, 40, 64)), want, cv::ROTATE_90_COUNTERCLOCKWISE);
    cv::flip(want, want, 1);
    cv::cvtColor(want, want, cv::COLOR_GRAY2BGR);
    Eye eye(rig, EyeId::Right);
    const cv::Mat got = eye.next.picture(raw, *rig.store.get());
    REQUIRE((got.size() == want.size() && got.type() == want.type()));
    CHECK(cv::norm(got, want, cv::NORM_INF) == 0);
}

TEST_CASE("a model that needs both eyes is only used while both run") {
    Rig rig;
    auto two = fake_model(6, 8, {0.5f, 0.3f, 0, 0.5f, 0.4f, 0, 0.7f, 0});
    rig.shared = rig.coordinator(two);
    NextProcessing left(EyeId::Left, rig.store, rig.models(), rig.clock()), right(EyeId::Right, rig.store, rig.models(), rig.clock());
    rig.set({{"gui_NEXT_gaze_mode", "independent"}});  // which it has no outputs for
    const ConfigPtr config = rig.store.get();
    // A calibration is stored as made on the model in use
    const auto calibrated_on = [&] {
        left.set_lid_neutral(0.5);
        return rig.store.get()->left_eye.next_smartcal_model.value_or("");
    };
    left.prepare(config->settings);
    CHECK(rig.runners == 1);
    auto frame = left.infer(kPicture, rig.now, *config);
    CHECK((frame && !frame->coupler));
    CHECK(rig.own->runs == 1);
    CHECK(calibrated_on() == "NEXT_A.onnx");

    right.infer(kPicture, rig.now, *config);
    frame = left.infer(kPicture.clone(), rig.now, *config);
    REQUIRE((frame && frame->coupler && frame->raw_gaze));
    CHECK(frame->raw_gaze->x == doctest::Approx(0.7));
    CHECK_FALSE(frame->recenter_gaze);
    CHECK(calibrated_on() == "NEXT_TWO.onnx");
}

TEST_CASE("a hybrid model is the only one loaded, and a Quest has its own way in") {
    Rig rig;
    const auto hybrid = [] {
        auto model = fake_model(6, 8, std::vector<float>(12, 0.1f));
        model->metadata["hybrid"] = "per-eye-gaze";
        return model;
    };
    const auto local = hybrid(), far = hybrid();
    rig.shared = rig.coordinator(local);
    rig.remote = rig.coordinator(far);
    NextProcessing next(EyeId::Left, rig.store, rig.models(), rig.clock());
    const auto infer = [&] {
        next.prepare(rig.store.get()->settings);
        rig.now += 0.01;
        return next.infer(kPicture, rig.now, *rig.store.get()).has_value();
    };
    CHECK(infer());
    CHECK(rig.runners == 0);
    CHECK((local->runs == 1 && far->runs == 0));
    rig.set_camera(EyeId::Left, {{"capture_source", "hmd://left"}});
    CHECK(infer());
    CHECK((local->runs == 1 && far->runs == 1));
    rig.remote = nullptr;
    ++rig.generation;
    CHECK_FALSE(infer());  // no model that could take a Quest's passes
    rig.set_camera(EyeId::Left, {{"capture_source", "clip.mp4"}});
    CHECK(infer());
    CHECK((local->runs == 2 && far->runs == 1));
}

TEST_CASE("an eyelid that fails leaves the pupil tracker's frame alone") {
    Rig rig;
    rig.own->answer = []() -> std::vector<float> { throw std::runtime_error("device lost"); };
    NextProcessing next(EyeId::Left, rig.store, rig.models(), rig.clock());
    CHECK_FALSE(next.lid(kPicture, rig.now, *rig.store.get()));
    rig.own->answer = [] { return std::vector<float>{0.5f, 0.8f, 0, 0, 0}; };
    CHECK(next.lid(kPicture, rig.now, *rig.store.get()));
}
