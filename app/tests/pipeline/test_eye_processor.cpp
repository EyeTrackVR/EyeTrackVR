// The eye processor around its trackers: which one runs, the frames it takes or leaves, and what it hands out
#include <opencv2/imgproc.hpp>
#include <thread>

#include "../next/next_helpers.hpp"
#include "../trackers/temp_dir.hpp"
#include "camera/frame_eye.hpp"
#include "core/calibration_state.hpp"
#include "pipeline/eye_processor.hpp"
#include "pipeline/roi_crop.hpp"
#include "platform/sound.hpp"

using namespace etvr;

namespace {

cv::Mat pupil_picture() {
    cv::Mat out(240, 240, CV_8UC3, cv::Scalar::all(170));
    cv::circle(out, {120, 120}, 30, cv::Scalar::all(20), cv::FILLED);
    return out;
}

struct Rig {
    TempDir dir;
    ConfigStore store{dir.path};
    OscQueue osc{kOscQueueSize};
    std::shared_ptr<FrameQueue> frames = std::make_shared<FrameQueue>(2);
    std::shared_ptr<next_test::FakeModel> model = next_test::fake_model(3, 8, {0.5f, 0.8f, 0, 0.2f, 0.1f});
    double now = 10.0;
    EyeProcessorDeps deps;

    explicit Rig(const Json& settings) {
        store.update(settings);
        store.edit([](Config& config) {
            for (CameraConfig* camera : {&config.left_eye, &config.right_eye}) camera->capture_source = "clip.mp4";
        });
        deps.next.coordinator = [](auto, bool) { return nullptr; };
        deps.next.generation = [] { return std::int64_t{0}; };
        deps.next.runner = [this](const std::string& variant, bool gpu, EyeId eye) {
            return std::make_unique<NextRunner>(
                variant, gpu, eye, NextSession("models/NEXT_TEST.onnx", std::make_unique<next_test::FakeSession>(model)), deps.clock);
        };
        deps.clock = [this] { return now; };
    }
    std::vector<OscMessage> sent() {
        std::vector<OscMessage> out;
        while (auto message = osc.try_pop()) out.push_back(std::move(*message));
        return out;
    }
};

const Json kNext = {{"gui_NEXT", true}};
const Json kAhrac = {{"gui_NEXT", false}, {"gui_AHRAC", true}};

}  // namespace

// ---- Which tracker

TEST_CASE("the enabled trackers, in their order, and the wizard's name for them") {
    const auto with = [](std::initializer_list<bool Settings::*> on) {
        Settings settings;
        settings.gui_NEXT = settings.gui_NEXT_BSB = settings.gui_LEAP = false;
        settings.gui_DADDY = settings.gui_AHRAC = settings.gui_RANSAC3D = false;
        for (const auto flag : on) settings.*flag = true;
        return settings;
    };
    using S = Settings;
    using T = Tracker;
    CHECK(enabled_trackers(with({&S::gui_RANSAC3D, &S::gui_LEAP, &S::gui_NEXT, &S::gui_DADDY, &S::gui_AHRAC})) ==
          std::vector{T::Ahrac, T::Daddy, T::Next, T::Leap, T::Ransac3d});
    CHECK(enabled_trackers(with({&S::gui_NEXT_BSB})) == std::vector{T::Next});
    CHECK(enabled_trackers(with({})).empty());
    CHECK(tracker_name(with({&S::gui_NEXT_BSB})) == "NEXT");
    CHECK(tracker_name(with({&S::gui_LEAP, &S::gui_DADDY})) == "LEAP");
    CHECK(tracker_name(with({&S::gui_AHRAC, &S::gui_RANSAC3D})) == "AHRAC");
}

