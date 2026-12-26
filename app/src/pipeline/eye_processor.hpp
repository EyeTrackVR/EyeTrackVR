// One eye's tracking: takes camera frames, runs the enabled trackers and sends the result to the OSC queue
// (eye_processor.py). NEXT's part is in next_processing.hpp, the ROI cut in roi_crop.hpp
#pragma once
#include <cstddef>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <opencv2/core.hpp>

#include "camera/camera.hpp"
#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"
#include "core/sync.hpp"
#include "osc/osc_message.hpp"
#include "pipeline/calibration_eye.hpp"
#include "pipeline/next_processing.hpp"
#include "trackers/onnx_runtime.hpp"

namespace etvr {

// ---- Which trackers run ----

enum class Tracker { Ahrac, Daddy, Next, Leap, Ransac3d };
std::vector<Tracker> enabled_trackers(const Settings& settings);  // in the order they are tried
// For the setup wizard's summary: "NEXT", "LEAP", "DADDY", "AHRAC" or "RANSAC3D", the first enabled one. "NEXT" when none is
std::string_view tracker_name(const Settings& settings);

// Picks the tracker of each frame. A tracker that fails hands the frame to the next enabled one, round to the first again,
// each at most once. The one that worked goes first on the next frame. One thread
class TrackerChain {
public:
    enum class Outcome {
        Done,
        Failed,
        DoneRestart,  // worked, but the next frame starts at the first tracker again (RANSAC 3D and AHRAC)
    };
    // track may throw: then the same tracker goes first on the next frame. False when all failed or none is enabled
    bool run(const std::vector<Tracker>& enabled, const std::function<Outcome(Tracker)>& track);

private:
    std::size_t first_ = 0;
};

// ---- Numbers ----

// Tracked frames per second and camera-to-output delay over the last 3 s. One thread
class TrackingMetrics {
public:
    static constexpr double kWindowS = 3.0;

    // A frame was tracked. now, capture_ts: now_s(). A delay outside 0..10 s is not counted
    void record(double now, std::optional<double> capture_ts);
    double fps() const { return fps_; }                // 0 before the second frame
    double latency_ms() const { return latency_ms_; }  // 0 before the first sample. Both keep their value when frames stop

private:
    std::deque<double> times_;
    std::deque<std::pair<double, double>> latencies_;  // (when, ms)
    double fps_ = 0.0;
    double latency_ms_ = 0.0;
};

// Keeps the tracking at max_hz on average, 0 for no limit. A camera of about that speed delivers now a little early, now a
// little late, and its frames must not wait for that. One that comes much too early is left out for the next one, which is
// fresher than the same one after a wait. When no next one comes in time, as with frames that arrive in bursts, none is waited
// for for a while. Two frames that arrive together after a break are both tracked, unless spaced is set: then the second one
// waits for as long as between two frames. NEXT needs that: its smoother takes a lid that moves a whole frame's way in less
// time for a blink, and holds the gaze. Times are of one clock, in seconds. One thread
class TrackingLimit {
public:
    struct Early {
        double pause;     // no frame before that is wanted
        double for_next;  // then how long to wait for the next frame, may be 0. Without one the newest so far is tracked
    };
    // For a frame that is there now. Empty: track it
    std::optional<Early> early(double now, int max_hz, bool spaced);
    void none_came(double now) { no_patience_until_ = now + kNoPatienceS; }  // for_next passed without a frame
    void track(double now, int max_hz);                                      // one is tracked now

private:
    // In shares of the time between two frames
    static constexpr double kEarly = 0.3;
    static constexpr double kPatience = 1.3;
    static constexpr double kCredit = 1.0;    // what the first frame after a break may make up for
    static constexpr double kTogether = 0.5;  // frames closer than this arrived together
    static constexpr double kNoPatienceS = 1.0;

