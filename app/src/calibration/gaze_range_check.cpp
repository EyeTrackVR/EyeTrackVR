#include "calibration/gaze_range_check.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <numbers>
#include <set>
#include <string_view>

#include "calibration/gaze_capture.hpp"
#include "calibration/next_smartcal.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "next/next_eye_gaze.hpp"
#include "next/refinement_math.hpp"

namespace etvr {
namespace {
const log::Logger logger("gaze_range_check");
}  // namespace

namespace range_check {
namespace {

// Fewer open-eye samples than this and the dot counts as not tracked
constexpr size_t kMinSamples = 5;
constexpr double kErrorRatio = 2.0;
constexpr double kJitterRatio = 2.0;

struct Ray {
    std::string_view name;
    cv::Point2d direction;
    double first_level;
};
const std::array<Ray, 8>& rays() {
    static const double diagonal = std::sqrt(0.5);
    static const std::array<Ray, 8> all{{
        {"up", {0.0, 1.0}, 0.25},
        {"down", {0.0, -1.0}, 0.25},
        {"left", {-1.0, 0.0}, 0.25},
        {"right", {1.0, 0.0}, 0.25},
        {"up_left", {-diagonal, diagonal}, 0.5},
        {"up_right", {diagonal, diagonal}, 0.5},
        {"down_left", {-diagonal, -diagonal}, 0.5},
        {"down_right", {diagonal, -diagonal}, 0.5},
    }};
    return all;
}

double degrees(double radians) { return radians * 180.0 / std::numbers::pi; }

cv::Point3d unit(cv::Point2d tangents) {
    const cv::Point3d direction(tangents.x, tangents.y, 1.0);
    return direction / std::sqrt(direction.dot(direction));
}

}  // namespace

std::vector<Point> check_points() {
    std::vector<Point> points;
    for (const Ray& ray : rays()) {
        for (double level = ray.first_level; level <= 1.0; level += 0.25) {
            points.push_back({std::string(ray.name), level, ray.direction * level});
        }
    }
    return points;
}

std::vector<std::string> overlay_range_args() {
    return {fmt::format("--coverage={:g}", kCalibrationCoverage), "--max-deg=89", "--max-deg-up=89", "--max-deg-down=89"};
}

std::vector<CalibrationEye*> scored_eyes(std::span<CalibrationEye* const> eyes, const Settings& settings) {
    std::vector<CalibrationEye*> fitted;
    for (CalibrationEye* eye : eyes) {
        if (eye->smart_calibration().fit) fitted.push_back(eye);
    }
    if (gaze_mode_from_settings(settings) != GazeMode::Fused) {
        const EyeId dominant = dominant_eye_from_settings(settings);
        for (CalibrationEye* eye : fitted) {
            if (eye->eye_id() == dominant) return {eye};
        }
    }
    return fitted.empty() ? std::vector<CalibrationEye*>(eyes.begin(), eyes.end()) : fitted;
}

std::vector<GazeSample> gaze_samples(std::span<const TraceFrame> frames, const std::optional<smartcal::Transform>& fit, double min_lid,
                                     const Settings& settings) {
    std::vector<GazeSample> samples;
    samples.reserve(frames.size());
    for (const TraceFrame& frame : frames) {
        samples.push_back({smartcal::current_gaze_tangents(fit, {frame.sample.x, frame.sample.y}, settings), frame.sample.lid >= min_lid});
    }
    return samples;
}

std::optional<Score> score_point(std::span<const GazeSample> samples, cv::Point2d target) {
    cv::Point3d mean;
    size_t count = 0;
    for (const GazeSample& sample : samples) {
        if (!sample.open) continue;
        mean += unit(sample.tangents);
        ++count;
    }
    if (count < kMinSamples) return std::nullopt;
    mean = mean / static_cast<double>(count);
    // The mean of unit vectors is the shorter the more they scatter
    const double concentration = mean.dot(mean);
    const double cosine = (mean / std::sqrt(concentration)).dot(unit(target));
    // min and max in this order make the worst of a gaze that is not a number, where clamp would hand it on
    return Score{degrees(std::acos(std::min(1.0, std::max(-1.0, cosine)))),
                 degrees(std::asin(std::sqrt(std::min(1.0, std::max(0.0, 1.0 - concentration)))))};
}

std::optional<Score> score_dot(std::span<const std::vector<GazeSample>> eyes, cv::Point2d target) {
    std::optional<Score> worst;
    for (const auto& samples : eyes) {
        const auto score = score_point(samples, target);
        if (!score) continue;
        if (!worst) worst = score;
        worst = Score{std::max(worst->error, score->error), std::max(worst->jitter, score->jitter)};
    }
    return worst;
}

Score limits_from_centre(std::span<const std::optional<Score>> scores) {
    std::vector<double> errors, jitters;
    for (const auto& score : scores) {
        if (!score) continue;
        errors.push_back(score->error);
        jitters.push_back(score->jitter);
    }
    if (errors.empty()) return {kMinErrorDeg, kMinJitterDeg};
    return {std::min(kMaxErrorDeg, std::max(kMinErrorDeg, kErrorRatio * refinement::median(std::move(errors)))),
            std::min(kMaxJitterDeg, std::max(kMinJitterDeg, kJitterRatio * refinement::median(std::move(jitters))))};
}

Result score(std::span<const Point> points, const std::map<int, std::vector<std::vector<GazeSample>>>& samples,
             const smartcal::OverlayGazeRange& range, const Settings& settings) {
    std::vector<cv::Point2d> dots;
    for (const Point& point : points) dots.push_back(point.dot);
    const std::vector<cv::Point2d> tangents = smartcal::dot_tangents(range, dots);

    std::vector<std::optional<Score>> scores(points.size()), innermost;
    for (size_t i = 0; i < points.size(); ++i) {
        if (const auto found = samples.find(static_cast<int>(i)); found != samples.end()) scores[i] = score_dot(found->second, tangents[i]);
        if (points[i].level == kReferenceLevel) innermost.push_back(scores[i]);
    }

    Result result;
    result.max = limits_from_centre(innermost);
    for (const Ray& ray : rays()) result.rays.push_back({std::string(ray.name), 0.0, 0.0, {}});
    std::set<std::string> failed;
    for (size_t i = 0; i < points.size(); ++i) {
        const auto ray = std::find_if(result.rays.begin(), result.rays.end(), [&](const RayResult& r) { return r.name == points[i].ray; });
        const double angle = degrees(std::atan(std::hypot(tangents[i].x, tangents[i].y)));
        ray->shown_deg = std::max(ray->shown_deg, angle);
        ray->points.push_back({points[i].level, angle, scores[i]});
        if (!scores[i] || scores[i]->error > result.max.error || scores[i]->jitter > result.max.jitter) {
            failed.insert(ray->name);
        } else if (!failed.count(ray->name)) {
            ray->verified_deg = angle;
        }
    }
    result.limits = {settings.gui_gaze_yaw_max_deg, settings.gui_gaze_pitch_up_deg, settings.gui_gaze_pitch_down_deg};
    result.tracked = false;
    for (const auto& [dot, eyes] : samples) {
        for (const auto& eye : eyes) {
            result.tracked |= std::any_of(eye.begin(), eye.end(), [](const GazeSample& sample) { return sample.open; });
        }
    }
    return result;
}

}  // namespace range_check

namespace {

using namespace range_check;

using DotSamples = std::map<int, std::vector<std::vector<GazeSample>>>;

void log_result(const Result& result) {
    std::string lines;
    for (const RayResult& ray : result.rays) {
        for (const RayPoint& point : ray.points) {
            const std::string measured =
                point.score ? fmt::format("error {:.1f} deg, jitter {:.2f} deg", point.score->error, point.score->jitter) : "not tracked";
            lines += fmt::format("\n  {:10s} {:3.0f}% ({:4.1f} deg): {}", ray.name, point.level * 100.0, point.angle_deg, measured);
        }
        lines += fmt::format("\n  {:10s} verified to {:.1f} of {:.1f} deg", ray.name, ray.verified_deg, ray.shown_deg);
    }
    logger.info("Gaze range check (error <= {:.1f} deg, jitter <= {:.2f} deg, from the dots nearest the centre):{}", result.max.error,
                result.max.jitter, lines);
}

// Shows the dots once the user is ready and captures each at rest
DotSamples show_points(Overlay& overlay, GazeTrace& trace, const std::vector<Point>& points, const Settings& settings,
                       const RunTools& tools) {
    CaptureEvents events;
    overlay.wait_for(kSigReady, tools.keep_going);
    overlay.send_text(kCmdText, tr("range_check.follow"));
    start_when_ready(overlay, trace, events, tools);
    // The fits as they are now, so that a calibration cleared during the check can't mix two mappings
    std::map<CalibrationEye*, std::optional<smartcal::Transform>> fits;
    for (CalibrationEye* eye : scored_eyes(trace.eyes(), settings)) fits[eye] = eye->smart_calibration().fit;
    std::vector<std::vector<GazeTrace::EyeFrames>> captured;
    for (size_t i = 0; i < points.size(); ++i) {
        captured.push_back(show_dot_and_capture(overlay, trace, events, static_cast<int>(i), points[i].dot, tools));
    }
    overlay.send(kCmdEndPass);
    overlay.wait_for(kSigPassEnded, tools.keep_going);

    DotSamples samples;
    for (size_t i = 0; i < captured.size(); ++i) {
        auto& eyes = samples[static_cast<int>(i)];
        for (const auto& [eye, frames] : captured[i]) {
            if (const auto fit = fits.find(eye); fit != fits.end()) {
                eyes.push_back(gaze_samples(frames, fit->second, trace.open_lid(*eye), settings));
            }
        }
    }
    return samples;
}

}  // namespace

void gaze_range_check_overlay(std::span<CalibrationEye* const> eyes, const Settings& settings, bool notify, const RunTools& tools) {
    const std::vector<Point> points = check_points();
    std::optional<Result> result;
    bool no_range = false;
    std::unique_ptr<Overlay> overlay;
    std::optional<GazeTrace> trace;
    try {
        std::vector<std::string> args{"interactive"};
        for (std::string& arg : overlay_range_args()) args.push_back(std::move(arg));
        overlay = tools.launch(args, kOverlayTimeoutS);
        trace.emplace(eyes, tools.now, tools.sleep);
        try {
            const DotSamples samples = show_points(*overlay, *trace, points, settings, tools);
            if (const auto range = smartcal::parse_overlay_gaze_range(overlay->log_text())) {
                result = score(points, samples, *range, settings);
                log_result(*result);
            } else {
                // The dots go out to the edge of this headset's view, so their angles can't be assumed
                no_range = true;
                logger.warning("Gaze range check: the overlay did not report where it drew the dots.");
            }
            overlay->send_text(kCmdText, headset_report(result, no_range));
            const double deadline = tools.now() + kSummaryS;
            while (tools.now() < deadline && tools.keep_going() && !overlay->exit_code()) tools.sleep(0.1);
        } catch (const OverlayStopped&) {
            logger.info("Gaze range check stopped.");
        }
        overlay->send(kCmdQuit);
        overlay->finish();
        overlay->close();
    } catch (const OverlayTimeout&) {
        logger.warning("Gaze range check timed out before completion.");
    } catch (const OverlayError& e) {
        logger.warning("Gaze range check overlay error ({}). Make sure SteamVR is running.", e.what());
        report_overlay_failure(e, overlay.get(), notify);
    }
    trace.reset();
    if (overlay) overlay->close();
    logger.info("Gaze range check report:\n{}", log_report(result, no_range));
}

}  // namespace etvr
