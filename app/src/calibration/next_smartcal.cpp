#include "calibration/next_smartcal.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/i18n.hpp"
#include "core/local_time.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "next/next_eye_gaze.hpp"
#include "next/next_model.hpp"

namespace etvr {
namespace {

const log::Logger logger("next_smartcal");

namespace fs = std::filesystem;
using smartcal::EyeCapture;
using smartcal::EyeResult;

constexpr double kReadyRestS = 0.8;
constexpr double kReadyTimeoutS = 15.0;
constexpr double kReactionS = 0.3;  // from the text going away to the first capture
constexpr double kDotDwellS = 0.8;
constexpr double kDotRestTimeoutS = 0.6;
constexpr double kDotMinCaptureS = 0.2;
constexpr double kCaptureWindowS = 0.45;

// The widest the dots go, in degrees: beyond that eyes no longer follow easily
constexpr double kMaxYawDeg = 30.0;
constexpr double kMaxUpDeg = 20.0;
constexpr double kMaxDownDeg = 28.0;
constexpr double kCalibrationCoverage = 0.9;  // the share of the headset's view the dots may reach

// The run must see the model's own gaze, and it records the passes to fit the next refinement on
class RecordedModel {
public:
    explicit RecordedModel(std::shared_ptr<NextRefinement> refinement) : refinement_(std::move(refinement)) {
        if (!refinement_) return;
        refinement_->suspend_gaze(true);
        refinement_->start_recording();
    }
    ~RecordedModel() {
        if (!refinement_) return;
        refinement_->suspend_gaze(false);
        refinement_->stop_recording();
    }
    RecordedModel(const RecordedModel&) = delete;
    RecordedModel& operator=(const RecordedModel&) = delete;

