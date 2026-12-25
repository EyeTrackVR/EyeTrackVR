// Starts the overlay runs and owns the thread they are on (utils/async_call.py, as the app used it). One per app
#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "calibration/gaze_preview.hpp"
#include "calibration/run_tools.hpp"
#include "core/calibration_state.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"
#include "next/next_refinement.hpp"
#include "pipeline/calibration_eye.hpp"

namespace etvr {

// One run has the overlay at a time (core/calibration_state): a start while another one has it returns false and does
// nothing. Starts take the overlay before they return and never wait for a run. Any thread but the run's own may call these.
// notify: the user started it in the window and is told there when it fails; false for the OSC and headset triggers
class OverlayRuns {
public:
    // The refinement of the running shared NEXT model, nullptr when there is none
    using RefinementSource = std::function<std::shared_ptr<NextRefinement>()>;
    using Eyes = std::vector<CalibrationEye*>;  // the started ones. They must stay alive until the run has ended, or stop()

    explicit OverlayRuns(ConfigStore& config, RefinementSource refinement = active_refinement, RunTools tools = RunTools::real());
    ~OverlayRuns();  // stop()
    OverlayRuns(const OverlayRuns&) = delete;
    OverlayRuns& operator=(const OverlayRuns&) = delete;

    // calibration_state::request_overlay_stop stops the first three; overlay_run tells which one is on
    bool start_smartcal(Eyes eyes, bool notify);
    bool start_range_check(Eyes eyes, bool notify);
    // False too, and told to the user with notify, when no shared NEXT model runs (yet)
    bool start_expression_refinement(bool notify);
    bool start_ellipse(Eyes eyes, bool notify);
    // For EyeProcessorDeps::center_overlay, on an eye's tracking thread
    bool start_center(CalibrationEye& eye);

    bool start_gaze_preview(bool notify);
    void stop_gaze_preview();
    bool gaze_preview_running() const;  // from the start until its overlay is gone
    // For OscHooks::on_eye_info, see GazePreview::feed
    void feed_gaze_preview(EyeId eye, const EyeInfo& info, bool single_eye) { preview_.feed(eye, info, single_eye); }

    // Blocks until no run is left. For tests
    void wait();
    // App exit, first step: nothing starts any more, the run on is asked to stop and its overlay ended (up to 1 s, see
    // stop_live_overlays). Does not wait for its thread
    void request_stop();
    // request_stop() and waits for the thread, longer when a fit is under way. Before the eyes it uses are destroyed
    void stop();

    // The one of the current coordinator (next/next_stereo_model)
    static std::shared_ptr<NextRefinement> active_refinement();

private:
    // run: nullopt for one that can't be asked to stop. prepare: called first, once the overlay is taken. The thread gives the
    // overlay back as its last act and never takes mutex_, so joining the one before does not block
    bool start(std::optional<calibration_state::OverlayRun> run, const char* thread_name, std::function<void()> body,
               const std::function<void()>& prepare = {});
    bool join();  // the last thread, if there is one

    ConfigStore& config_;
    const RefinementSource refinement_;
    RunTools tools_;
    GazePreview preview_;
    std::atomic<bool> preview_running_{false};
    std::atomic<bool> stopping_{false};
    std::mutex mutex_;  // thread_
    std::thread thread_;
};

}  // namespace etvr
