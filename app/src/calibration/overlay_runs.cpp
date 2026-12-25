#include "calibration/overlay_runs.hpp"

#include <exception>
#include <utility>

#include "calibration/gaze_range_check.hpp"
#include "calibration/next_refine_overlay.hpp"
#include "calibration/next_smartcal.hpp"
#include "calibration/overlay_calibration.hpp"
#include "core/log.hpp"
#include "next/next_stereo_model.hpp"

namespace etvr {
namespace {

const log::Logger logger("overlay_runs");

using calibration_state::OverlayRun;

}  // namespace

OverlayRuns::OverlayRuns(ConfigStore& config, RefinementSource refinement, RunTools tools)
    : config_(config), refinement_(std::move(refinement)), tools_(std::move(tools)) {
    // Once the app exits, a run that is under way starts no overlay any more, not even for the notice at its end
    tools_.launch = [this, launch = std::move(tools_.launch)](const std::vector<std::string>& args, double timeout_s) {
        const auto refuse = [this] {
            if (stopping_) throw OverlayError("the app is closing");
        };
        refuse();
        auto overlay = launch(args, timeout_s);
        refuse();  // stop_live_overlays may have come just before it started
        return overlay;
    };
    tools_.keep_going = [this, keep_going = std::move(tools_.keep_going)] { return !stopping_ && keep_going(); };
}

OverlayRuns::~OverlayRuns() { stop(); }

bool OverlayRuns::start(std::optional<OverlayRun> run, const char* thread_name, std::function<void()> body,
                        const std::function<void()>& prepare) {
    std::lock_guard lock(mutex_);
    if (stopping_ || !calibration_state::begin_overlay_run(run)) return false;
    if (thread_.joinable()) thread_.join();
    if (prepare) prepare();
    try {
        thread_ = std::thread([thread_name, body = std::move(body)] {
            log::set_thread_name(thread_name);
            try {
                body();
            } catch (const std::exception& e) {
                logger.error("{} failed: {}", thread_name, e.what());
            }
            calibration_state::end_overlay_run();
        });
    } catch (...) {
        calibration_state::end_overlay_run();
        throw;
    }
    return true;
}

bool OverlayRuns::start_smartcal(Eyes eyes, bool notify) {
    return start(OverlayRun::Smartcal, "next_smartcal_overlay",
                 [this, eyes = std::move(eyes), notify] { next_smartcal_overlay(eyes, config_, refinement_(), notify, tools_); });
}

bool OverlayRuns::start_range_check(Eyes eyes, bool notify) {
    return start(OverlayRun::RangeCheck, "gaze_range_check_overlay", [this, eyes = std::move(eyes), notify] {
        gaze_range_check_overlay(eyes, config_.get()->settings, notify, tools_);
    });
}

bool OverlayRuns::start_expression_refinement(bool notify) {
    auto refinement = refinement_();
    if (!refinement) {
        logger.warning("NEXT expression refinement needs a running shared NEXT model.");
        if (notify) calibration_state::notify_user("refine.no_model");
        return false;
    }
    return start(OverlayRun::Refine, "next_expression_refine_overlay", [this, refinement = std::move(refinement), notify] {
        next_expression_refine_overlay(config_, *refinement, notify, tools_);
    });
}

bool OverlayRuns::start_ellipse(Eyes eyes, bool notify) {
    return start(std::nullopt, "overlay_ellipse_calibrate",
                 [this, eyes = std::move(eyes), notify] { overlay_ellipse_calibrate(eyes, config_, notify, tools_); });
}

bool OverlayRuns::start_center(CalibrationEye& eye) {
    return start(std::nullopt, "center_overlay_calibrate", [this, &eye] { center_overlay_calibrate(eye, config_, tools_); });
}

bool OverlayRuns::start_gaze_preview(bool notify) {
    const auto body = [this, notify] {
        const ConfigPtr config = config_.get();
        preview_.run(config->settings, notify, tools_);
        preview_running_ = false;
    };
    return start(std::nullopt, "gaze_preview_overlay", body, [this] {
        preview_.clear_stop();
        preview_running_ = true;
    });
}

void OverlayRuns::stop_gaze_preview() { preview_.request_stop(); }

bool OverlayRuns::gaze_preview_running() const { return preview_running_; }

bool OverlayRuns::join() {
    std::thread last;
    {
        std::lock_guard lock(mutex_);
        last = std::move(thread_);
    }
    if (!last.joinable()) return false;
    last.join();
    return true;
}

void OverlayRuns::wait() {
    while (join()) {
    }
}

void OverlayRuns::request_stop() {
    if (stopping_.exchange(true)) return;
    calibration_state::request_overlay_stop();
    preview_.request_stop();
    stop_live_overlays();
}

void OverlayRuns::stop() {
    request_stop();
    join();
}

std::shared_ptr<NextRefinement> OverlayRuns::active_refinement() {
    const auto coordinator = current_coordinator();
    return coordinator ? coordinator->refinement() : nullptr;
}

}  // namespace etvr