    std::vector<refinement::PassRecord> stop() { return refinement_ ? refinement_->stop_recording() : std::vector<refinement::PassRecord>(); }

private:
    std::shared_ptr<NextRefinement> refinement_;
};

// The overlay flags that keep the dots in the range the eyes work in
std::vector<std::string> calibration_range_args() {
    return {fmt::format("--coverage={:g}", kCalibrationCoverage), fmt::format("--max-deg={:g}", kMaxYawDeg),
            fmt::format("--max-deg-up={:g}", kMaxUpDeg), fmt::format("--max-deg-down={:g}", kMaxDownDeg)};
}

// Starts the pass on the centre dot, waits until the gaze rests on it (15 s at most), and hides the text
void start_when_ready(Overlay& overlay, GazeTrace& trace, CaptureEvents& events, const RunTools& tools) {
    overlay.send(kCmdStartPass);
    overlay.wait_for(kSigPassRunning, tools.keep_going);
    overlay.send(kCmdDot, {0.0f, 0.0f});
    overlay.wait_for(kSigDotHeld, tools.keep_going);
    const bool rested = trace.wait_until_resting(kReadyTimeoutS, kReadyRestS, tools.keep_going);
    if (!tools.keep_going()) throw OverlayStopped();
    if (!rested) logger.warning("Calibration overlay: the gaze did not rest on the first dot. Starting anyway.");
    overlay.send(kCmdHideText);
    events.push_back({tools.now(), "ready", rested});
    overlay.pause(kReactionS, tools.keep_going);
}

// Moves to a dot (position nullopt: it is there already) and returns each eye's frames of it at rest, or of its steadiest
// moment. Every dot stays up for 0.8 s from its arrival
std::vector<GazeTrace::EyeFrames> show_dot_and_capture(Overlay& overlay, GazeTrace& trace, CaptureEvents& events, int dot,
                                                       std::optional<cv::Point2d> position, const RunTools& tools) {
    if (position) {
        overlay.send(kCmdDot, {static_cast<float>(position->x), static_cast<float>(position->y)});
        events.push_back({tools.now(), "show", dot});
        overlay.wait_for(kSigDotHeld, tools.keep_going);
    }
    const double held = tools.now();
    const double leave = held + kDotDwellS;
    events.push_back({held, "held", dot});
    const bool rested = trace.wait_until_resting(kDotRestTimeoutS, kSettleS, tools.keep_going);
    if (!tools.keep_going()) throw OverlayStopped();

    std::optional<std::pair<double, double>> window;
    if (rested) {
        const double start = tools.now();
        overlay.pause(std::max(kDotMinCaptureS, std::min(kCaptureWindowS, leave - start)), tools.keep_going);
        window = {start, tools.now()};
    } else {
        events.push_back({tools.now(), "unrested", dot});
        window = trace.steadiest_stretch();
    }
    std::vector<GazeTrace::EyeFrames> captured;
    if (window) {
        events.push_back({window->first, "capture", dot});
        events.push_back({window->second, "captured", dot});
        captured = trace.frames(window->first, window->second);
    } else {
        for (CalibrationEye* eye : trace.eyes()) captured.push_back({eye, {}});
    }
    overlay.pause(std::max(0.0, leave - tools.now()), tools.keep_going);
    return captured;
}

// The whole run in the headset. One capture per eye, in the order of trace.eyes()
std::vector<EyeCapture> show_dots(Overlay& overlay, GazeTrace& trace, smartcal::Layout layout, CaptureEvents& events, const RunTools& tools) {
    std::vector<EyeCapture> captures;
    for (const CalibrationEye* eye : trace.eyes()) captures.push_back({eye->eye_id(), {}, {}});
    overlay.wait_for(kSigReady, tools.keep_going);
    overlay.send_text(kCmdText, tr("smartcal.follow"));
    start_when_ready(overlay, trace, events, tools);
    for (size_t dot = 0; dot < layout.size(); ++dot) {
        const bool there = dot == 0 && layout[dot] == cv::Point2d(0.0, 0.0);
        const auto captured =
            show_dot_and_capture(overlay, trace, events, static_cast<int>(dot), there ? std::nullopt : std::optional(layout[dot]), tools);
        logger.debug("NEXT smart cal: captured dot {}", dot);
        for (size_t eye = 0; eye < captured.size(); ++eye) {
            auto& samples = captures[eye].samples[static_cast<int>(dot)];
            for (const TraceFrame& frame : captured[eye].frames) samples.push_back(frame.sample);
        }
    }
    overlay.send(kCmdEndPass);
    overlay.wait_for(kSigPassEnded, tools.keep_going);
    events.push_back({tools.now(), "end", {}});

    std::set<int> unrested;
    for (const refinement::CaptureEvent& event : events) {
        if (event.kind == "unrested") unrested.insert(std::get<int>(event.key));
    }
    for (EyeCapture& capture : captures) {
        capture.unrested.assign(unrested.begin(), unrested.end());
        std::vector<double> lids;
        for (const auto& [dot, samples] : capture.samples) {
            for (const smartcal::Sample& sample : samples) lids.push_back(sample.lid);
        }
        capture.min_open_lid = open_lid(std::move(lids));
    }
    return captures;
}

std::optional<smartcal::OverlayGazeRange> overlay_gaze_range(const Overlay& overlay) {
    const auto range = smartcal::parse_overlay_gaze_range(overlay.log_text());
    if (range) {
        logger.info("NEXT smart cal: overlay dots span +-{:.1f} deg yaw, {:.1f}..{:.1f} deg elevation.", range->yaw, range->top,
                    range->bottom);
    } else {
        logger.warning("NEXT smart cal: the overlay did not report where it drew the dots. Not fitting.");
    }
    return range;
}

void store_gaze_refinement(ConfigStore& config, std::optional<std::string> payload) {
    config.edit([&](Config& c) { c.settings.next_refine_gaze = std::move(payload); }, true);
}

// Fits the model's correction to the calibration that was just made. Without one the old correction goes too: it belongs to
// the calibration before
void refit_gaze_refinement(const NextRefinement& refinement, std::span<CalibrationEye* const> eyes, ConfigStore& config,
                           std::span<const refinement::PassRecord> passes, const CaptureEvents& events,
                           const smartcal::OverlayGazeRange& range, smartcal::Layout layout) {
    try {
        std::vector<smartcal::FittedEye> fitted;
        for (const CalibrationEye* eye : eyes) fitted.push_back({eye->eye_id(), eye->smart_calibration().fit});
        const auto state =
            smartcal::fit_session_gaze_refinement(refinement, fitted, config.get()->settings, passes, events, range, layout);
        store_gaze_refinement(config, state ? std::optional(state->to_payload()) : std::nullopt);
    } catch (const std::exception& e) {
        logger.error("NEXT gaze refinement: fit failed; continuing without it: {}", e.what());
        store_gaze_refinement(config, std::nullopt);
    }
}

double rounded(double value, double scale) { return std::round(value * scale) / scale; }

void delete_old_recordings(const fs::path& folder) {
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(folder)) {
        if (entry.path().extension() == ".json") files.push_back(entry.path());
    }
    if (files.size() <= kRecordingsKept) return;
    std::sort(files.begin(), files.end());
    files.resize(files.size() - kRecordingsKept);
    for (const fs::path& file : files) fs::remove(file);
}

}  // namespace

