// What Start Calibration and Refine do, wherever they are pressed: on the Tracking page, over OSC or on the SteamVR dashboard
// panel (AppUI._on_global_calibration_toggle, _on_next_refine_toggle and _osc_recalibrate in eyetrackapp.py)
#pragma once
#include <memory>

#include "calibration/overlay_runs.hpp"
#include "core/config.hpp"
#include "osc/osc_codec.hpp"
#include "pipeline/tracking_controller.hpp"

namespace etvr {

// One per app, on the UI thread except where it says "any thread". What it can't start it tells the user through
// calibration_state::notify_user. All three must outlive this
class CalibrationActions {
public:
    CalibrationActions(ConfigStore& store, TrackingController& tracking, OverlayRuns& runs);
    ~CalibrationActions();
    CalibrationActions(const CalibrationActions&) = delete;
    CalibrationActions& operator=(const CalibrationActions&) = delete;

    // Start Calibration, or Stop Calibration while calibrating(). NEXT gets Smart Calib, which needs the overlay
    // (gui_use_overlay_cal); the pixel trackers get the ellipse run in the overlay, or without it the on-screen calibration.
    // For PanelActions::recalibrate too
    void toggle_calibration();
    // An on-screen calibration or a Smart Calib runs: the button then says Stop
    bool calibrating() const;
    // The gui_osc_recalibrate_address listener. Any thread: for a message with the one argument true it starts, on the UI thread,
    // what toggle_calibration() would, without a word to the user. It never stops one; dropped once this is gone
    void osc_recalibrate(const OscArgs& args);

    // Refine lids, brows and pupils, or Clear Refinement while one is stored. For PanelActions::refine too. Throws what
    // ConfigStore::save throws
    void toggle_refinement();
    struct RefineState {
        bool available = false;  // NEXT is the tracker and an eye runs: the button is shown
        bool refined = false;    // one is stored: the button clears it
        bool operator==(const RefineState&) const = default;
    };
    // Any thread, quick. For PanelActions::refine_state too
    RefineState refine_state() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;  // posted work holds it weakly
};

}  // namespace etvr
