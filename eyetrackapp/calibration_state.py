"""State shared by the calibration code. Eye threads and the overlay
calibrations both read and write it.

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
"""

import threading


class var:
    # Per-eye velocity state. Both eye threads call cal_osc concurrently, so
    # everything that's read across eyes (velocity, last-seen position) must
    # be stored per side; otherwise eye B's "delta from previous frame"
    # computation silently uses eye A's last position as the baseline.
    # Keyed by EyeId.LEFT / EyeId.RIGHT.
    past_xy: dict = {}
    last_t: dict = {}
    velocity_rolling: dict = {}
    kp_past: dict = {}
    kp_rolling: dict = {}
    r_eye_x = 0.0
    l_eye_x = 0.0
    left_y = 0.0
    right_y = 0.0
    l_eye_velocity = 0.0
    r_eye_velocity = 0.0
    l_keypoint_noise = 0.0
    r_keypoint_noise = 0.0
    l_eye_openness = 1.0
    r_eye_openness = 1.0
    overlay_active = False
    # The run that has the overlay and can be asked to stop: OVERLAY_RUN_*.
    # None when the overlay is free or the run that has it stops another way.
    overlay_run = None
    # Asks that run to stop. It stays the active one until its overlay is
    # gone, so this is not the same as overlay_active turning false.
    overlay_stop_requested = False
    falloff_latch = False
    single_eye = True
    left_enb = 0
    right_enb = 0
    eye_wait = 10
    left_calib = False
    right_calib = False
    completed_3d_calib = 0
    # Counts recenter requests (request_recenter), so an eye can tell a new one
    # from one it stopped seeing frames in the middle of.
    recenter_id = 0
    # (request, gaze): the model-space gaze that request made the centre, when
    # both eyes read one shared NEXT pass. None once a calibration outdates it.
    recenter_gaze = None


OVERLAY_RUN_SMARTCAL = "smartcal"
OVERLAY_RUN_RANGE_CHECK = "range_check"
OVERLAY_RUN_REFINE = "refine"


_overlay_lock = threading.Lock()


def begin_overlay_run(run: str | None) -> bool:
    """Take the overlay for ``run``. False when something else has it."""
    with _overlay_lock:
        if var.overlay_active:
            return False
        var.overlay_active = True
        var.overlay_stop_requested = False
        var.overlay_run = run
        return True


def end_overlay_run() -> None:
    with _overlay_lock:
        var.overlay_run = None
        var.overlay_stop_requested = False
        var.overlay_active = False


def request_overlay_stop() -> None:
    """Ask the run that has the overlay to stop (see var.overlay_run)."""
    if var.overlay_run is not None:
        var.overlay_stop_requested = True


def overlay_keep_going() -> bool:
    """False once the run that has the overlay was asked to stop."""
    return var.overlay_active and not var.overlay_stop_requested


# Recentering. settings.gui_recenter_eyes is the one request both eyes see.
# Each eye takes its centre from the frames of a short hold, adds itself to
# recenter_done, and the last one clears the flag: NEXT in
# next_processing._next_recenter (in memory), the pupil trackers in
# osc_calibrate_filter.cal_osc (saved to the camera config). recenter_armed is
# the latter's: the eyes that have started.
recenter_lock = threading.Lock()
recenter_armed: set = set()
recenter_done: set = set()
# An eye that finished waits this long, from its first frame, for the other.
RECENTER_MAX_WAIT_S = 1.0
# A request is dropped after this, whatever the eyes did: without frames nothing
# else would clear it, and it would recenter on wherever the eyes happened to
# point when the camera came back.
RECENTER_REQUEST_S = 1.5


def request_recenter(settings) -> None:
    """Recenter both eyes once. A call while a request is under way belongs to
    it: the OSC trigger calls once per eye."""
    with recenter_lock:
        if settings.gui_recenter_eyes:
            return
        recenter_armed.clear()
        recenter_done.clear()
        var.recenter_id += 1
        request = var.recenter_id
        settings.gui_recenter_eyes = True
    timer = threading.Timer(RECENTER_REQUEST_S, _expire_recenter, (settings, request))
    timer.daemon = True
    timer.start()


def _expire_recenter(settings, request: int) -> None:
    with recenter_lock:
        if var.recenter_id == request:
            settings.gui_recenter_eyes = False


def recenter_in_progress() -> bool:
    with recenter_lock:
        return bool(recenter_armed)


# Set by the app: shows the message for a lang key to the user, from any thread
# (it marshals onto the Tk thread). Unset in tests and headless runs.
_user_notifier = None


def set_user_notifier(notifier) -> None:
    global _user_notifier
    _user_notifier = notifier


def notify_user(key: str) -> None:
    """Tell the user about ``key`` (a lang key) if the app wired a notifier."""
    notifier = _user_notifier
    if notifier is not None:
        try:
            notifier(key)
        except Exception:
            pass  # the window is gone; the failure was logged by the caller


def report_overlay_failure(error, overlay, notify: bool) -> None:
    """Tell the user why an overlay run they started failed with ``error``
    (``overlay`` is its OverlaySession, None when it never launched). Only a
    missing binary, or an overlay that quit before its first signal (no
    SteamVR), is worth a dialog: a later exit is the user closing it, SteamVR
    quitting mid-run or the app shutting down. Runs triggered from VR pass
    ``notify=False``: nobody is at the desktop to read it."""
    from utils.overlay_launch import OverlayExited

    if not notify:
        return
    if isinstance(error, FileNotFoundError):
        notify_user("status.overlay_missing")
    elif isinstance(error, OverlayExited) and not getattr(overlay, "signalled", False):
        notify_user("status.steamvr_not_running")
