// Eye ids and the per-frame tracking result (eye.py)
#pragma once
#include <limits>
#include <optional>

namespace etvr {

enum class EyeId : int { Right = 0, Left = 1, Both = 2, Settings = 3, AlgoSettings = 4, VrcftModuleSettings = 5, GuiOff = 6, Bsb2e = 7 };
// Keep Python's numbers, including the initial value before the first Quest result.
enum class EyeInfoOrigin : int { Failure = 3, Pending = 5, Leap = 7, Next = 8 };

struct EyeInfo {
    EyeInfoOrigin info_type = EyeInfoOrigin::Failure;
    double x = 0.0;
    double y = 0.0;
    double pupil_dilation = 0.5;
    double blink = 0.8;
    double avg_velocity = 0.0;
    double eyebrow = std::numeric_limits<double>::quiet_NaN();
    double squeeze = 0.0;
    std::optional<double> capture_ts;  // now_s() when the camera frame behind this sample was captured
    // Calibrated gaze with no smoothing, for foveated rendering. x / y stay the filtered gaze VRChat gets
    std::optional<double> dfr_x;
    std::optional<double> dfr_y;
};

}  // namespace etvr
