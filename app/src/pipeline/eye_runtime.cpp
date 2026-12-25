#include "pipeline/eye_runtime.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <mutex>
#include <thread>

#include "camera/quest_link.hpp"
#include "core/calibration_state.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "next/quest_next.hpp"
#include "pipeline/roi_crop.hpp"
#include "platform/sound.hpp"

namespace etvr {
namespace {

const log::Logger logger("eye_runtime");

std::string_view psvr2_status_key(Psvr2Problem problem) {
    switch (problem) {
        case Psvr2Problem::None: break;
        case Psvr2Problem::NotSupported: return "camera.status_psvr2_windows_only";
        case Psvr2Problem::NoToolkit: return "camera.status_psvr2_no_toolkit";
        case Psvr2Problem::NotRunning: return "camera.status_psvr2_not_running";
        case Psvr2Problem::Blocked: return "camera.status_psvr2_blocked";
        case Psvr2Problem::NoPictures: return "camera.status_psvr2_no_pictures";
        case Psvr2Problem::Incompatible: return "camera.status_psvr2_incompatible";
    }
    return "";
}

}  // namespace

// ---- Status line

std::string_view eye_status_key(const EyeStatusInput& in) {
    if (!has_source(in.source)) return "camera.status_no_camera";
    if (is_quest_source(in.source)) {
        if (!in.next) return "camera.status_quest_needs_next";
        if (in.camera != CameraState::Connected) return "camera.status_quest_waiting";
        return in.quest_model_mismatch ? "camera.status_quest_model" : "camera.status_quest_tracking";
    }
    const bool frame = is_frame_capture_source(in.source);
    if (in.camera == CameraState::Connecting) {
        if (frame && in.frame_eyes.waiting) return "camera.status_frame_waiting";
        return in.usb_conflict ? "camera.status_usb_conflict" : "camera.status_connecting";
    }
    if (in.camera == CameraState::Disconnected) {
        if (frame && in.frame_eyes.eye_tracking_off) return "camera.status_frame_eye_tracking_off";
        if (frame && in.frame_eyes.not_ready) return "camera.status_frame_not_ready";
        if (const auto psvr2 = psvr2_status_key(in.psvr2); !psvr2.empty()) return psvr2;
        return in.usb_conflict ? "camera.status_usb_conflict" : "camera.status_reconnecting";
    }
    if (!in.has_roi && !in.next) return "camera.status_awaiting_crop";
    return in.calibrating ? "camera.status_calibration" : "";
}

std::string format_fps(double fps) { return fmt::format("{:.0f} FPS", std::nearbyint(fps)); }

std::string format_latency(double latency_ms) {
    return latency_ms < 10.0 ? fmt::format("{:.1f} ms lat", latency_ms) : fmt::format("{:.0f} ms lat", latency_ms);
}

// ---- One eye

struct EyeRuntime::Impl {
    // One start: its threads begin once those of the start before have ended
    struct Run {
        const Camera* source = nullptr;  // start_shared's camera, nullptr for the eye's own
        std::shared_ptr<Run> before;     // set while that one may still be busy
        Event cancelled;
        std::atomic<bool> running = false;
        std::atomic<bool> tracks = true, captures = true;  // the thread is not done
        Event ended;                                       // both are
        bool given_up = false;                             // stop() has waited for it already
        std::thread tracking, capture;

        void join() {
            if (tracking.joinable()) tracking.join();
            if (capture.joinable()) capture.join();
        }
    };

    Impl(EyeId eye, ConfigStore& store, OscQueue& osc, EyeRuntimeDeps deps)
        : eye(eye), store(store), processor(eye, store, frames, osc, std::move(deps.processor)),
          camera(store, eye, frames, std::move(deps.camera)) {}

    ~Impl() {
        request_stop();
        for (const auto& run : runs) run->join();
    }

