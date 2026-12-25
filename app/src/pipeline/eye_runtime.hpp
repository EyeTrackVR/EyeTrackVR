// One eye at work: its camera thread and tracking thread, started and stopped together, and what the UI shows of them
// (the half of camera_widget.py without widgets)
#pragma once
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <opencv2/core.hpp>

#include "camera/camera.hpp"
#include "camera/frame_eye.hpp"
#include "camera/psvr2_toolkit.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"
#include "osc/osc_codec.hpp"
#include "osc/osc_message.hpp"
#include "pipeline/eye_processor.hpp"

namespace etvr {

// ---- Status line ----

struct EyeStatusInput {
    CaptureSource source;
    CameraState camera = CameraState::Connecting;
    bool next = false;                  // next_selected
    bool has_roi = true;                // the stored ROI is not empty
    bool calibrating = false;           // an on-screen calibration runs
    bool usb_conflict = false;          // Camera::usb_conflict
    bool quest_model_mismatch = false;  // next/quest_next
    Psvr2Problem psvr2 = Psvr2Problem::None;
    FrameEyeService::State frame_eyes;
};
// The lang key of what the eye is doing ("camera.status_..."), or "" while it simply tracks: then show the numbers
std::string_view eye_status_key(const EyeStatusInput& in);

std::string format_fps(double fps);              // "60 FPS"
std::string format_latency(double latency_ms);   // "4.2 ms lat", without a decimal from 10 ms

// What the UI shows under an eye's picture
struct EyeReadout {
    std::string_view status_key;  // eye_status_key
    std::optional<double> fps;    // both only while status_key is ""
    std::optional<double> latency_ms;
    bool show_output = false;  // the picture and gaze plot make sense now. What was drawn last stays until this turns false
    bool needs_crop = false;   // show the "set the crop" message instead. Never in Cropping mode or with a Quest
};

// ---- Taking a camera's frames ----

// While it lives, the frames of a camera also go into a queue of its own. Any thread, one at a time.
// Stopping the camera's eye takes the queue off: no frames come any more
class FrameTap {
public:
    // camera must outlive this
    explicit FrameTap(Camera& camera, std::size_t size = 1) : camera_(camera), queue_(std::make_shared<FrameQueue>(size)) {
        camera_.add_extra_output(queue_);
    }
    ~FrameTap() { camera_.remove_extra_output(queue_); }
    FrameTap(const FrameTap&) = delete;
    FrameTap& operator=(const FrameTap&) = delete;

    std::optional<CameraFrame> take() { return queue_->try_pop_newest(); }  // drops the older ones. Never blocks

private:
    Camera& camera_;
    std::shared_ptr<FrameQueue> queue_;
};

// ---- One eye ----

struct EyeRuntimeDeps {
    CameraDeps camera;
    EyeProcessorDeps processor;
};

// Its processor and camera objects live as long as it does; start and stop only end and begin their threads.
// Functions are for the UI thread unless they say "any thread"
class EyeRuntime {
public:
    // eye: Left or Right. store and osc must outlive this. Starts nothing
    EyeRuntime(EyeId eye, ConfigStore& store, OscQueue& osc, EyeRuntimeDeps deps = {});
    // Stops and waits for every thread, however long the camera driver takes. At app exit use stop() with a timeout and end the
    // process instead
    ~EyeRuntime();
    EyeRuntime(const EyeRuntime&) = delete;
    EyeRuntime& operator=(const EyeRuntime&) = delete;

    EyeId eye_id() const;          // any thread
    EyeProcessor& processor();     // any thread. Also the CalibrationEye for the calibration runs
    // The camera that delivers this eye's frames now: its own, or that of the source of start_shared
    Camera& camera();

    // ---- Start and stop ----

    // Does nothing while started. When a thread of the run before still hangs in a driver, it starts once that has ended, and
    // not at all after a stop or another start in between: an eye never has two camera loops. Never blocks
    void start();
    // As start(), without a camera thread: source's camera feeds this eye too. Both capture_source fields are the same.
    // Start source as well, in any order; stop both together. source must outlive this
    void start_shared(EyeRuntime& source);
    // Any thread. False again after request_stop(), and while a start still waits for an old thread
    bool started() const;
    // Tells the threads to end, without waiting. Takes every extra queue off the eye's own camera (taps, a shared eye)
    void request_stop();
    // request_stop(), then waits up to timeout_s for both threads together. One that is still busy ends by itself later;
    // warn: log it
    void stop(double timeout_s = 5.0, bool warn = true);

    // ---- For the UI ----

    // Of the camera() of this eye. nullopt: no source is set. Connecting too when it has one and is not started
    std::optional<CameraState> camera_state() const;
    // Python asked a started eye only: a stopped one keeps its last texts
    EyeReadout readout() const;
    std::optional<EyePreview> take_preview();  // EyeProcessor::take_preview

    // Cropping mode: the whole camera picture, for RoiEditor. Tracking goes on meanwhile. After a restart of the eye its
    // frames only come again once this is called with true again
    void set_roi_mode(bool on);
    bool in_roi_mode() const;
    std::optional<cv::Mat> take_roi_frame();  // the newest one not taken before, the caller's own. CV_8UC3

    // Camera::take_uvc_rebind of the eye's own camera
    bool take_uvc_rebind();

    // ---- Calibration. Any thread ----

    // The user's eyes follow dots: a stoppable overlay run, this eye's on-screen calibration or the overlay's ellipse run
    bool calibrating() const;
    // Makes where both eyes look now the centre. Ignored (logged) while calibrating
    void recenter_eyes();
    // The gui_osc_recenter_address listener: recenters for a message with the one argument true
    void osc_recenter(const OscArgs& args);
    // Starts the on-screen calibration and plays start.wav. Again while it runs: from the beginning
    void recalibrate_eyes();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