// ---- The run ----

bool fit_next_smartcal(std::span<CalibrationEye* const> eyes, std::span<const EyeCapture> captures, ConfigStore& config,
                       const smartcal::OverlayGazeRange& range, smartcal::Layout layout, std::vector<EyeResult>& results) {
    const Settings settings = config.get()->settings;
    const auto tangents = smartcal::dot_tangents(range, layout);
    // In the per-eye gaze modes the dominant eye's fit serves both
    std::optional<size_t> shared;
    if (gaze_mode_from_settings(settings) != GazeMode::Fused) {
        const EyeId dominant = dominant_eye_from_settings(settings);
        for (size_t i = 0; i < eyes.size() && !shared; ++i) {
            if (eyes[i]->eye_id() == dominant) shared = i;
        }
    }
    bool changed = false;
    for (size_t i = 0; i < eyes.size(); ++i) {
        if (shared && i != *shared) continue;
        auto [fit, result] =
            smartcal::fit_eye(captures[i], eyes[i]->smart_calibration().fit, tangents, layout, settings, shared && eyes.size() > 1);
        results.push_back(std::move(result));
        if (!fit) continue;
        changed = true;
        if (!shared) {
            eyes[i]->set_gaze_fit(*fit);
            continue;
        }
        for (CalibrationEye* eye : eyes) eye->set_gaze_fit(*fit);
        for (size_t other = 0; other < eyes.size(); ++other) {
            if (other != i) smartcal::log_shared_fit(captures[other], captures[i].eye, *fit, tangents, layout);
        }
    }
    if (settings.gui_NEXT_calib_lids_brows) {
        for (size_t i = 0; i < eyes.size(); ++i) {
            const smartcal::Neutrals neutrals = smartcal::fit_neutrals(captures[i]);
            if (neutrals.lid) eyes[i]->set_lid_neutral(*neutrals.lid);
            if (neutrals.brow) eyes[i]->set_brow_neutral(*neutrals.brow);
            changed |= neutrals.lid || neutrals.brow;
        }
    }
    return !changed || config.save();
}

void next_smartcal_overlay(std::span<CalibrationEye* const> eyes, ConfigStore& config, const std::shared_ptr<NextRefinement>& refinement,
                           bool notify, const RunTools& tools, smartcal::Layout layout) {
    SmartCalRecording recording;
    recording.started = tools.now();
    recording.layout.assign(layout.begin(), layout.end());
    bool finished = false;
    std::unique_ptr<Overlay> overlay;
    std::optional<GazeTrace> trace;
    std::optional<RecordedModel> model;
    try {
        std::vector<std::string> args{"interactive"};
        for (std::string& arg : calibration_range_args()) args.push_back(std::move(arg));
        overlay = tools.launch(args, kOverlayTimeoutS);
        trace.emplace(eyes, tools.now, tools.sleep);
        model.emplace(refinement);
        std::optional<std::vector<EyeCapture>> captures;
        std::vector<refinement::PassRecord> passes;
        try {
            captures = show_dots(*overlay, *trace, layout, recording.events, tools);
            passes = model->stop();
            recording.range = overlay_gaze_range(*overlay);
        } catch (const OverlayStopped&) {
            logger.info("NEXT smart calibration stopped.");
        }
        overlay->send(kCmdQuit);
        overlay->finish();
        overlay->close();
        if (captures && recording.range) {
            const bool saved = fit_next_smartcal(eyes, *captures, config, *recording.range, layout, recording.results);
            if (refinement) refit_gaze_refinement(*refinement, eyes, config, passes, recording.events, *recording.range, layout);
            finished = true;
            model.reset();
            if (saved && !recording.results.empty() && tools.keep_going()) {
                announce(tools, smartcal_headset_report(recording.results), smartcal::gaze_fit_applied(recording.results), tools.keep_going);
            }
        }
    } catch (const OverlayTimeout&) {
        logger.warning("NEXT smart calibration timed out before completion.");
    } catch (const OverlayError& e) {
        logger.warning("NEXT smart calibration overlay error ({}). Make sure SteamVR is running.", e.what());
        report_overlay_failure(e, overlay.get(), notify);
    } catch (const std::exception& e) {
        logger.error("NEXT smart calibration failed: {}", e.what());
    }
    model.reset();
    if (trace) recording.traces = trace->close();
    if (overlay) overlay->close();
    const Settings settings = config.get()->settings;
    if (settings.gui_NEXT_smartcal_recording) {
        try {
            const auto path = save_recording(recording, settings, tools.log_dir / "smartcal");
            if (path) logger.info("NEXT smart cal: run recorded to {}", paths::to_utf8(*path));
        } catch (const std::exception& e) {
            logger.error("NEXT smart cal: could not record the run: {}", e.what());
        }
    }
    logger.info("NEXT smart cal report:\n{}", smartcal_log_report(recording.results, finished));
}

