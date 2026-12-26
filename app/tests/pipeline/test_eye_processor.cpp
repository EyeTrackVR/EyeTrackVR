// The eye processor around its trackers: which one runs, the frames it takes or leaves, and what it hands out
#include <algorithm>
#include <opencv2/imgproc.hpp>
#include <random>
#include <thread>

#include "../next/next_helpers.hpp"
#include "camera/frame_eye.hpp"
#include "core/calibration_state.hpp"
#include "next/next_smooth.hpp"
#include "pipeline/eye_processor.hpp"
#include "pipeline/roi_crop.hpp"
#include "platform/private_files.hpp"
#include "platform/sound.hpp"

using namespace etvr;

namespace {

cv::Mat pupil_picture() {
    cv::Mat out(240, 240, CV_8UC3, cv::Scalar::all(170));
    cv::circle(out, {120, 120}, 30, cv::Scalar::all(20), cv::FILLED);
    return out;
}

struct Rig {
    private_files::TempDir dir{"etvr-pipeline-"};
    ConfigStore store{dir.path()};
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
        deps.next.runner = [this](const std::string&, bool, EyeId eye) {
            return std::make_unique<NextRunner>(
                eye, NextSession("models/NEXT_TEST.onnx", std::make_unique<next_test::FakeSession>(model)), deps.clock);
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

// Feeds the limit with a camera's frames for 100 s
struct LimitRun {
    struct Tracked {
        double at, captured;
    };
    std::vector<Tracked> tracked;
    double rate = 0, usual_wait_ms = 0;  // 95 % of the frames wait less
    int most_a_second = 0, held_up = 0;

    LimitRun(double camera_fps, int max_hz, double jitter_s, double stall_every_s = 1e9, int burst = 1, bool spaced = false) {
        std::mt19937 rng(3);
        std::uniform_real_distribution<double> late(0, 1);
        std::vector<double> arrivals, waits_ms;
        for (int i = 0; i < 100 * camera_fps; ++i) {
            // A burst comes with its last frame, 1 ms between them
            double at = (i / burst * burst + burst - 1) / camera_fps + i % burst * 0.001 + jitter_s * late(rng);
            // A break of 100 ms, then all of its frames
            if (const double in_stall = std::fmod(at, stall_every_s); at > stall_every_s && in_stall < 0.1) at += 0.1 - in_stall;
            arrivals.push_back(std::max(at, arrivals.empty() ? 0 : arrivals.back() + 1e-4));
        }
        TrackingLimit limit;
        for (std::size_t i = 0; i < arrivals.size(); ++i) {
            const auto newest_by = [&](double time) {
                while (i + 1 < arrivals.size() && arrivals[i + 1] <= time) ++i;
            };
            double now = arrivals[i];
            if (const auto early = limit.early(now, max_hz, spaced)) {
                now += early->pause;
                newest_by(now);
                if (early->for_next > 0) {
                    const double end = now + early->for_next;
                    const bool came = i + 1 < arrivals.size() && arrivals[i + 1] <= end;
                    now = came ? arrivals[++i] : end;
                    if (!came) limit.none_came(now);
                }
            }
            limit.track(now, max_hz);
            held_up += now > arrivals[i];
            waits_ms.push_back((now - arrivals[i]) * 1000);
            tracked.push_back({now, static_cast<double>(i) / camera_fps});
        }
        rate = static_cast<double>(tracked.size() - 1) / (tracked.back().at - tracked.front().at);
        std::sort(waits_ms.begin(), waits_ms.end());
        usual_wait_ms = waits_ms[waits_ms.size() * 95 / 100];
        for (std::size_t first = 0, last = 0; last < tracked.size(); ++last) {
            while (tracked[last].at - tracked[first].at >= 1) ++first;
            most_a_second = std::max(most_a_second, static_cast<int>(last - first) + 1);
        }
    }
};

TEST_CASE("the tracking speed limit holds up no frame, and keeps to its speed on average") {
    for (const double fps : {60.0, 60.5, 62.0, 75.0, 90.0, 120.0, 200.0}) {
        CAPTURE(fps);
        const LimitRun run(fps, 60, 0.002);
        CHECK(run.rate > 59);
        CHECK(run.rate < 60.05);
        CHECK(run.most_a_second <= 62);
        CHECK(run.held_up <= 1);  // the very last one, as no other follows
    }
    CHECK(LimitRun(30, 60, 0.005).rate == doctest::Approx(30).epsilon(0.01));
    CHECK(LimitRun(90, 0, 0.002).rate == doctest::Approx(90).epsilon(0.01));
    // The frames of a break come at once: not all of them count
    const LimitRun stalls(120, 60, 0.002, 1.0);
    CHECK(stalls.rate > 53);
    CHECK(stalls.rate < 60);
    CHECK(stalls.most_a_second <= 62);
}

TEST_CASE("frames that arrive in pairs are tracked at once, those of larger bursts when they are due") {
    const LimitRun pairs(60, 60, 0.002, 1e9, 2);
    CHECK(pairs.rate > 59);
    CHECK(pairs.usual_wait_ms == 0);
    CHECK(LimitRun(62, 60, 0.002, 1e9, 2).usual_wait_ms < 17);
    const LimitRun triples(60, 60, 0.002, 1e9, 3);
    CHECK(triples.rate > 58);
    CHECK(triples.usual_wait_ms < 17);
    CHECK(LimitRun(120, 60, 0.002, 1e9, 3).rate > 58);
}

TEST_CASE("NEXT does not take a lid that follows the gaze for a blink when frames arrive in pairs") {
    const LimitRun pairs(60, 60, 0.002, 1e9, 2, true);
    CHECK(pairs.rate > 59);
    CHECK(pairs.usual_wait_ms < 17);
    Smoother smoother;
    int held = 0;
    for (const auto& [at, captured] : pairs.tracked) {
        // Down and up again about once a second, 2.5 of a fully open lid per second
        const double t = std::fmod(captured, 1.0137), down = std::clamp(2.5 * (t < 0.5 ? t : 0.64 - t), 0.0, 0.35);
        const double lid = 0.95 - down, y = -down;
        smoother(at, {0, lid, 0, 0, lid, 0, 0, y, 0, y, 0, y});
        held += smoother.trust()[0] == 0;
    }
    CHECK(held < 0.02 * static_cast<double>(pairs.tracked.size()));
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
    ConfigStore saved(rig.dir.path());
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
    double rate = 0;
    // Again when a busy machine made the waits even longer
    for (int attempt = 0; attempt < 5 && rate <= 0.6 * 20; ++attempt) {
        std::size_t tracked = 0;
        const double start = rig.deps.clock();
        while (rig.deps.clock() - start < 2) {
            rig.frames->push_latest({pupil_picture(), 1, 500.0, rig.deps.clock()});
            sleep_s(0.002);
            for (const OscMessage& message : rig.sent()) tracked += std::holds_alternative<EyeInfoMessage>(message);
        }
        const double took = rig.deps.clock() - start;
        rate = static_cast<double>(tracked) / took;
        CHECK(tracked <= 20 * took + 2);
    }
    cancelled.set();
    thread.join();
    CHECK(rate > 0.6 * 20);  // half of 20 a second when the delays add up
}