TEST_CASE("a tracker that fails hands the frame to the next one, and the one that worked goes first") {
    using T = Tracker;
    using Outcome = TrackerChain::Outcome;
    const std::vector all{T::Ahrac, T::Daddy, T::Leap, T::Ransac3d};
    TrackerChain chain;
    std::vector<Tracker> ran, working;
    Outcome success = Outcome::Done;
    const auto frame = [&](const std::vector<Tracker>& enabled) {
        ran.clear();
        return chain.run(enabled, [&](Tracker tracker) {
            ran.push_back(tracker);
            return std::find(working.begin(), working.end(), tracker) == working.end() ? Outcome::Failed : success;
        });
    };
    CHECK_FALSE(frame(all));
    CHECK(ran == all);
    working = {T::Leap, T::Ransac3d};
    CHECK(frame(all));
    CHECK(ran == std::vector{T::Ahrac, T::Daddy, T::Leap});
    CHECK(frame(all));
    CHECK(ran == std::vector{T::Leap});
    working = {T::Daddy};
    CHECK(frame(all));
    CHECK(ran == std::vector{T::Leap, T::Ransac3d, T::Ahrac, T::Daddy});
    // The user turned trackers off since
    CHECK(frame({T::Daddy}));
    CHECK_FALSE(frame({}));

    working = {T::Ransac3d};
    success = Outcome::DoneRestart;
    CHECK(frame(all));
    CHECK(frame(all));
    CHECK(ran == all);
}

// ---- Numbers

TEST_CASE("frame rate and delay are those of the last 3 seconds") {
    TrackingMetrics metrics;
    metrics.record(100.0, 99.99);
    CHECK(metrics.fps() == 0.0);
    CHECK(metrics.latency_ms() == doctest::Approx(10.0));
    for (int i = 1; i <= 400; ++i) metrics.record(100.0 + i * 0.01, 100.0 + i * 0.01 - 0.02);
    CHECK(metrics.fps() == doctest::Approx(100.0));
    CHECK(metrics.latency_ms() == doctest::Approx(20.0));  // the first one is too old
    // A clock gone wrong, and a frame without a time
    metrics.record(104.01, 50.0);
    metrics.record(104.02, 105.0);
    metrics.record(104.03, std::nullopt);
    CHECK(metrics.latency_ms() == doctest::Approx(20.0));
}

TEST_CASE("the user's gaze multiplier stays within the avatar's range") {
    CHECK(scale_gaze(0.5, 1.4) == doctest::Approx(0.7));
    CHECK(scale_gaze(-0.9, 2.0) == -1.0);
    CHECK(std::isnan(scale_gaze(NAN, 1.0)));
}

TEST_CASE("the pupil size for its dilation comes from the tracker that measured it") {
    using O = EyeInfoOrigin;
    CHECK(dilation_axes(O::Ransac, {30, 12}, 7) == cv::Size2d(30, 12));
    CHECK(dilation_axes(O::Hsrac, {30, 12}, 7) == cv::Size2d(30, 12));
    CHECK(dilation_axes(O::Ransac, {30, 0}, 7) == cv::Size2d(14, 14));
    CHECK(dilation_axes(O::Leap, {30, 12}, 7) == cv::Size2d(14, 14));  // left over from another tracker
    CHECK(dilation_axes(O::Leap, {}, 0.4) == cv::Size2d(20, 20));
    CHECK(dilation_filter_samples(90, 10) == 900);
    CHECK(dilation_filter_samples(0, 10) == 600);
    CHECK(dilation_filter_samples(20, 0) == 30);
}

// ---- Frames

TEST_CASE("with NEXT a frame sends the brow and the eye, without a crop area") {
    Rig rig(kNext);
    EyeProcessor eye(EyeId::Left, rig.store, rig.frames, rig.osc, rig.deps);
    eye.process({pupil_picture(), 1, 90.0, rig.now - 0.01});
    const auto sent = rig.sent();
    REQUIRE(sent.size() == 2);
    const auto* brow = std::get_if<EyebrowMessage>(&sent[0]);
    const auto* info = std::get_if<EyeInfoMessage>(&sent[1]);
    REQUIRE((brow && info));
    CHECK((brow->eye == EyeId::Left && info->eye == EyeId::Left));
    CHECK(brow->brow == info->info.eyebrow);
    CHECK(info->info.capture_ts == rig.now - 0.01);
    CHECK(eye.output_latency_ms() == doctest::Approx(10.0));
}

