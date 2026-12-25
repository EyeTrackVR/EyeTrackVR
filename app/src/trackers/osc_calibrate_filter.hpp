// The pixel trackers' calibrated output: calibration run, recenter, falloff and One Euro filter (cal_osc in
// osc_calibrate_filter.py, with the calibration state it kept on EyeProcessor)
#pragma once
#include <array>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"
#include "trackers/calibration_elipse.hpp"
#include "trackers/eye_falloff.hpp"
#include "trackers/one_euro_filter.hpp"

namespace etvr {

struct ClassicGaze {
    double x = 0;  // -1..1 with the user's flips, filtered
    double y = 0;
    double velocity = 0;             // the eye's average speed, only measured while a falloff or dominant eye is on
    std::optional<cv::Point2d> dfr;  // unfiltered and not limited to -1..1. Empty: keep the last one
};

// One per eye. update() belongs to the eye's tracking thread; every other function is for any thread
class ClassicCalibration {
public:
    // eye: Left or Right, whose camera fields it reads and writes in store.
    // center_overlay: shows the centre dot in the headset (calibration/overlay_calibration, center_overlay_calibrate) when a
    // recenter finishes with gui_use_overlay_cal on. Called on the tracking thread with no lock held, so it must return at
    // once and run in the background; that run calls cancel_run() when it ends. Empty: no dot.
    // pair: shared by both eyes. clock: seconds
    ClassicCalibration(EyeId eye, ConfigStore& store, std::function<void()> center_overlay = {},
                       EyeFalloff& pair = EyeFalloff::shared(), std::function<double()> clock = now_s);
    ClassicCalibration(const ClassicCalibration&) = delete;
    ClassicCalibration& operator=(const ClassicCalibration&) = delete;

    // The gaze for a pupil centre in pixels of the cropped frame. config: this frame's snapshot. Without a pupil it repeats
    // the last output. eye_openness: 0..1. Takes a sample while a run is on, ends the run after calibration_duration and
    // answers a recenter request; when one of those finishes it saves the store (blocks, may throw) and plays completed.wav
    ClassicGaze update(const Config& config, std::optional<cv::Point2d> pupil, double eye_openness);

    // -- the on-screen run: samples every frame for calibration_duration seconds, then fits and saves --
    void start_run();   // drops the old samples. The caller plays start.wav
    void cancel_run();  // ends it without a fit; the saved calibration stays
    bool run_active() const;

    // -- the overlay's ellipse run (calibration/overlay_calibration) --
    void clear_samples();
    void set_collecting(bool on);  // samples every frame while on
    bool collecting() const;
    size_t sample_count() const;
    // Fits the samples, grows the radii by scale and saves fit and centre to the store (blocks, may throw).
    // False with fewer than 2 samples, and nothing changes
    bool fit_and_save(double scale_x = 1.0, double scale_y = 1.0);

private:
    struct SavedFit {
        std::vector<double> axes;
        std::vector<std::vector<double>> evecs;
        bool usable = false;
    };
    // Writes a fit to the store, without saving
    void store_fit(std::array<double, 2> axes, cv::Point2d center);
    // Loads the saved calibration into ellipse_ when it changed. True when the camera has one. Needs mutex_
    bool load_saved(const CameraConfig& camera);
    void warn_once(const char* problem);
    // One sample of a run. The saved calibration stays in effect meanwhile. Needs mutex_
    void sample(cv::Point2d pupil, const CameraConfig& camera, bool has_saved);
    // Ends the on-screen run: fits, stores and saves. Returns the new centre
    cv::Point2d finish_run(cv::Point2d pupil);
    // Handles gui_recenter_eyes. Returns the new centre when this frame set one
    std::optional<cv::Point2d> recenter(const Config& config, cv::Point2d pupil, double now);
    void apply_filter_settings(const Settings& settings);
    void log_frame(cv::Point2d pupil, cv::Point2d calibrated) const;

    const EyeId eye_;
    ConfigStore& store_;
    const std::function<void()> center_overlay_;
    EyeFalloff& pair_;
    const std::function<double()> clock_;

    mutable std::mutex mutex_;  // the four below; never held while the store saves or center_overlay_ runs
    CalibrationEllipse ellipse_;
    std::optional<double> run_started_;
    bool collecting_ = false;
    std::optional<SavedFit> loaded_fit_;

    // Tracking thread only
    bool warn_uncalibrated_ = true;
    std::optional<double> recenter_armed_at_;
    int recenter_id_ = 0;
    OneEuroFilter filter_;
    std::string filter_cutoff_text_;  // the settings the filter was last set from
    std::string filter_beta_text_;
    ClassicGaze last_;
};

}  // namespace etvr
