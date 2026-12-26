#include "next/next_stereo_model.hpp"

#include <atomic>
#include <future>
#include <thread>

#include "core/clock.hpp"
#include "core/log.hpp"
#include "next/next_helpers.hpp"
#include "next/quest_next.hpp"
#include "support.hpp"

using namespace etvr;
using namespace etvr::next_test;

namespace {

constexpr double kCutoff = 0.003162, kBeta = 1.525;
const std::vector<float> kOutputs = {0.5f, 0.7f, 0.1f, 0.4f, 0.6f, 0.0f, 0.2f, -0.3f, 0.25f, -0.35f, 0.15f, -0.25f};

NextSession session_of(std::shared_ptr<FakeModel> model) {
    return {"models/NEXT_TEST.onnx", std::make_unique<FakeSession>(std::move(model))};
}

std::shared_ptr<FakeModel> hybrid_model() {
    auto model = fake_model(6, 8, kOutputs);
    model->metadata["hybrid"] = "per-eye-gaze";
    return model;
}

std::vector<double> flat(const std::array<std::optional<double>, 2>& pupil) { return {pupil[0].value_or(NAN), pupil[1].value_or(NAN)}; }

void check_model(const Json& golden, const char* name, const std::string& path, double raw_tolerance, double tolerance) {
    CAPTURE(name);
    double now = 100.0;
    StereoNextCoordinator coordinator(load_next_session(path, false, "NEXT Stereo"), {[&] { return now; }, 0.0});
    CHECK(coordinator.supports_single_eye());
    size_t row = 0;
    for (const Json& event : golden["events"]) {
        now = event[0];
        CAPTURE(now);
        const EyeId eye = event[2] == "left" ? EyeId::Left : EyeId::Right;
        if (event[1] == "submit") {
            coordinator.submit(eye, picture(240, event[4]), event[3].get<double>());
            continue;
        }
        const Json& want = golden[name][row++];
        const NextEyeOutput out = coordinator.run(eye, kCutoff, kBeta);
        const SharedPassPtr pass = coordinator.served_pass(eye);
        REQUIRE(pass);
        CHECK(pass->pass_id == want[0].get<int64_t>());
        CHECK(coordinator.last_mode() == want[1].get<std::string>());
        CHECK(pass->both_eyes == want[2].get<bool>());
        REQUIRE((pass->raw_eye_gaze && pass->eye_gaze && pass->dfr_eye_gaze));
        const EyeGaze& eyes = *pass->raw_eye_gaze;
        check_near(std::array<double, 6>{pass->raw_gaze->x, pass->raw_gaze->y, eyes[0], eyes[1], eyes[2], eyes[3]}, want[3], raw_tolerance,
                   "raw gaze");
        check_near(std::array{out.gaze_x, out.gaze_y, out.eyebrow, out.eyelid, out.squeeze}, want[4], tolerance, "output");
        check_near(*pass->eye_gaze, want[5], tolerance, "eye gaze");
        check_near(*pass->dfr_eye_gaze, want[6], tolerance, "dfr eye gaze");
        REQUIRE(pass->pupil);
        for (size_t i = 0; i < 2; ++i) CHECK((*pass->pupil)[i].has_value() == !want[7][i].is_null());
        if ((*pass->pupil)[0] && (*pass->pupil)[1]) check_near(flat(*pass->pupil), want[7], raw_tolerance, "pupil");
    }
    CHECK(row == golden[name].size());
}

}  // namespace

TEST_CASE("cameras that come, go, lag and rest give Python's passes") {
    const Json golden = golden_json("next/models.json");
    const std::string fixtures = ETVR_REPO "/tests/fixtures/";
    check_model(golden, "etvr", "assets/models/NEXT_ETVR_122126.onnx", 2e-4, 2e-4);
    check_model(golden, "tap", fixtures + "NEXT_TAP_FIXTURE.onnx", 2e-4, 2e-4);
    check_model(golden, "tap_fp16", fixtures + "NEXT_TAP_FIXTURE.fp16.onnx", 2e-2, 2e-2);
}