// ---- The recording ----

std::optional<fs::path> save_recording(const SmartCalRecording& recording, const Settings& settings, const fs::path& folder) {
    double ended = std::numeric_limits<double>::infinity();
    Json events = Json::array();
    const auto time = [&recording](double at) { return rounded(at - recording.started, 1e4); };
    for (const refinement::CaptureEvent& event : recording.events) {
        if (event.kind == "end") ended = std::min(ended, event.t);
        Json key;
        if (const int* dot = std::get_if<int>(&event.key)) key = *dot;
        else if (const bool* rested = std::get_if<bool>(&event.key)) key = *rested;
        events.push_back({time(event.t), event.kind, key});
    }
    Json eyes = Json::object();
    for (const auto& [eye, frames] : recording.traces) {
        Json rows = Json::array();
        for (const auto& [at, sample] : frames) {
            if (at > ended) continue;
            rows.push_back({time(at), rounded(sample.x, 1e5), rounded(sample.y, 1e5), rounded(sample.lid, 1e5), rounded(sample.brow, 1e5)});
        }
        if (!rows.empty()) eyes[eye == EyeId::Left ? "left" : "right"] = std::move(rows);
    }
    if (eyes.empty()) return std::nullopt;

    Json layout = Json::array(), results = Json::array();
    for (const cv::Point2d& dot : recording.layout) layout.push_back({dot.x, dot.y});
    for (const EyeResult& result : recording.results) results.push_back(to_json(result));
    const auto& range = recording.range;
    const GazeRangeDeg model = model_gaze_range_deg(settings);
    const Json json{
        {"format", kRecordingFormat},
        {"layout", std::move(layout)},
        {"gaze_range", range ? Json{range->yaw, range->top, range->bottom, range->centre} : Json()},
        {"limits",
         {{"yaw", settings.gui_gaze_yaw_max_deg}, {"up", settings.gui_gaze_pitch_up_deg}, {"down", settings.gui_gaze_pitch_down_deg}}},
        {"model_range", {{"yaw", model.yaw}, {"up", model.up}, {"down", model.down}}},
        {"capture_window_s", kCaptureWindowS},
        {"events", std::move(events)},
        {"eyes", std::move(eyes)},
        {"results", std::move(results)},
    };
    fs::create_directories(folder);
    const fs::path path = folder / local_time_text("%Y%m%d-%H%M%S.json");
    paths::atomic_write(path, json.dump());
    delete_old_recordings(folder);
    return path;
}

// ---- The report ----

std::string smartcal_headset_report(std::span<const EyeResult> results) {
    return tr(smartcal::gaze_fit_applied(results) ? "smartcal.applied" : "smartcal.failed");
}

std::string smartcal_log_report(std::span<const EyeResult> results, bool finished) {
    return finished && !results.empty() ? smartcal_headset_report(results) : tr("smartcal.stopped");
}

}  // namespace etvr
