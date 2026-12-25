// Smart Calib's mapping from model gaze to eye angles, without the run itself (the pure half of next_smartcal.py)
// Raw gaze: the NEXT model's gaze output (x right, y up), about -1..1. Tangents: tan(yaw), tan(elevation) of the eye.
// Output gaze: tangents as a fraction of the gaze limits in Settings, 1 at the limit, not clipped
// Everything here is pure and safe on any thread, unless a comment says that it logs
#pragma once
#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <opencv2/core.hpp>

#include "core/config.hpp"
#include "core/eye.hpp"

namespace etvr::smartcal {

// CameraConfig::next_smartcal_warp of the fits made now: they give tangents. Older ones ("atanh" or none) give output gaze
inline constexpr std::string_view kSpaceAngle = "angle";
inline constexpr std::string_view kWarpAtanh = "atanh";

inline constexpr double kAngleRef = 0.8390996311772799;  // tan(40 deg): the unit gains are bounded in
inline constexpr double kMaxGain = 3.2;
inline constexpr double kMinGain = 0.08;
inline constexpr double kUndoMaxSlope = 4.0;
inline constexpr double kLidTarget = 0.75;  // what a relaxed eyelid and eyebrow read after calibration
inline constexpr double kBrowTarget = 0.5;

// ---- The gaze fit ----

// A gaze fit as the settings file stores it. w is
//   4 values, warp not "angle": [xx, xy, yx, yy]
//   6 values, warp "angle": [xx, xy, yx, yy below y0, y0, yy above y0]
//   8 values, warp "angle": those 6, then the saturation of x and of y (0 for none)
struct Transform {
    std::vector<double> w;
    std::vector<double> b;  // 2 values
    std::string warp;       // "" for none
    bool operator==(const Transform&) const = default;
};

// Raw gaze to tangents (warp "angle") or to output gaze (the others). t.w and t.b must have the sizes above
cv::Point2d apply(const Transform& t, cv::Point2d raw);
// Raw gaze to output gaze, whatever the warp
cv::Point2d gaze(const Transform& t, cv::Point2d raw, const Settings& settings);

// False for a fit that must not be used: wrong sizes, non-finite, mirrored, gain or centre out of bounds
bool transform_is_sane(const Transform& t);
// Only for "angle" fits: a curved one also stays in bounds over the whole raw range
bool curve_stays_in_bounds(const Transform& t);
// transform_is_sane and curve_stays_in_bounds: what a new "angle" fit must pass
bool new_fit_is_sane(const Transform& t);

struct Clamped {
    Transform transform;
    bool clamped = false;  // false: transform is the input, unchanged
};
// Brings a gain up to twice over kMaxGain down to it, keeping the raw gaze that reads straight ahead
Clamped clamp_transform(const Transform& t);        // the 4 value form
Clamped clamp_angle_transform(const Transform& t);  // the "angle" form

// The straight reading behind a model output that saturates at `saturation` (<= 0: v itself), and back
double desaturate(double v, double saturation);
double resaturate(double v, double saturation);

// ---- Tangents ----

cv::Point2d tangents_to_gaze(cv::Point2d tangents, const Settings& settings);
cv::Point2d gaze_to_tangents(cv::Point2d gaze, const Settings& settings);
// Raw gaze of a model with "norm" gaze, uncalibrated: scaled by the angles the model was trained on
cv::Point2d model_gaze_to_tangents(cv::Point2d raw, const Settings& settings);
// Where an eye with this fit (nullopt: none) is read to look
cv::Point2d current_gaze_tangents(const std::optional<Transform>& fit, cv::Point2d raw, const Settings& settings);

// ---- Lids and brows ----

// value (0..1) with `neutral` moved to `target` and both ends kept. value itself without a neutral inside (0, 1)
double neutral_apply(double value, std::optional<double> neutral, double target);

// ---- What is stored per eye ----

// The calibration in effect for one eye. Owned by its processor; a new one replaces it as a whole
struct Calibration {
    std::optional<Transform> fit;
    std::optional<std::string> gaze_space;  // the model gaze the fit was made on: "norm" (also nullopt) or "tan"
    std::optional<double> lid_neutral;
    std::optional<double> brow_neutral;
    bool operator==(const Calibration&) const = default;
};

// What the settings hold, whatever model it was made on. No fit unless both w and b are stored
Calibration stored_calibration(const CameraConfig& camera);
// The stored calibration if it was made on `model` (see calibration_model_name), else an empty one.
// Logs a warning when that turns a stored calibration off
Calibration calibration_for_model(const CameraConfig& camera, std::string_view model, EyeId eye);

// The next three change a camera's fields: call them inside ConfigStore::edit

// Before new parts are stored: drops the parts made on another model and stamps this one. Nothing without a model
void claim_for_model(CameraConfig& camera, const std::optional<std::string>& model);
void store_fit(CameraConfig& camera, const Transform& fit, std::string_view gaze_space);
void clear_calibration(CameraConfig& camera);  // the model stamp too

// ---- The dots ----

// The angles the overlay drew its dots in, in degrees
struct OverlayGazeRange {
    double yaw = 30.0;
    double top = 15.0;
    double bottom = -40.0;
    double centre = 0.0;
};
// From the overlay's log ("[INFO] Gaze range: ..."); the last one wins. nullopt when missing or impossible
std::optional<OverlayGazeRange> parse_overlay_gaze_range(std::string_view log_text);

// Dots in -1..1 of that range, y up
using Layout = std::span<const cv::Point2d>;
const std::array<cv::Point2d, 18>& default_dots();  // NEXT_SMARTCAL_DOTS
std::vector<cv::Point2d> dot_tangents(const OverlayGazeRange& range, Layout layout);

}  // namespace etvr::smartcal
