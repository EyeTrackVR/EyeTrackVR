// Eye falloff: when the two eyes' calibrated gazes diverge, both report the steadier or the dominant one
// (utils/eye_falloff.py, and the per-eye velocity state of calibration_state.py and osc_calibrate_filter.py)
#pragma once
#include <array>
#include <deque>
#include <mutex>
#include <optional>

#include <opencv2/core.hpp>

#include "core/config.hpp"
#include "core/eye.hpp"

namespace etvr {

// One for both eyes: each tracking thread reports its eye and asks for its output. Thread-safe.
// eye is Left or Right. now: now_s() seconds
class EyeFalloff {
public:
    // The one the app's two eyes use
    static EyeFalloff& shared();

    void set_openness(EyeId eye, double openness);
    // The eye's calibrated gaze this frame. Returns its speed since the last one in gaze units per second (0 on the first and
    // after a pause of over 1 s), and keeps the average of the last 15
    double update_velocity(EyeId eye, cv::Point2d gaze, double now);
    // Jitter of the raw pupil position (pixels), relative to the crop's diagonal
    void update_keypoint_noise(EyeId eye, cv::Point2d pupil, double roi_diagonal);

    // The gaze the eye reports: its own, or the other one's while they diverge. Always its own when no falloff or dominant
    // eye is on in settings, or when the other eye has not reported for 0.5 s
    cv::Point2d apply(const Settings& settings, EyeId eye, cv::Point2d gaze, double speed, double now);

    double velocity(EyeId eye) const;
    double keypoint_noise(EyeId eye) const;
    // The eye both follow during a divergence
    std::optional<EyeId> latched_eye() const;

private:
    static constexpr int kGrid = 11;
    struct Cell {
        double noise = 0.0;
        int count = 0;
    };
    struct Eye {
        cv::Point2d gaze{0.0, 0.0};  // last one with the eye open
        double openness = 1.0;
        double velocity = 0.0;
        double keypoint_noise = 0.0;
        std::optional<cv::Point2d> past_gaze;
        double past_gaze_t = 0.0;
        std::deque<double> speeds;
        std::optional<cv::Point2d> past_pupil;
        std::deque<double> jitters;
        std::optional<double> reported_at;
        std::array<std::array<Cell, kGrid>, kGrid> grid{};  // instability by gaze position, [x][y]
    };
    Eye& state(EyeId eye) { return eyes_[eye == EyeId::Left ? 1 : 0]; }
    const Eye& state(EyeId eye) const { return eyes_[eye == EyeId::Left ? 1 : 0]; }
    EyeId pick_stable_eye(cv::Point2d gaze) const;

    mutable std::mutex mutex_;
    std::array<Eye, 2> eyes_;
    std::optional<EyeId> latched_;
};

}  // namespace etvr