    void start(Camera* source) {
        std::lock_guard lock(mutex);
        forget_ended();
        const std::shared_ptr<Run> before = runs.empty() ? nullptr : runs.back();
        if (before && !before->cancelled.is_set()) {
            if (before->running || before->source == source) return;
            before->cancelled.set();
        }
        if (shared_camera && shared_camera != source) shared_camera->remove_extra_output(frames);
        shared_camera = source;
        frames->clear();  // what the last run left behind may be from another camera, or hours old
        if (source) source->add_extra_output(frames);

        const auto run = std::make_shared<Run>();
        run->source = source;
        run->before = before;
        run->captures = source == nullptr;
        if (before) logger.warning("Previous {} worker still running; deferring start until it exits", static_cast<int>(eye));
        else run->running = true;
        runs.push_back(run);
        const char* side = eye == EyeId::Left ? "Left" : "Right";
        run->tracking = std::thread([this, run = run.get(), side] {
            log::set_thread_name(fmt::format("Tracking{}", side));
            if (may_begin(*run)) {
                if (run->before) frames->clear();  // it went on until now
                processor.run(run->cancelled);
            }
            finish(*run, run->tracks);
        });
        if (source) return;
        run->capture = std::thread([this, run = run.get(), side] {
            log::set_thread_name(fmt::format("Camera{}", side));
            if (may_begin(*run)) camera.run(run->cancelled);
            finish(*run, run->captures);
        });
    }

    static bool may_begin(Run& run) {
        if (run.before) {
            while (!run.before->ended.wait_for(1.0)) {
            }
        }
        if (run.cancelled.is_set()) return false;
        run.running = true;
        return true;
    }

    static void finish(Run& run, std::atomic<bool>& busy) {
        busy = false;
        if (!run.tracks && !run.captures) run.ended.set();
    }

    void forget_ended() {
        while (!runs.empty() && runs.front()->ended.is_set()) {
            runs.front()->join();
            runs.front()->before.reset();
            runs.pop_front();
        }
    }

    bool started() const {
        std::lock_guard lock(mutex);
        return !runs.empty() && runs.back()->running && !runs.back()->cancelled.is_set();
    }

    void request_stop() {
        {
            std::lock_guard lock(mutex);
            if (!runs.empty()) runs.back()->cancelled.set();
        }
        if (shared_camera) shared_camera->remove_extra_output(frames);
        shared_camera = nullptr;
        camera.set_extra_outputs({});
    }

    void stop(double timeout_s, bool warn) {
        request_stop();
        std::shared_ptr<Run> last;
        {
            std::lock_guard lock(mutex);
            if (!runs.empty()) last = runs.back();
        }
        if (!last || !last->running || last->given_up) return;
        if (!last->ended.wait_for(timeout_s)) {
            last->given_up = true;
            if (warn && last->tracks) logger.warning("Tracking thread ({}) did not exit within timeout", static_cast<int>(eye));
            if (warn && last->captures) logger.warning("Camera thread ({}) did not exit within timeout", static_cast<int>(eye));
            return;
        }
        std::lock_guard lock(mutex);
        forget_ended();
    }

    Camera& source_camera() { return shared_camera ? *shared_camera : camera; }

    CameraState state() { return started() ? source_camera().status() : CameraState::Connecting; }

    const EyeId eye;
    ConfigStore& store;
    const std::shared_ptr<FrameQueue> frames = std::make_shared<FrameQueue>(2);
    const std::shared_ptr<FrameQueue> roi_frames = std::make_shared<FrameQueue>(2);
    EyeProcessor processor;
    Camera camera;
    Camera* shared_camera = nullptr;  // UI thread
    bool roi_mode = false;            // UI thread