    static constexpr double kNever = -std::numeric_limits<double>::infinity();
    double due_ = kNever;       // when the last one should have come
    double last_ = kNever;      // when it was tracked, or would have been had its wait not ended late
    double planned_ = -kNever;  // when a wait of early() ends
    double no_patience_until_ = kNever;
};

// The user's gaze multiplier: value * scale, kept in -1..1. NaN stays NaN
double scale_gaze(double value, double scale);
// Pupil axes in pixels for EllipseBasedPupilDilation. measured counts for RANSAC 3D and AHRAC only, and when both are above
// 0.001; else the diameter of radius, which is 10 when below 1
cv::Size2d dilation_axes(EyeInfoOrigin tracker, cv::Size2d measured, double radius);
// Its filter window in frames: the calibration duration at the camera's rate (60 when fps is not above 0), at least 30
int dilation_filter_samples(double fps, double calibration_duration_s);

// ---- One eye ----

inline constexpr int kPreviewSize = 150;

struct EyePreview {
    cv::Mat picture;  // CV_8UC1, kPreviewSize square: what the tracker saw, with its drawings. The receiver's own
    EyeInfo info;     // as sent, without capture_ts, dfr_x and dfr_y
};

struct EyeProcessorDeps {
    // Shows the centre dot in the headset when a recenter ends with gui_use_overlay_cal on (OverlayRuns::start_center).
    // Called on the tracking thread: it must return at once. Empty: no dot
    std::function<void(CalibrationEye& eye)> center_overlay;
    NextModels next = NextModels::real();
    OnnxSessionFactory onnx = create_inference_session;  // for DADDY and LEAP
    std::function<double()> clock = now_s;
};

class EyeProcessor final : public CalibrationEye {
public:
    // eye: Left or Right. frames: filled by a Camera, read only by run(). store and osc must outlive this
    EyeProcessor(EyeId eye, ConfigStore& store, std::shared_ptr<FrameQueue> frames, OscQueue& osc, EyeProcessorDeps deps = {});
    ~EyeProcessor() override;  // run() must have returned
    EyeProcessor(const EyeProcessor&) = delete;
    EyeProcessor& operator=(const EyeProcessor&) = delete;

    // ---- The tracking thread ----

    // Tracks the newest frame, at most gui_max_tracking_speed times a second, until cancelled is set. Then ends the LEAP worker
    // and lets go of the NEXT model. Returns within about 0.1 s of cancelled, except while a model loads or runs. It can run
    // again after it ended. A frame that fails is logged, at most every 5 s, and never ends the loop. Without NEXT it waits
    // while the ROI is empty
    void run(const Event& cancelled);
    // What run() does with one frame, without its speed limit: tracks it and sends an EyeInfoMessage (and with NEXT an
    // EyebrowMessage). Ignores the frame while models_paused_for_recording() is set, and one of a Quest or with an empty ROI
    // without NEXT. The first frame in Bigscreen mode sets the default ROI (roi_crop.hpp) and saves. Loads models on first use.
    // Throws what a tracker throws. For tests: not while run() runs
    void process(CameraFrame frame);

    // ---- Any thread. None blocks for longer than a copy ----

    double output_fps() const;  // see TrackingMetrics
    double output_latency_ms() const;
    // The newest picture not taken before. At most about 60 a second are made, and none until the last one was taken
    std::optional<EyePreview> take_preview();
    // The whole camera frame last tracked, before rotation and ROI: CV_8UC3. Shared: don't draw on it. Empty before the first
    cv::Mat raw_frame() const;

    // The on-screen calibration of the pixel trackers. Starting drops the old samples; it ends by itself after
    // calibration_duration. The caller plays start.wav (EyeRuntime::recalibrate_eyes does both)
    void start_calibration();
    bool calibration_running() const;
    bool ellipse_sampling() const;  // set_ellipse_sampling is on

    // CalibrationEye. fit_ellipse also sets the camera's next_classic_calibration_active to next_active()
    EyeId eye_id() const override;
    bool next_active() const override;
    smartcal::Calibration smart_calibration() const override;
    void set_gaze_fit(const smartcal::Transform& fit) override;
    void set_lid_neutral(double lid) override;
    void set_brow_neutral(double brow) override;
    void clear_smart_calibration() override;
    void start_trace() override;
    std::vector<TraceFrame> stop_trace() override;
    std::vector<TraceFrame> trace(double start = -std::numeric_limits<double>::infinity(),
                                  double end = std::numeric_limits<double>::infinity()) const override;
    std::size_t trace_size() const override;
    void clear_ellipse_samples() override;
    void set_ellipse_sampling(bool on) override;
    std::size_t ellipse_samples() const override;
    bool fit_ellipse(double scale_sideways, double scale_vertical) override;
    void stop_calibration() override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
