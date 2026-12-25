// Smart Calib's fit: from the raw gaze captured on each dot to a Transform and a gaze refinement (the fitting half of
// next_smartcal.py). It reads and returns plain data; the run in calibration/next_smartcal captures, applies and saves
// Any thread. fit_eye takes a fraction of a second, fit_session_gaze_refinement up to seconds: not on the UI thread
#pragma once
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/core.hpp>

#include "core/config.hpp"
#include "core/eye.hpp"
#include "next/next_refinement.hpp"
#include "next/smartcal_math.hpp"

namespace etvr::smartcal {

inline constexpr int kMinDots = 6;  // for the full fit; the basic one takes 4

// One frame of an eye: raw gaze before any filter, lid (0..1, squeeze taken off) and brow, uncalibrated
struct Sample {
    double x = 0.0;
    double y = 0.0;
    double lid = 0.0;
    double brow = 0.0;
};

struct EyeCapture {
    EyeId eye = EyeId::Left;
    std::map<int, std::vector<Sample>> samples;  // by dot index
    std::vector<int> unrested;                   // dots the gaze never rested on; sorted
    // The lid from which a frame counts as open-eyed: gaze_capture's open_lid over the lids of all samples
    double min_open_lid = 0.3;
};

enum class Outcome { Applied, AppliedBasic, Rejected };

// What became of one eye's fit, for the report and the recording
struct EyeResult {
    EyeId eye = EyeId::Left;
    int dots_total = 0;
    Outcome outcome = Outcome::Rejected;
    std::optional<std::string> reason;  // "too_few_dots", "no_spread", "one_sided", "inconsistent", "degenerate"
    int dots_used = 0;
    std::vector<std::pair<int, double>> dropped;  // dot, its held-out error
    std::vector<int> unrested;
    std::optional<double> fit_error;  // all errors in degrees
    std::optional<double> heldout_mean;
    std::optional<double> heldout_worst;
    std::optional<double> current_mean;   // of the mapping this fit replaces
    std::optional<std::string> full_fit;  // AppliedBasic: why the full fit was not used
};
Json to_json(const EyeResult& result);  // the keys of the recording; eye as "left" / "right", outcome as "applied", ...
bool gaze_fit_applied(std::span<const EyeResult> results);  // any eye got a gaze fit

struct EyeFit {
    std::optional<Transform> fit;  // warp "angle". nullopt: keep the current one
    EyeResult result;
};
// The full fit, or the basic one when that fails. current: the mapping in use, only scored for the report.
// tangents: dot_tangents of the range the overlay really drew, one per dot of layout. for_both_eyes (the dominant eye in
// the per-eye gaze modes) only changes the log, which has the details
EyeFit fit_eye(const EyeCapture& capture, const std::optional<Transform>& current, std::span<const cv::Point2d> tangents,
               Layout layout, const Settings& settings, bool for_both_eyes = false);
// Logs how far off an eye reads that shares another eye's fit. Nothing with fewer than kMinDots usable dots
void log_shared_fit(const EyeCapture& other, EyeId fitted_eye, const Transform& fit, std::span<const cv::Point2d> tangents,
                    Layout layout);

struct Neutrals {
    std::optional<double> lid;   // nullopt: keep the previous one
    std::optional<double> brow;
};
// The relaxed lid and brow over all samples. Logs what it found or why not
Neutrals fit_neutrals(const EyeCapture& capture);

struct FittedEye {
    EyeId eye = EyeId::Left;
    std::optional<Transform> fit;  // now in effect
};
// The refinement for the fits just made, from the passes recorded during the run. nullopt when none helps: the caller
// then clears Settings::next_refine_gaze, else stores to_payload(). Logs the reports
std::optional<refinement::GazeRefinement> fit_session_gaze_refinement(const NextRefinement& model, std::span<const FittedEye> eyes,
                                                                      const Settings& settings,
                                                                      std::span<const refinement::PassRecord> passes,
                                                                      std::span<const refinement::CaptureEvent> events,
                                                                      const OverlayGazeRange& range, Layout layout);

// ---- The steps of the full fit, for tests ----

using Medians = std::map<int, cv::Point2d>;  // the median raw gaze by dot
using Saturation = std::pair<double, double>;  // of x and y, 0 for none

Medians dot_medians(const EyeCapture& capture, int dot_count);
Saturation choose_saturation(const Medians& medians, std::span<const cv::Point2d> tangents, Layout layout, bool quiet = false);
struct KeptDots {
    Medians kept;
    std::vector<std::pair<int, double>> dropped;
};
KeptDots drop_inconsistent_dots(const Medians& medians, std::span<const cv::Point2d> tangents, Layout layout,
                                Saturation saturation = {0.0, 0.0});
// Yaw and elevation errors in degrees, in the order of the dots. Held out: of a fit without the dot, NaN where there is
// none; without a saturation that fit also chooses its own
std::vector<cv::Point2d> fit_errors_deg(const Transform& fit, const Medians& medians, std::span<const cv::Point2d> tangents);
std::vector<cv::Point2d> heldout_errors_deg(const Medians& medians, std::span<const cv::Point2d> tangents, Layout layout,
                                            std::optional<Saturation> saturation = Saturation{0.0, 0.0});

}  // namespace etvr::smartcal