TEST_CASE("frames that can't be tracked send nothing") {
    Rig rig(kAhrac);
    const CameraFrame frame{pupil_picture(), 1, 90.0, rig.now};
    EyeProcessor eye(EyeId::Left, rig.store, rig.frames, rig.osc, rig.deps);
    rig.store.edit([](Config& config) { set_roi(config.left_eye, {}); });
    eye.process(frame);  // the user has not drawn the crop area
    CHECK(rig.sent().empty());
    rig.store.edit([](Config& config) { set_roi(config.left_eye, {40, 40, 160, 160}); });
    models_paused_for_recording().set();
    eye.process(frame);
    CHECK(rig.sent().empty());
    models_paused_for_recording().clear();
    rig.store.edit([](Config& config) { config.left_eye.capture_source = "hmd://left"; });
    eye.process(frame);  // a Quest's passes need NEXT
    CHECK(rig.sent().empty());
    rig.store.edit([](Config& config) { config.left_eye.capture_source = "clip.mp4"; });
    eye.process(frame);
    const auto sent = rig.sent();
    REQUIRE(sent.size() == 1);
    CHECK(std::isnan(std::get<EyeInfoMessage>(sent[0]).info.eyebrow));  // only NEXT has one
}

TEST_CASE("in Bigscreen mode each eye starts with its half of the picture, until the user draws a crop area") {
    Rig rig(kAhrac);
    rig.store.update({{"gui_setup_mode", "bigscreen"}});
    cv::Mat both;
    cv::hconcat(pupil_picture(), pupil_picture(), both);
    // The ROI of a camera used before
    rig.store.edit([](Config& config) {
        set_roi(config.left_eye, {10, 10, 50, 50});
        set_roi(config.right_eye, {10, 10, 50, 50});
    });
    EyeProcessor left(EyeId::Left, rig.store, rig.frames, rig.osc, rig.deps), right(EyeId::Right, rig.store, rig.frames, rig.osc, rig.deps);
    left.process({both, 1, 90.0, rig.now});
    right.process({both, 1, 90.0, rig.now});
    ConfigStore saved(rig.dir.path);
    saved.load();
    CHECK(roi_of(saved.get()->left_eye) == cv::Rect(0, 0, 240, 240));
    CHECK(roi_of(saved.get()->right_eye) == cv::Rect(240, 0, 240, 240));
    rig.store.edit([](Config& config) { set_roi(config.left_eye, {40, 40, 100, 100}); });
    left.process({both, 2, 90.0, rig.now});
    CHECK(roi_of(rig.store.get()->left_eye) == cv::Rect(40, 40, 100, 100));
}

TEST_CASE("the preview waits until it was taken, and is made 60 times a second at most") {
    Rig rig(kNext);
    EyeProcessor eye(EyeId::Left, rig.store, rig.frames, rig.osc, rig.deps);
    CHECK_FALSE(eye.take_preview());
    const cv::Mat picture = pupil_picture();
    eye.process({picture, 1, 90.0, rig.now});
    rig.now += 1;
    eye.process({cv::Mat(240, 240, CV_8UC3, cv::Scalar::all(0)), 2, 90.0, rig.now});
    const auto preview = eye.take_preview();
    REQUIRE(preview);
    CHECK(preview->picture.size() == cv::Size(kPreviewSize, kPreviewSize));
    CHECK(preview->picture.at<uchar>(2, 2) == 170);  // still the first frame
    CHECK(preview->info.info_type == EyeInfoOrigin::Next);
    CHECK_FALSE(eye.take_preview());
    for (const auto& [seconds, made] : {std::pair{0.1, true}, {0.005, false}, {0.02, true}}) {
        rig.now += seconds;
        eye.process({picture, 3, 90.0, rig.now});
        CHECK(eye.take_preview().has_value() == made);
    }
    CHECK(eye.raw_frame().data == picture.data);
}