    mutable std::mutex mutex;
    std::deque<std::shared_ptr<Run>> runs;  // the newest last; the others were cancelled and are still busy
};

EyeRuntime::EyeRuntime(EyeId eye, ConfigStore& store, OscQueue& osc, EyeRuntimeDeps deps)
    : impl_(std::make_unique<Impl>(eye, store, osc, std::move(deps))) {}
EyeRuntime::~EyeRuntime() = default;

EyeId EyeRuntime::eye_id() const { return impl_->eye; }
EyeProcessor& EyeRuntime::processor() { return impl_->processor; }
Camera& EyeRuntime::camera() { return impl_->source_camera(); }

void EyeRuntime::start() { impl_->start(nullptr); }
void EyeRuntime::start_shared(EyeRuntime& source) { impl_->start(&source.impl_->camera); }
bool EyeRuntime::started() const { return impl_->started(); }
void EyeRuntime::request_stop() { impl_->request_stop(); }
void EyeRuntime::stop(double timeout_s, bool warn) { impl_->stop(timeout_s, warn); }

// ---- For the UI

std::optional<CameraState> EyeRuntime::camera_state() const {
    if (!has_source(impl_->store.get()->eye(impl_->eye).capture_source)) return std::nullopt;
    return impl_->state();
}

EyeReadout EyeRuntime::readout() const {
    const ConfigPtr config = impl_->store.get();
    const CameraConfig& settings = config->eye(impl_->eye);
    const Camera& camera = impl_->source_camera();
    EyeStatusInput in;
    in.source = settings.capture_source;
    in.camera = impl_->state();
    in.next = next_selected(config->settings);
    in.has_roi = !roi_of(settings).empty();
    in.calibrating = impl_->processor.calibration_running();
    in.usb_conflict = camera.usb_conflict();
    in.psvr2 = camera.psvr2_problem();
    const bool quest = is_quest_source(in.source);
    if (quest) in.quest_model_mismatch = quest_model_mismatch();
    if (is_frame_capture_source(in.source)) in.frame_eyes = FrameEyeService::shared().state();

    EyeReadout out;
    out.status_key = eye_status_key(in);
    if (out.status_key.empty()) {
        out.fps = impl_->processor.output_fps();
        out.latency_ms = impl_->processor.output_latency_ms();
    }
    const bool lacks_crop = has_source(in.source) && !quest && !in.next && !in.has_roi;
    out.needs_crop = lacks_crop && !impl_->roi_mode;
    out.show_output = has_source(in.source) && !lacks_crop && (!quest || in.camera == CameraState::Connected);
    return out;
}

std::optional<EyePreview> EyeRuntime::take_preview() { return impl_->processor.take_preview(); }

void EyeRuntime::set_roi_mode(bool on) {
    if (on != impl_->roi_mode) logger.info("Moving to {} mode", on ? "ROI" : "tracking");
    impl_->roi_mode = on;
    if (on) {
        impl_->source_camera().add_extra_output(impl_->roi_frames);
        return;
    }
    impl_->source_camera().remove_extra_output(impl_->roi_frames);
    impl_->roi_frames->clear();
}

bool EyeRuntime::in_roi_mode() const { return impl_->roi_mode; }

std::optional<cv::Mat> EyeRuntime::take_roi_frame() {
    auto frame = impl_->roi_frames->try_pop_newest();
    if (!frame) return std::nullopt;
    return std::move(frame->image);
}

bool EyeRuntime::take_uvc_rebind() { return impl_->camera.take_uvc_rebind(); }

// ---- Calibration

bool EyeRuntime::calibrating() const {
    return calibration_state::overlay_run() || impl_->processor.calibration_running() || impl_->processor.ellipse_sampling();
}

void EyeRuntime::recenter_eyes() {
    if (calibrating()) {
        // The eyes are on a dot, not straight ahead
        logger.info("Recenter ignored: a calibration is running.");
        return;
    }
    calibration_state::request_recenter(impl_->store);
}

void EyeRuntime::osc_recenter(const OscArgs& args) {
    if (single_bool(args).value_or(false)) recenter_eyes();
}

void EyeRuntime::recalibrate_eyes() {
    impl_->processor.start_calibration();
    play_sound(paths::resource("assets/audio/start.wav"));
}

}  // namespace etvr
