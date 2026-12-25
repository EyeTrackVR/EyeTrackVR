// The Smart Calib run: the overlay shows dots, the eyes follow them, the gaze is fitted (the run in next_smartcal.py, and
// smartcal_report.py). The math is in next/smartcal_math and next/smartcal_fit
#pragma once
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "calibration/gaze_capture.hpp"
#include "calibration/overlay_launch.hpp"
#include "calibration/run_tools.hpp"
#include "core/config.hpp"
#include "next/next_refinement.hpp"
#include "next/smartcal_fit.hpp"
#include "next/smartcal_math.hpp"
#include "pipeline/calibration_eye.hpp"

namespace etvr {

using CaptureEvents = std::vector<refinement::CaptureEvent>;

// The whole run: shows the dots, fits, applies, saves, tells the user in the headset and keeps a recording. Blocks for a
// minute or so: on its own thread, with the overlay taken (OverlayRuns does both). Failures are logged and, with notify,
// told to the user; nothing is thrown. A stopped or failed run changes no calibration.
// refinement: the running shared model's, nullptr for none. layout must outlive the call
void next_smartcal_overlay(std::span<CalibrationEye* const> eyes, ConfigStore& config, const std::shared_ptr<NextRefinement>& refinement,
                           bool notify, const RunTools& tools, smartcal::Layout layout = smartcal::default_dots());

// Fits each eye, or in the per-eye gaze modes the dominant one for both, and the relaxed lids and brows when they are
// wanted. Puts what was fitted to use and saves the configuration if there was any (throws what ConfigStore::save throws).
// captures: one per eye, in the order of eyes. results gets one per gaze fit tried, also when saving fails
void fit_next_smartcal(std::span<CalibrationEye* const> eyes, std::span<const smartcal::EyeCapture> captures, ConfigStore& config,
                       const smartcal::OverlayGazeRange& range, smartcal::Layout layout, std::vector<smartcal::EyeResult>& results);

// ---- Showing dots, shared with the gaze range check. All throw what Overlay throws ----

inline constexpr double kCalibrationCoverage = 0.9;  // the share of the headset's view the dots may reach
// The overlay flags that keep Smart Calib's dots in the range the eyes work in
std::vector<std::string> calibration_range_args();

// Starts the pass on the centre dot, waits until the gaze rests on it (15 s at most), and hides the text
void start_when_ready(Overlay& overlay, GazeTrace& trace, CaptureEvents& events, const RunTools& tools);
// Moves to a dot (position nullopt: it is there already) and returns each eye's frames of it at rest, or of its steadiest
// moment. Every dot stays up for 0.8 s from its arrival
std::vector<GazeTrace::EyeFrames> show_dot_and_capture(Overlay& overlay, GazeTrace& trace, CaptureEvents& events, int dot,
                                                       std::optional<cv::Point2d> position, const RunTools& tools);

// ---- The recording ----

inline constexpr int kRecordingFormat = 2;
inline constexpr size_t kRecordingsKept = 20;

struct SmartCalRecording {
    double started = 0.0;  // now_s(); the file's times count from here
    std::map<EyeId, std::vector<TraceFrame>> traces;
    std::vector<cv::Point2d> layout;
    std::optional<smartcal::OverlayGazeRange> range;
    CaptureEvents events;  // frames after "end" are left out
    std::vector<smartcal::EyeResult> results;
};
// Writes folder/<local time>.json and deletes all but the newest. The path, or nullopt when there are no frames.
// Throws std::filesystem::filesystem_error
std::optional<std::filesystem::path> save_recording(const SmartCalRecording& recording, const Settings& settings,
                                                    const std::filesystem::path& folder);

// ---- What a run did, in a line of the UI's language ----

std::string smartcal_headset_report(std::span<const smartcal::EyeResult> results);
std::string smartcal_log_report(std::span<const smartcal::EyeResult> results, bool finished);

}  // namespace etvr
