#include "core/calibration_state.hpp"

#include <exception>
#include <memory>
#include <mutex>
#include <utility>

namespace etvr::calibration_state {
namespace {

struct Overlay {
    std::mutex mutex;
    bool active = false;
    bool stop_requested = false;
    std::optional<OverlayRun> run;
} overlay;

// Eyes as a bit set
constexpr unsigned bit(EyeId eye) { return 1u << static_cast<int>(eye); }

struct Recenter {
    std::mutex mutex;
    int id = 0;
    unsigned armed = 0;
    unsigned done = 0;
    std::optional<SharedCentre> shared_centre;
} recenter;

using Notifier = std::function<void(std::string_view key)>;
std::mutex notifier_mutex;
std::shared_ptr<const Notifier> user_notifier;

unsigned expected_eyes(EyeId eye, bool both_eyes) { return both_eyes ? bit(EyeId::Left) | bit(EyeId::Right) : bit(eye); }

void set_request(ConfigStore& store, bool on) {
    if (store.get()->settings.gui_recenter_eyes == on) return;
    store.edit([on](Config& c) { c.settings.gui_recenter_eyes = on; });
}

void expire_recenter(ConfigStore& store, int request) {
    std::lock_guard lock(recenter.mutex);
    if (recenter.id == request) set_request(store, false);
}

}  // namespace

bool begin_overlay_run(std::optional<OverlayRun> run) {
    std::lock_guard lock(overlay.mutex);
    if (overlay.active) return false;
    overlay.active = true;
    overlay.stop_requested = false;
    overlay.run = run;
    return true;
}

void end_overlay_run() {
    std::lock_guard lock(overlay.mutex);
    overlay.run.reset();
    overlay.stop_requested = false;
    overlay.active = false;
}

bool overlay_active() {
    std::lock_guard lock(overlay.mutex);
    return overlay.active;
}

std::optional<OverlayRun> overlay_run() {
    std::lock_guard lock(overlay.mutex);
    return overlay.run;
}

void request_overlay_stop() {
    std::lock_guard lock(overlay.mutex);
    if (overlay.run) overlay.stop_requested = true;
}

bool overlay_keep_going() {
    std::lock_guard lock(overlay.mutex);
    return overlay.active && !overlay.stop_requested;
}

void request_recenter(ConfigStore& store, const Schedule& schedule) {
    int request = 0;
    {
        std::lock_guard lock(recenter.mutex);
        if (store.get()->settings.gui_recenter_eyes) return;
        recenter.armed = recenter.done = 0;
        request = ++recenter.id;
        set_request(store, true);
    }
    schedule(kRecenterRequestS, [&store, request] { expire_recenter(store, request); });
}

int recenter_id() {
    std::lock_guard lock(recenter.mutex);
    return recenter.id;
}

bool recenter_in_progress() {
    std::lock_guard lock(recenter.mutex);
    return recenter.armed != 0;
}

void recenter_arm(EyeId eye) {
    std::lock_guard lock(recenter.mutex);
    recenter.armed |= bit(eye);
    recenter.done &= ~bit(eye);
}

bool recenter_done(EyeId eye) {
    std::lock_guard lock(recenter.mutex);
    return (recenter.done & bit(eye)) != 0;
}

void recenter_mark_done(EyeId eye) {
    std::lock_guard lock(recenter.mutex);
    recenter.done |= bit(eye);
}

bool recenter_try_finish(ConfigStore& store, EyeId eye, bool both_eyes, double waited_s) {
    std::lock_guard lock(recenter.mutex);
    const unsigned waiting = (recenter.armed | expected_eyes(eye, both_eyes)) & ~recenter.done;
    if (waiting != 0 && waited_s < kRecenterMaxWaitS) return false;
    recenter.armed = recenter.done = 0;
    set_request(store, false);
    return true;
}

bool recenter_leave(EyeId eye) {
    std::lock_guard lock(recenter.mutex);
    const bool was_done = (recenter.done & bit(eye)) != 0;
    recenter.armed &= ~bit(eye);
    recenter.done &= ~bit(eye);
    return was_done;
}

void recenter_arm_next(EyeId eye) {
    std::lock_guard lock(recenter.mutex);
    recenter.done &= ~bit(eye);
}

NextRecenterStep recenter_finish_next(ConfigStore& store, EyeId eye, bool both_eyes, int request, ModelGaze gaze, bool shared,
                                      double waited_s) {
    std::lock_guard lock(recenter.mutex);
    NextRecenterStep step;
    if (shared && (recenter.done & bit(eye)) == 0) {
        if (!recenter.shared_centre || recenter.shared_centre->request != request) recenter.shared_centre = SharedCentre{request, gaze};
        step.centre = recenter.shared_centre->gaze;
    }
    recenter.done |= bit(eye);
    if ((expected_eyes(eye, both_eyes) & ~recenter.done) == 0 || waited_s >= kRecenterMaxWaitS) {
        recenter.done = 0;
        set_request(store, false);
        step.finished = true;
    }
    return step;
}

std::optional<SharedCentre> recenter_shared_centre() {
    std::lock_guard lock(recenter.mutex);
    return recenter.shared_centre;
}

void clear_recenter_shared_centre() {
    std::lock_guard lock(recenter.mutex);
    recenter.shared_centre.reset();
}

void set_user_notifier(std::function<void(std::string_view key)> notifier) {
    std::lock_guard lock(notifier_mutex);
    user_notifier = notifier ? std::make_shared<const Notifier>(std::move(notifier)) : nullptr;
}

void notify_user(std::string_view key) {
    std::shared_ptr<const Notifier> notifier;
    {
        std::lock_guard lock(notifier_mutex);
        notifier = user_notifier;
    }
    if (!notifier) return;
    try {
        (*notifier)(key);
    } catch (const std::exception&) {
        // The window is gone; the caller logged the failure
    }
}

void report_overlay_failure(OverlayFailure failure, bool signalled, bool notify) {
    if (!notify) return;
    if (failure == OverlayFailure::MissingBinary) {
        notify_user("status.overlay_missing");
    } else if (failure == OverlayFailure::Exited && !signalled) {
        notify_user("status.steamvr_not_running");
    }
}

}  // namespace etvr::calibration_state
