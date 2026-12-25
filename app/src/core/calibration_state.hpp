// What the calibration runs and both eyes' trackers share (calibration_state.py). Every function is thread-safe and quick.
// None may be called from inside a ConfigStore::edit() change: the recenter functions edit the configuration themselves
#pragma once
#include <functional>
#include <optional>
#include <string_view>

#include "core/config.hpp"
#include "core/eye.hpp"
#include "core/ui_thread.hpp"

namespace etvr::calibration_state {

// -- the in-headset overlay: one run at a time --

// The runs the user can ask to stop
enum class OverlayRun { Smartcal, RangeCheck, Refine };

// Takes the overlay; false when another run has it. nullopt: a run that can't be asked to stop (center, ellipse, 3D, preview)
bool begin_overlay_run(std::optional<OverlayRun> run);
void end_overlay_run();
bool overlay_active();
std::optional<OverlayRun> overlay_run();
// Does nothing when no stoppable run has the overlay
void request_overlay_stop();
// False once the run that has the overlay was asked to stop, or when none has it
bool overlay_keep_going();

// begin and end as a scope: if (!guard) return;
class OverlayRunGuard {
public:
    explicit OverlayRunGuard(std::optional<OverlayRun> run) : taken_(begin_overlay_run(run)) {}
    ~OverlayRunGuard() {
        if (taken_) end_overlay_run();
    }
    OverlayRunGuard(const OverlayRunGuard&) = delete;
    OverlayRunGuard& operator=(const OverlayRunGuard&) = delete;
    explicit operator bool() const { return taken_; }

private:
    bool taken_;
};

// -- recentering: Settings::gui_recenter_eyes is the one request both eyes see --

// An eye that finished waits this long, from its first frame, for the other
inline constexpr double kRecenterMaxWaitS = 1.0;
// A request is dropped after this, whatever the eyes did: without frames nothing else would clear it
inline constexpr double kRecenterRequestS = 1.5;

// Runs work once after some seconds, on any thread
using Schedule = std::function<void(double seconds, std::function<void()> work)>;

// Recenters both eyes once. Ignored while a request is open. store must outlive the scheduled expiry
void request_recenter(ConfigStore& store, const Schedule& schedule = ui_thread::post_after);
// Counts the requests, so an eye can tell a new one from one it stopped seeing frames in the middle of
int recenter_id();
// A pixel tracker's eye is still answering a request
bool recenter_in_progress();

// Pixel trackers (trackers/osc_calibrate_filter), called on each eye's tracking thread:
void recenter_arm(EyeId eye);  // the eye's first frame of a request: waited for, not done
bool recenter_done(EyeId eye);
void recenter_mark_done(EyeId eye);
// Closes the request (and clears gui_recenter_eyes, without saving) once every armed or expected eye is done or waited_s,
// counted from this eye's recenter_arm, reaches kRecenterMaxWaitS. both_eyes: Config::eye_display_id is Both
bool recenter_try_finish(ConfigStore& store, EyeId eye, bool both_eyes, double waited_s);
// The request ended without this eye closing it. True when the eye had finished, so its centre still needs saving
bool recenter_leave(EyeId eye);

// NEXT (pipeline/next_processing). A gaze in the model's own units
struct ModelGaze {
    double x = 0;
    double y = 0;
};
struct SharedCentre {
    int request = 0;  // the recenter_id() it answers
    ModelGaze gaze;
};
struct NextRecenterStep {
    std::optional<ModelGaze> centre;  // set: use this one instead of the eye's own gaze
    bool finished = false;            // the request is closed
};
void recenter_arm_next(EyeId eye);  // not done; unlike recenter_arm it does not show in recenter_in_progress()
// The eye held its gaze long enough: marks it done, and closes the request like recenter_try_finish (expected eyes only).
// shared: both eyes read one model pass, so the first eye's gaze becomes the centre of both. request: the recenter_id()
// the eye armed for. waited_s: seconds since then
NextRecenterStep recenter_finish_next(ConfigStore& store, EyeId eye, bool both_eyes, int request, ModelGaze gaze, bool shared,
                                      double waited_s);
// The centre the last shared pass took, for an eye that missed the request
std::optional<SharedCentre> recenter_shared_centre();
void clear_recenter_shared_centre();

// -- messages to the user --

// Shows the message for a lang key. Called from any thread, so it must marshal to the UI itself. nullptr removes it
void set_user_notifier(std::function<void(std::string_view key)> notifier);
// Does nothing without a notifier; exceptions from it are swallowed
void notify_user(std::string_view key);

enum class OverlayFailure {
    MissingBinary,  // the overlay is not installed (Python's FileNotFoundError)
    Exited,         // it quit by itself (OverlayExited)
    Other,
};
// Tells the user why an overlay run they started failed. signalled: the overlay had sent something, so SteamVR ran.
// notify false (a run nobody clicked for) says nothing
void report_overlay_failure(OverlayFailure failure, bool signalled, bool notify);

}  // namespace etvr::calibration_state
