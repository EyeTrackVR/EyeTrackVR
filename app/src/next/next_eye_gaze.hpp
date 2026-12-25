// What the avatar's eyes get from the shared NEXT model: the gaze mode, and the gaze of each eye (next_eye_gaze.py)
#pragma once
#include <array>
#include <optional>
#include <string_view>

#include <opencv2/core.hpp>

#include "core/config.hpp"
#include "core/eye.hpp"
#include "next/next_session.hpp"

namespace etvr {

enum class GazeMode { Fused, Independent, Dominant };
// The stored values of gui_NEXT_gaze_mode (in GazeMode's order) and gui_NEXT_dominant_eye
inline constexpr std::array<std::string_view, 3> kGazeModes = {"fused", "independent", "dominant"};
inline constexpr std::array<std::string_view, 2> kDominantEyes = {"left", "right"};

GazeMode gaze_mode_from_settings(const Settings& settings);     // Fused for anything unknown
EyeId dominant_eye_from_settings(const Settings& settings);  // Left for anything unknown

using EyeGaze = std::array<float, 4>;  // x, y of the left eye, x, y of the right eye; y up

// This eye's gaze in the Independent and Dominant modes
cv::Point2d select_eye_gaze(const EyeGaze& gaze, EyeId eye, GazeMode mode, EyeId dominant);

inline constexpr double kLidClosed = 0.15;
inline constexpr double kLidOpen = 0.40;
inline constexpr double kSquintHoldBelow = 0.20;
inline constexpr double kSquintTrustAbove = 0.50;

// Holds the vertical gaze while the lids hide the pupil. One per eye, its thread only. now: now_s()
class SquintYHold {
public:
    double apply(double y, double openness, double now);

private:
    std::optional<double> held_;
    std::optional<double> last_t_;
};

// Fills in an absent or closed eye from the other one, keeping how far the two usually differ. Inference thread only
class PerEyeGaze {
public:
    // lids: the raw lid readings. now: now_s()
    EyeGaze update(const EyeGaze& gaze, EyesValid valid, double lid_left, double lid_right, double now);

private:
    std::optional<cv::Vec2d> offset_;  // left minus right
    std::optional<EyeGaze> last_;
    std::optional<double> last_ts_;
};

}  // namespace etvr