TEST_CASE("the refinement gets the features of every pass") {
    StereoNextCoordinator coordinator(load_next_session(ETVR_REPO "/tests/fixtures/NEXT_TAP_FIXTURE.onnx", false, "NEXT Stereo"));
    CHECK(coordinator.info().gaze_space == "tan");
    const auto refinement = coordinator.refinement();
    CHECK(refinement->model() == "NEXT_TAP_FIXTURE.onnx");
    CHECK(refinement->feat_dim() == 216);
    CHECK(refinement->tap_shape() == std::array{48, 3, 3});
    refinement->start_recording();
    coordinator.submit(EyeId::Left, picture(120, 60, 60, 40), std::nullopt);
    coordinator.run(EyeId::Left, kCutoff, kBeta);
    coordinator.submit(EyeId::Right, picture(120, 60, 60, 40), std::nullopt);
    coordinator.run(EyeId::Right, kCutoff, kBeta);
    const auto passes = refinement->stop_recording();
    REQUIRE(passes.size() == 2);
    CHECK(passes[0].valid == EyesValid{true, false});
    REQUIRE((passes[1].feat.rows == 2 && passes[1].feat.cols == 216));
    CHECK(cv::countNonZero(passes[0].feat.row(0)) > 0);
    CHECK(cv::countNonZero(passes[0].feat.row(1)) == 0);  // no camera, no features
    CHECK(cv::countNonZero(passes[1].feat.row(1)) > 0);
    CHECK(passes[1].tap.size[1] == 48);
    CHECK(passes[0].vec[7] == doctest::Approx(coordinator.served_pass(EyeId::Left)->raw_gaze->y));
}

TEST_CASE("passes keep a distance, or the smoother would see a blink in every small move") {
    auto model = hybrid_model();
    StereoNextCoordinator coordinator(session_of(model), {.pair_wait_s = 0.0, .pass_gap_s = 0.1});
    const cv::Mat image = picture(16, 8, 8, 6);
    coordinator.submit(EyeId::Left, image, std::nullopt);
    coordinator.run(EyeId::Left, kCutoff, kBeta);
    const double first = now_s();
    coordinator.submit(EyeId::Right, image, std::nullopt);
    coordinator.run(EyeId::Right, kCutoff, kBeta);
    CHECK(model->runs == 2);
    CHECK(now_s() - first > 0.09);
}

