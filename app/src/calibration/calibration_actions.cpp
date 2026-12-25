#include "calibration/calibration_actions.hpp"

#include <vector>

#include "calibration/next_refine_overlay.hpp"
#include "core/calibration_state.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "pipeline/next_processing.hpp"

namespace etvr {
namespace {

const log::Logger logger("calibration_actions");

bool smartcal_runs() { return calibration_state::overlay_run() == calibration_state::OverlayRun::Smartcal; }

}  // namespace

struct CalibrationActions::Impl {
    ConfigStore& store;
    TrackingController& tracking;
    OverlayRuns& runs;

    // An overlay run on the started eyes: Smart Calib for NEXT, else the ellipse
    void start_overlay_run(bool notify) {
        std::vector<CalibrationEye*> eyes = tracking.calibration_eyes();
        if (eyes.empty()) {
            if (notify) calibration_state::notify_user("status.no_camera");
            return;
        }
        if (next_selected(store.get()->settings)) {
            runs.start_smartcal(std::move(eyes), notify);
            return;
        }
        store.edit([](Config& c) { c.settings.calib_mode = "classic"; }, true);
        runs.start_ellipse(std::move(eyes), notify);
    }

    void recalibrate_from_osc() {
        const ConfigPtr config = store.get();
        if (config->settings.gui_use_overlay_cal) {
            start_overlay_run(false);
        } else if (next_selected(config->settings)) {
            logger.warning(
                "OSC recalibrate ignored: NEXT Smart Calib requires the SteamVR overlay. Enable 'Use SteamVR Overlay for "
                "Calibration' in General Settings, or switch to another tracker for the classic on-screen calibration.");
        } else {
            tracking.start_calibration();
        }
    }
};

CalibrationActions::CalibrationActions(ConfigStore& store, TrackingController& tracking, OverlayRuns& runs)
    : impl_(std::make_shared<Impl>(Impl{store, tracking, runs})) {}
CalibrationActions::~CalibrationActions() = default;

void CalibrationActions::toggle_calibration() {
    if (smartcal_runs()) {
        calibration_state::request_overlay_stop();
        return;
    }
    const ConfigPtr config = impl_->store.get();
    if (config->settings.gui_use_overlay_cal) {
        impl_->start_overlay_run(true);
    } else if (next_selected(config->settings)) {
        logger.warning(
            "NEXT Smart Calib requires the SteamVR overlay. Enable 'Use SteamVR Overlay for Calibration' in General Settings, or "
            "switch to another tracker for the classic on-screen calibration.");
        calibration_state::notify_user("status.next_needs_overlay");
    } else if (impl_->tracking.calibration_running()) {
        impl_->tracking.stop_calibration();
    } else {
        impl_->tracking.start_calibration();
    }
}

bool CalibrationActions::calibrating() const { return smartcal_runs() || impl_->tracking.calibration_running(); }

void CalibrationActions::osc_recalibrate(const OscArgs& args) {
    if (!single_bool(args).value_or(false)) return;
    ui_thread::post([weak = std::weak_ptr<Impl>(impl_)] {
        if (const auto impl = weak.lock()) impl->recalibrate_from_osc();
    });
}

void CalibrationActions::toggle_refinement() {
    if (refine_state().refined) {
        reset_next_expression_refinement(impl_->store);
    } else if (!impl_->tracking.any_started()) {
        calibration_state::notify_user("status.no_camera");
    } else {
        impl_->runs.start_expression_refinement(true);
    }
}

CalibrationActions::RefineState CalibrationActions::refine_state() const {
    const ConfigPtr config = impl_->store.get();
    return {next_selected(config->settings) && impl_->tracking.any_started(), config->settings.next_refine_expression.has_value()};
}

}  // namespace etvr
