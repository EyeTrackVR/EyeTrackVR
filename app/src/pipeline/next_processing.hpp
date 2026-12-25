// NEXT for one eye: from a camera frame through the model to calibrated, recentered gaze, lids and brow
// (next_processing.py). EyeProcessor owns one and adds what all trackers share
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <opencv2/core.hpp>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"
#include "next/next_eye_coupling.hpp"
#include "next/next_model.hpp"
#include "next/next_stereo_model.hpp"
#include "next/smartcal_math.hpp"
#include "pipeline/calibration_eye.hpp"

namespace etvr {

// How far past the avatar's -1..1 the foveation gaze (EyeInfo::dfr_x) may go
inline constexpr double kNextDfrGazeLimit = 2.5;

// NEXT is the tracker: Smart Calib is its calibration, and it takes the whole picture, without the ROI
inline bool next_selected(const Settings& settings) { return settings.gui_NEXT || settings.gui_NEXT_BSB; }
// NEXT only gives the eyelid, while DADDY, AHRAC or RANSAC 3D tracks the pupil
bool next_lid_wanted(const Settings& settings);

// ---- Eyelids ----

struct LidThresholds {
    double close = kDefaultLidCloseThreshold;
    double widen = kDefaultLidWidenThreshold;
};
LidThresholds lid_thresholds_for_eye(const Settings& settings, EyeId eye);  // the leap_lid_* settings
bool next_eyelid_tuning_active(const Settings& settings, EyeId eye);        // they are not the defaults
// Lid openness 0..1 for the output: closed up to `close`, 0.75 at `widen`, 0.95 fully open
double remap_lid_openness(double raw, const LidThresholds& thresholds);

// An eye's lid and brow calibration for one frame
class NextExpressionTransform final : public ExpressionTransform {
public:
    NextExpressionTransform(std::optional<double> lid_neutral, std::optional<double> brow_neutral, std::optional<LidThresholds> tuning)
        : lid_neutral_(lid_neutral), brow_neutral_(brow_neutral), tuning_(tuning) {}
    Openness openness(double eyelid, double squeeze) const override;
    double brow(double eyebrow) const override;

private:
    std::optional<double> lid_neutral_, brow_neutral_;
    std::optional<LidThresholds> tuning_;  // nullopt: tuned is calibrated
};

// ---- One eye ----

// Where the models come from. Tests give their own
struct NextModels {
    // Both may block while a model loads. coordinator gives nullptr where there is no shared model
    std::function<std::shared_ptr<StereoNextCoordinator>(std::string_view variant, bool use_gpu)> coordinator;
    std::function<std::unique_ptr<NextRunner>(const std::string& variant, bool use_gpu, EyeId eye)> runner;
    // Changes whenever coordinator would answer something else
    std::function<std::int64_t()> generation;
    // The coordinator that takes its passes from a Quest; nullptr when base can't
    std::function<std::shared_ptr<StereoNextCoordinator>(const std::shared_ptr<StereoNextCoordinator>& base)> remote;

    static NextModels real();
};

// One frame's model outputs, before the user's calibration
struct NextFrame {
    NextEyeOutput output;
    std::optional<cv::Point2d> raw_gaze;       // before every filter
    std::optional<cv::Point2d> dfr_gaze;       // lightly filtered; else raw_gaze is used
    std::optional<cv::Point2d> recenter_gaze;  // what a recenter makes the centre, when not the eye's own output gaze
    std::optional<double> pupil;               // dilation 0..1
    // Set when both eyes read one shared model
    std::shared_ptr<NextExpressionCoupler> coupler;
    SharedPassPtr served;  // may be nullptr then too
};

// What NEXT makes of a frame. Gaze x right, y up, 1 at the gaze limits in Settings
struct NextEyeState {
    double x = 0.0, y = 0.0;          // for the avatar, -1..1
    double dfr_x = 0.0, dfr_y = 0.0;  // for foveated rendering, +-kNextDfrGazeLimit before the recenter offset
    double raw_x = 0.0, raw_y = 0.0;  // x, y before the recenter
    double openness = 0.0;            // 0 closed .. 1
    double eyebrow = 0.0;
    double squeeze = 0.0;
    std::optional<double> pupil;
};

// Threads: everything belongs to the eye's tracking thread, except the calibration and trace functions at the end
class NextProcessing {
public:
    // Reads the stored Smart Calib, and removes it from the store (without saving) when it is degenerate.
    // clock: now_s(), for the recenter, the squint hold and the trace
    NextProcessing(EyeId eye, ConfigStore& store, NextModels models = NextModels::real(), std::function<double()> clock = now_s);
    ~NextProcessing();
    NextProcessing(const NextProcessing&) = delete;
    NextProcessing& operator=(const NextProcessing&) = delete;

    // Loads what the settings ask for: the shared model, else this eye's own. Blocks while loading; throws when the eye's
    // own model does not load. Cheap when nothing changed
    void prepare(const Settings& settings);
    void unload();      // NEXT was turned off: frees the eye's own model
    void end_frames();  // the tracking thread ends: lets go of the shared model and the last picture

    // Runs the model. raw: the whole camera frame, CV_8UC3 or CV_8UC1; kept, so its pixels must not change afterwards.
    // capture_ts: now_s() at capture. config: this frame's snapshot. Blocks for the inference; throws when it fails.
    // nullopt for a Quest without a shared model
    std::optional<NextFrame> infer(const cv::Mat& raw, std::optional<double> capture_ts, const Config& config);
    // Calibration, flips, recenter (answers calibration_state's request, reading gui_recenter_eyes live), left/right sync and
    // squint hold. Publishes runtime_state "raw_lid_<eye>" and adds to the trace
    NextEyeState apply(const NextFrame& frame, const Config& config);
    // For next_lid_wanted: infer, and only the openness of apply. nullopt when there is none; a failure is logged at most
    // every 5 s, not thrown
    std::optional<double> lid(const cv::Mat& raw, std::optional<double> capture_ts, const Config& config);

    // The picture the model got for this frame: turned, cropped, flipped, BGR. For the preview; don't draw on it
    cv::Mat picture(const cv::Mat& raw, const Config& config);

    // ---- Any thread. As described in CalibrationEye ----

    smartcal::Calibration smart_calibration() const;
    void set_gaze_fit(const smartcal::Transform& fit);
    void set_lid_neutral(double lid);
    void set_brow_neutral(double brow);
    void clear_smart_calibration();

    void start_trace();
    std::vector<TraceFrame> stop_trace();
    std::vector<TraceFrame> trace(double start, double end) const;
    std::size_t trace_size() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
