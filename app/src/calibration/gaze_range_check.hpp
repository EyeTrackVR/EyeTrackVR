// Gaze range check: how far out the tracked gaze still lands on target (gaze_range_check.py, gaze_range_report.py)
#pragma once
#include <array>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "calibration/run_tools.hpp"
#include "core/config.hpp"
#include "next/smartcal_math.hpp"
#include "pipeline/calibration_eye.hpp"

namespace etvr {

// The whole check: dots from the centre out to the edge of the view, then the result in the headset for 10 s and in the
// log. Changes no setting. Blocks for a minute or so: on its own thread, with the overlay taken (OverlayRuns does both).
// Failures are logged and, with notify, told to the user; nothing is thrown
void gaze_range_check_overlay(std::span<CalibrationEye* const> eyes, const Settings& settings, bool notify, const RunTools& tools);

namespace range_check {

inline constexpr double kReferenceLevel = 0.25;  // the innermost dots, which set the limits
inline constexpr double kMinErrorDeg = 2.0;
inline constexpr double kMinJitterDeg = 0.5;
inline constexpr double kMaxErrorDeg = 5.0;
inline constexpr double kMaxJitterDeg = 1.5;
inline constexpr double kSummaryS = 10.0;

struct Point {
    std::string ray;     // "up", "down", "left", "right", "up_left", "up_right", "down_left", "down_right"
    double level = 0.0;  // its fraction of the range edge
    cv::Point2d dot;     // -1..1 of the overlay's range, y up
};
// Every dot of the check, one ray after another from the centre outward
std::vector<Point> check_points();
// Overlay flags that put the outermost dots near the edge of what both eyes can see
std::vector<std::string> overlay_range_args();

// The eyes with a gaze fit, in the per-eye gaze modes only the dominant one; all of them when there is no fit
std::vector<CalibrationEye*> scored_eyes(std::span<CalibrationEye* const> eyes, const Settings& settings);

struct GazeSample {
    cv::Point2d tangents;  // where the eye's calibration says it looked, before the output limits
    bool open = false;     // not a blink
};
// min_lid: GazeTrace::open_lid of the eye
std::vector<GazeSample> gaze_samples(std::span<const TraceFrame> frames, const std::optional<smartcal::Transform>& fit, double min_lid,
                                     const Settings& settings);

// In degrees: how far off the mean gaze is, and how much the gaze scatters around that mean
struct Score {
    double error = 0.0;
    double jitter = 0.0;
};
// One eye's open-eye samples against the target's tangents. nullopt with fewer than 5
std::optional<Score> score_point(std::span<const GazeSample> samples, cv::Point2d target);
// The worst of each over the eyes that tracked the dot. nullopt when none did
std::optional<Score> score_dot(std::span<const std::vector<GazeSample>> eyes, cv::Point2d target);
// The largest error and jitter that pass, from the innermost dots' scores
Score limits_from_centre(std::span<const std::optional<Score>> scores);

struct RayPoint {
    double level = 0.0;
    double angle_deg = 0.0;  // from straight ahead
    std::optional<Score> score;
};
struct RayResult {
    std::string name;
    double verified_deg = 0.0;  // the farthest dot before the first miss
    double shown_deg = 0.0;     // the farthest dot
    std::vector<RayPoint> points;
};
struct Result {
    std::vector<RayResult> rays;
    std::array<double, 3> limits{40.0, 15.0, 40.0};  // the output gaze limits: sideways, up, down
    bool tracked = true;                             // any open-eye gaze arrived at all
    Score max{kMinErrorDeg, kMinJitterDeg};          // what the dots were judged by
};
// samples: by index of the point, one list per eye. A missing point was not tracked
Result score(std::span<const Point> points, const std::map<int, std::vector<std::vector<GazeSample>>>& samples,
             const smartcal::OverlayGazeRange& range, const Settings& settings);

// What it found, in the UI's language. nullopt: the check did not finish, or with no_range the overlay did not say where
// it showed the dots. The log's version adds the output limits
std::string headset_report(const std::optional<Result>& result, bool no_range = false);
std::string log_report(const std::optional<Result>& result, bool no_range = false);

}  // namespace range_check
}  // namespace etvr