TEST_CASE("cameras in step cost one pass per pair of frames") {
    auto model = hybrid_model();
    StereoNextCoordinator coordinator(session_of(model), {now_s, 5.0});
    const cv::Mat image = picture(16, 8, 8, 6);
    const double start = now_s();
    coordinator.submit(EyeId::Left, image, start - 0.03);
    coordinator.submit(EyeId::Right, image, start - 0.03);
    coordinator.run(EyeId::Left, kCutoff, kBeta);
    model->runs = 0;

    coordinator.set_paired(true);
    coordinator.submit(EyeId::Left, image, start);
    auto left = std::async(std::launch::async, [&] { return coordinator.run(EyeId::Left, kCutoff, kBeta); });
    CHECK(left.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
    coordinator.submit(EyeId::Right, image, start);
    left.get();
    coordinator.run(EyeId::Right, kCutoff, kBeta);
    CHECK(model->runs == 1);
    CHECK(coordinator.served_pass(EyeId::Left) == coordinator.served_pass(EyeId::Right));
    CHECK(coordinator.last_mode() == "both-synced");

    coordinator.set_paired(false);
    for (const EyeId eye : {EyeId::Left, EyeId::Right}) {
        coordinator.submit(eye, image, start + 0.01);
        coordinator.run(eye, kCutoff, kBeta);
    }
    CHECK(model->runs == 3);
}

TEST_CASE("an eye waits for the other one only shortly") {
    StereoNextCoordinator coordinator(session_of(hybrid_model()), {now_s, 0.01});
    coordinator.set_paired(true);
    const cv::Mat image = picture(16, 8, 8, 6);
    const double start = now_s();
    coordinator.submit(EyeId::Right, image, start - 0.02);
    coordinator.submit(EyeId::Left, image, start);
    coordinator.run(EyeId::Left, kCutoff, kBeta);
    CHECK(coordinator.last_mode() == "both-synced");
    CHECK(now_s() - start < 2.0);
}

TEST_CASE("an eye's frames can be dropped, and it can go away") {
    double now = 50.0;
    StereoNextCoordinator coordinator(session_of(hybrid_model()), {[&] { return now; }, 0.0});
    const cv::Mat image = picture(16, 8, 8, 6);
    CHECK_FALSE(coordinator.raw_gaze());
    CHECK(coordinator.served_pass(EyeId::Left) == nullptr);
    CHECK_FALSE(coordinator.peer_active(EyeId::Left));
    coordinator.submit(EyeId::Left, image, std::nullopt);
    coordinator.submit(EyeId::Right, image, std::nullopt);
    now += 0.9;
    CHECK(coordinator.peer_active(EyeId::Left));
    now += 0.2;
    CHECK_FALSE(coordinator.peer_active(EyeId::Left));

    coordinator.submit(EyeId::Left, image, std::nullopt);
    coordinator.submit(EyeId::Right, image, std::nullopt);
    coordinator.reset_eye(EyeId::Left);
    coordinator.run(EyeId::Right, kCutoff, kBeta);
    CHECK(coordinator.last_mode() == "right-only");
    CHECK(coordinator.raw_gaze()->y == doctest::Approx(0.3));  // y up
}

TEST_CASE("a failed inference reaches the caller and the next one works") {
    auto model = hybrid_model();
    const auto answer = model->answer;
    model->answer = []() -> std::vector<float> { throw std::runtime_error("device lost"); };
    StereoNextCoordinator coordinator(session_of(model), {});
    coordinator.submit(EyeId::Left, picture(16, 8, 8, 6), std::nullopt);
    CHECK_THROWS_AS(coordinator.run(EyeId::Left, kCutoff, kBeta), std::runtime_error);
    model->answer = answer;
    coordinator.run(EyeId::Left, kCutoff, kBeta);
    CHECK(coordinator.served_pass(EyeId::Left)->pass_id == 0);
}

TEST_CASE("both eyes and a calibration can use it at once") {
    StereoNextCoordinator coordinator(session_of(hybrid_model()), {now_s, 0.001, 0.0});
    coordinator.set_paired(true);
    const cv::Mat image = picture(16, 8, 8, 6);
    std::atomic<bool> stop{false}, in_order{true};
    std::vector<std::thread> threads;
    for (const EyeId eye : {EyeId::Left, EyeId::Right}) {
        threads.emplace_back([&, eye] {
            int64_t last = -1;
            for (int i = 0; i < 500; ++i) {
                coordinator.submit(eye, image, std::nullopt);
                coordinator.run(eye, kCutoff, kBeta);
                const int64_t id = coordinator.served_pass(eye)->pass_id;
                if (id < last) in_order = false;
                last = id;
            }
        });
    }
    std::thread calibration([&] {
        while (!stop) {
            coordinator.refinement()->start_recording();
            coordinator.reset_eye(EyeId::Left);
            coordinator.raw_gaze();
            coordinator.refinement()->stop_recording();
            std::this_thread::yield();
        }
    });
    for (std::thread& thread : threads) thread.join();
    stop = true;
    calibration.join();
    CHECK(in_order);
}

TEST_CASE("a Quest's passes are filtered here and the PC's model never runs") {
    std::vector<std::string> warnings;
    log::set_sink([&](log::Level level, std::string_view, std::string_view message) {
        if (level == log::Level::Warning) warnings.emplace_back(message);
    });
    double now = 20.0;
    auto model = hybrid_model();
    const auto base = std::make_shared<StereoNextCoordinator>(session_of(model), StereoNextCoordinator::Options{[&] { return now; }, 0.0});
    std::optional<QuestPass> newest;
    RemoteNextCoordinator quest(*base, [&] { return newest; });
    quest.set_paired(true);
    CHECK((quest.supports_single_eye() && quest.peer_active(EyeId::Left)));
    quest.run(EyeId::Left, kCutoff, kBeta);
    CHECK_FALSE(quest.served_pass(EyeId::Left)->both_eyes);

    StereoNextFilter filter(false, 20.0);
    NextOutputs outputs;
    outputs.values.assign(12, 0.0f);
    filter.process(outputs, {false, false}, kCutoff, kBeta, now);
    now += 0.02;
    newest.emplace();
    newest->seq = 7;
    std::copy(kOutputs.begin(), kOutputs.end(), newest->raw.begin());
    newest->pupil = std::array{0.4f, 0.5f};
    newest->left_valid = newest->right_valid = true;
    newest->model = "NEXT_TEST.onnx";
    outputs.values = kOutputs;
    outputs.pupil = newest->pupil;
    const SharedPass want = filter.process(outputs, {true, true}, kCutoff, kBeta, now);

    quest.submit(EyeId::Left, {}, std::nullopt);
    const NextEyeOutput left = quest.run(EyeId::Left, kCutoff, kBeta);
    const NextEyeOutput right = quest.run(EyeId::Right, kCutoff, kBeta);
    const SharedPassPtr first = quest.served_pass(EyeId::Left);
    CHECK(first == quest.served_pass(EyeId::Right));
    CHECK(first->result == want.result);
    CHECK(first->eye_gaze == want.eye_gaze);
    CHECK(first->pupil == want.pupil);
    CHECK((left.eyelid == want.result[1] && right.eyelid == want.result[4] && left.gaze_x == want.result[6]));
    CHECK(quest.last_mode() == "quest");
    CHECK_FALSE(quest_model_mismatch());

    newest->seq = 8;
    newest->right_valid = false;
    newest->model = "NEXT_OTHER.onnx";
    quest.run(EyeId::Left, kCutoff, kBeta);
    CHECK(quest.served_pass(EyeId::Left)->pass_id == first->pass_id + 1);
    CHECK_FALSE(quest.served_pass(EyeId::Left)->both_eyes);
    CHECK(quest_model_mismatch());
    CHECK(warnings.size() == 1);
    CHECK(model->runs == 0);
    log::set_sink(nullptr);

    // Calibration fits the refinement of the base for it
    const auto remote = remote_coordinator(base);
    CHECK((remote && remote == remote_coordinator(base)));
    CHECK(remote->refinement() == base->refinement());
    CHECK(remote_coordinator(nullptr) == nullptr);
    CHECK(remote_coordinator(std::make_shared<StereoNextCoordinator>(session_of(fake_model(6, 8, std::vector<float>(8))))) == nullptr);
}

TEST_CASE("the app has one shared model at a time") {
    release_stereo_coordinator();
    const int64_t generation = coordinator_generation();
    CHECK(current_coordinator() == nullptr);
    auto other = std::async(std::launch::async, [] { return get_stereo_coordinator("ETVR LITE"); });
    const auto lite = get_stereo_coordinator("etvr lite");
    REQUIRE(lite);
    CHECK(other.get() == lite);
    CHECK(coordinator_generation() == generation + 1);
    CHECK(current_coordinator() == lite);
    const auto bsb = get_stereo_coordinator("BSB LITE");
    CHECK((bsb && bsb != lite));
    CHECK(coordinator_generation() == generation + 2);
    release_stereo_coordinator();
    CHECK(current_coordinator() == nullptr);
}