TEST_CASE("a pupil tracker's recenter shows the dot in the headset for its eye") {
    Rig rig(kAhrac);
    set_sound_hook([](const auto&) {});
    rig.store.update({{"gui_use_overlay_cal", true}});
    rig.store.edit([](Config& config) {
        set_roi(config.right_eye, {0, 0, 240, 240});
        config.eye_display_id = EyeId::Right;
    });
    std::vector<EyeId> shown;
    rig.deps.center_overlay = [&](CalibrationEye& eye) { shown.push_back(eye.eye_id()); };
    EyeProcessor eye(EyeId::Right, rig.store, rig.frames, rig.osc, rig.deps);
    calibration_state::request_recenter(rig.store, [](double, auto) {});
    for (int i = 0; i < 4; ++i, rig.now += 0.15) eye.process({pupil_picture(), i, 90.0, rig.now});
    CHECK_FALSE(rig.store.get()->settings.gui_recenter_eyes);
    CHECK(shown == std::vector{EyeId::Right});
    set_sound_hook({});
}

// ---- The loop

TEST_CASE("the loop goes on after a frame that fails, takes the newest frame, and ends when asked to") {
    Rig rig(kNext);
    rig.store.update({{"gui_max_tracking_speed", 0}});
    rig.deps.clock = now_s;
    std::atomic<int> runs = 0;
    rig.model->answer = [&]() -> std::vector<float> {
        if (++runs == 1) throw std::runtime_error("device lost");
        return {0.5f, 0.8f, 0, 0.2f, 0.1f};
    };
    EyeProcessor eye(EyeId::Left, rig.store, rig.frames, rig.osc, rig.deps);
    rig.frames->push_latest({pupil_picture(), 1, 90.0, now_s()});
    Event cancelled;
    std::thread thread([&] { eye.run(cancelled); });
    const double deadline = now_s() + 10;
    while (runs == 0 && now_s() < deadline) sleep_s(0.001);
    const double ts = now_s();
    rig.frames->push_latest({pupil_picture(), 3, 90.0, ts});
    std::optional<EyeInfoMessage> info;
    while (!info && now_s() < deadline) {
        const auto message = rig.osc.pop_for(0.1);
        if (message && std::holds_alternative<EyeInfoMessage>(*message)) info = std::get<EyeInfoMessage>(*message);
    }
    cancelled.set();
    thread.join();
    REQUIRE(info);
    CHECK(info->info.capture_ts == ts);
    CHECK(now_s() < deadline);
}

TEST_CASE("the loop keeps to the user's tracking speed") {
    Rig rig(kNext);
    rig.store.update({{"gui_max_tracking_speed", 10}});
    rig.deps.clock = now_s;
    EyeProcessor eye(EyeId::Left, rig.store, rig.frames, rig.osc, rig.deps);
    Event cancelled;
    std::thread thread([&] { eye.run(cancelled); });
    std::vector<double> captured;
    const double start = now_s();
    while (now_s() - start < 0.65) {
        rig.frames->push_latest({pupil_picture(), 1, 500.0, now_s()});
        sleep_s(0.002);
        for (const OscMessage& message : rig.sent())
            if (const auto* info = std::get_if<EyeInfoMessage>(&message)) captured.push_back(*info->info.capture_ts);
    }
    cancelled.set();
    thread.join();
    REQUIRE(captured.size() >= 2);
    CHECK(captured.size() <= 7);
    // It waits before it takes a frame, not with one
    CHECK(eye.output_latency_ms() < 80);
}

TEST_CASE("waits that end late do not slow the tracking") {
    Rig rig(kNext);
    rig.store.update({{"gui_max_tracking_speed", 20}});
    rig.deps.clock = [] { return 2 * now_s(); };  // every wait takes twice as long as asked for
    EyeProcessor eye(EyeId::Left, rig.store, rig.frames, rig.osc, rig.deps);
    Event cancelled;
    std::thread thread([&] { eye.run(cancelled); });
    std::size_t tracked = 0;
    const double start = rig.deps.clock();
    while (rig.deps.clock() - start < 2) {
        rig.frames->push_latest({pupil_picture(), 1, 500.0, rig.deps.clock()});
        sleep_s(0.002);
        for (const OscMessage& message : rig.sent()) tracked += std::holds_alternative<EyeInfoMessage>(message);
    }
    const double took = rig.deps.clock() - start;
    cancelled.set();
    thread.join();
    CHECK(tracked > 0.7 * 20 * took);  // half of 20 a second when the delays add up
    CHECK(tracked <= 20 * took + 2);
}
