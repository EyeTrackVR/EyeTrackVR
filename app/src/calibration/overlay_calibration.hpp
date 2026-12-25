// The classic calibrations driven by the overlay (overlay_calibration.py)
// The two runs block: on their own thread, with the overlay taken (OverlayRuns does both). Failures are logged and, with
// notify, told to the user; nothing is thrown
#pragma once
#include <optional>
#include <span>
#include <utility>

#include "calibration/run_tools.hpp"
#include "core/config.hpp"
#include "next/smartcal_math.hpp"
#include "pipeline/calibration_eye.hpp"

namespace etvr {

// Shows the centre dot while a recenter ends. Then clears gui_recenter_eyes, unless an eye is still in one, and ends the
// eye's on-screen calibration
void center_overlay_calibrate(CalibrationEye& eye, ConfigStore& config, const RunTools& tools);

inline constexpr double kEllipsePartialMinS = 9.0;  // the opening orbit: a shorter one has not seen the full gaze range
// The pixel trackers' ellipse: samples while the overlay's dot circles, then fits and saves each eye. When the overlay ends
// early, after at least kEllipsePartialMinS of samples, what there is gets fitted
void overlay_ellipse_calibrate(std::span<CalibrationEye* const> eyes, ConfigStore& config, bool notify, const RunTools& tools);

// How many times further (sideways, vertical) the overlay's default dot range reaches than the one it really used, within
// 1/3..3. The fitted axes grow by it. 1, 1 for an unknown range
std::pair<double, double> ellipse_range_scale(const std::optional<smartcal::OverlayGazeRange>& range);

}  // namespace etvr
