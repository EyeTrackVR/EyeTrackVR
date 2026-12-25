// LEAP landmark tracker: pupil position and eyelid openness (leap.py)
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <opencv2/core.hpp>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"
#include "trackers/onnx_runtime.hpp"

namespace etvr {

struct LeapResult {
    double x = 0;    // pupil centre in pixels of the frame
    double y = 0;
    double lid = 0;  // 0 closed .. 1 open, filtered, before the user's close and widen thresholds
};

struct LeapFrame {
    cv::Mat preview;                   // the picture to show; shares gray's pixels on frames without a new inference result
    std::optional<LeapResult> result;  // the last result is repeated until a new one is ready; empty before the first
};

// The eyelid half of LeapTracker: turns the distance between the lids into openness and runs the calibration, whose state it
// keeps in the eye's leap_* camera fields. Used on the tracking thread
class LeapLid {
public:
    LeapLid(ConfigStore& store, EyeId eye);

    // 0 closed .. 1 open, not filtered. config: this frame's snapshot. distance: as a fraction of the picture. now: seconds.
    // Edits the store when calibration values change and saves it when a calibration completes
    double openness(const Config& config, double distance, double now);

private:
    // The camera fields it keeps
    struct Stored {
        int metric_version;
        bool calibrated;
        double percentile_90;  // the open distance
        double percentile_2;   // from there to the closed one: negative

        bool operator==(const Stored&) const = default;
    };
    void calibrate(Stored& stored, const Settings& settings, double distance, double now);
    void store_changes(const Stored& stored, bool save);

    ConfigStore& store_;
    EyeId eye_;
    const char* eye_name_;
    int seen_request_seq_;                // CameraConfig::leap_calib_request_seq
    size_t max_samples_;
    std::vector<double> samples_;         // of the current window, a ring once it is full
    size_t next_sample_ = 0;
    std::optional<double> window_start_;  // empty: the next sample opens a window
    double last_refresh_ = 0;
    double open_percentile_ = 0.8;
    double closed_percentile_ = 0.8;
};

// One per eye. Inference runs on a worker thread that the constructor starts, so run() does not wait for it and its result
// is a frame or so old
class LeapTracker {
public:
    // Loads the model for the current gui_use_gpu (blocks, throws std::runtime_error). The worker loads it anew when that
    // setting changes. clock: seconds, for the calibration window and the lid filter
    LeapTracker(ConfigStore& store, EyeId eye, OnnxSessionFactory factory = create_inference_session,
                std::function<double()> clock = now_s);
    ~LeapTracker();  // stop()
    LeapTracker(const LeapTracker&) = delete;
    LeapTracker& operator=(const LeapTracker&) = delete;

    // Tracking thread. config: this frame's snapshot. gray: the 8-bit picture to draw the landmarks on (a copy is drawn on).
    // clean: the same picture without drawings, which the model gets. Edits the store when calibration values change and
    // saves it when a calibration completes
    LeapFrame run(const Config& config, const cv::Mat& gray, const cv::Mat& clean);

    // Ends the worker after the inference it is in. Safe to call again; run() gives no new results afterwards
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
