// Both eyes together: the camera source fields, the setup mode, and which cameras run
// (apply_camera_inputs and its neighbours in eyetrackapp.py, RecenterButton in tracking_actions.py, and what the setup wizard
// does through its AppAdapter)
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "camera/psvr2_toolkit.hpp"
#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"
#include "osc/osc_message.hpp"
#include "pipeline/calibration_eye.hpp"
#include "pipeline/capture_sources.hpp"
#include "pipeline/eye_runtime.hpp"
#include "platform/os.hpp"

namespace etvr {

// The texts of the two source fields: a label of the source list, or a typed address. "" for none
struct SourceFields {
    std::string left, right;
    bool operator==(const SourceFields&) const = default;
};

// The setup mode ("etvr", "bigscreen" or "frame") to open with. An unknown one, or "frame" off the headset, is "etvr". On the
// Steam Frame with no source set it is "frame"
std::string startup_setup_mode(const Config& config, bool on_steam_frame);
// The fields after a change to this mode. "frame" always has the headset's two cameras; the other modes drop those, and "etvr"
// also the PSVR2's, whose one picture holds both eyes
SourceFields fields_for_mode(std::string_view mode, const SourceFields& fields, const SourceMap& labels);

struct ReboundEyes {
    bool left = false;
    bool right = false;
};
// A webcam was found at a new address, new_source ("uvc:Name@Address"), by this eye's camera. Moves that eye's field to it, and
// both when they had one source; a field that is not on a webcam of this name is left alone. A label stays in the field and
// gets the new source in labels. Returns whose field moved: those capture_source fields must follow
ReboundEyes rebind_fields(SourceFields& fields, SourceMap& labels, EyeId eye, std::string_view new_source);

struct TrackingControllerDeps {
    EyeRuntimeDeps eye;  // for both eyes
    ScanSearches searches = ScanSearches::real();
    bool steam_frame = os::is_steam_frame();
    bool psvr2_supported = psvr2::supported();
    std::function<void(bool high)> timer_resolution = os::set_timer_resolution;  // high while an eye runs
    std::function<double()> clock = now_s;
};

// One per app. For the UI thread, except what says "any thread"
class TrackingController {
public:
    // Reads fields and setup mode from the configuration, and does what set_setup_mode does except for starting cameras (it may
    // save). Starts nothing: apply_sources() does. start_paused: the app starts hidden in the background.
    // store and osc must outlive this
    TrackingController(ConfigStore& store, OscQueue& osc, TrackingControllerDeps deps = {}, bool start_paused = false);
    // As ~EyeRuntime: waits for every thread and for a running scan
    ~TrackingController();
    TrackingController(const TrackingController&) = delete;
    TrackingController& operator=(const TrackingController&) = delete;

    // Once per UI frame, on every page and also while hidden: a webcam that came back at a new address goes into the fields and
    // the configuration, the save of save_soon(), and out of Cropping mode when NEXT is selected
    void tick();

    // ---- The eyes ----

    EyeRuntime& eye(EyeId id);  // Left or Right. The same object for the controller's life. Any thread
    bool any_started() const;   // any thread
    std::vector<EyeRuntime*> started_eyes();          // right first
    std::vector<CalibrationEye*> calibration_eyes();  // their processors. For OverlayRuns

    // Cropping mode for one eye, or nullopt for Tracking mode
    void set_cropping(std::optional<EyeId> eye);
    std::optional<EyeId> cropping() const;

    // Saves the configuration 0.45 s after the last call. For edits that come in bursts: ROI, rotation
    void save_soon();
    // Saves now when a save is pending. Failures are logged
    void flush_save();

    // ---- Source fields ----

    const SourceFields& fields() const;
    void set_field(EyeId eye, std::string text);  // changes only the text: apply_sources() takes it up
    std::vector<std::string> source_choices() const;  // for both dropdowns: "", PSVR2 (in its mode), then the last scan's
    const SourceMap& source_labels() const;
    const CameraDeps& camera_deps() const;

    // Looks for cameras in the background. The labels fill up as results come, and a field that holds a found source shows its
    // label. on_update runs on the UI thread after each step, not after the controller is gone; done is true in the last call.
    // When a newer scan was started, only that last call comes, with the labels of the newer one
    using ScanUpdate = std::function<void(const SourceMap& labels, bool done)>;
    void scan(ScanUpdate on_update = {});

    // Connect: stores the fields as capture sources and starts the cameras for them, one camera for both eyes when they are the
    // same. In "bigscreen" mode the right field follows the left. Eyes that already run on these sources go on; others are
    // stopped first, which blocks up to 1 s. Writes tracker_single_eye and eye_display_id, and saves when something changed
    // (throws what ConfigStore::save throws). Does nothing while paused
    void apply_sources();
    // Puts these sources into the fields, by their labels where known, and applies them. For the wizard and the Quest's offer
    // to switch (quest_link::current_switch_offer)
    void set_sources(const CaptureSource& left, const CaptureSource& right);

    // ---- Setup mode ----

    const std::string& setup_mode() const;
    // Stores the mode (gui_setup_mode), and the model variant that goes with it unless the user picked one. Applies the sources
    // when fields_for_mode changed them
    void set_setup_mode(std::string_view mode);

    // The wizard's headset choice, see app_mode in capture_sources.hpp
    std::string headset() const;
    // set_setup_mode, then the headset's model variant, which counts as the user's own pick for "psvr" only. "bigscreen" and
    // "psvr" also undo both eyes' rotation and mirroring: their cameras sit upright. Saves
    void choose_headset(std::string_view headset);
    std::vector<std::string_view> headsets() const;  // to offer: "frame" only on the Steam Frame
    // The wizard was finished or skipped: saves gui_setup_wizard_done. A PSVR2 without a source gets the Toolkit's
    void finish_setup();

    // ---- Run in background (background_mode.hpp) ----

    // Starts or stops tracking as TrackingGate says. Call every UI frame: looks once a second, or now with force.
    // running_game: the VR game's name or "", asked only while gui_background_mode is on. True when it looked
    bool background_tick(bool window_visible, const std::function<std::string()>& running_game, bool force = false);
    bool paused() const;
    std::string background_status() const;  // translated, for the tray: waiting for a game, tracking one, or tracking

    // ---- Calibration ----

    // The Recenter Eyes button is enabled: not during a calibration, nor when only a Quest without NEXT runs
    bool recenter_available() const;
    // Its click: one request for both eyes. Without a running eye it tells the user (calibration_state::notify_user)
    void press_recenter();

    // LEAP's on-screen calibration. calibration/calibration_actions chooses between it and an overlay run
    bool calibration_running() const;
    void start_calibration();  // on every started eye
    void stop_calibration();   // on both, without a fit

    // ---- App exit ----

    void request_stop();           // both eyes, without waiting. Nothing starts after it
    void stop(double timeout_s);   // request_stop() and flush_save(), waits up to timeout_s in all, resets the timer resolution

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
