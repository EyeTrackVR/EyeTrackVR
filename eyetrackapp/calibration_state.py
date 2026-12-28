# State shared by the calibration code
# Copyright (c) 2026 EyeTrackVR <3
# LICENSE: Babble Software Distribution License 1.0

import threading
import time


class var:
    # Per-eye velocity state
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
    # The run that has the overlay and can be asked to stop: OVERLAY_RUN_*
    overlay_run = None
    # Asks that run to stop
    overlay_stop_requested = False
    falloff_latch = False
    single_eye = True
    left_enb = 0
    right_enb = 0
    eye_wait = 10
    left_calib = False
    right_calib = False
    completed_3d_calib = 0
    # Counts recenter requests, so an eye can tell a new one from one it stopped seeing frames in the middle of
    recenter_id = 0
    # One optional centre dot shared by both NEXT eye threads, from launch until capture.
    recenter_target = None
    # (request, gaze): the model-space gaze that request made the centre, when both eyes read one shared NEXT pass
    recenter_gaze = None


OVERLAY_RUN_SMARTCAL = "smartcal"
OVERLAY_RUN_RANGE_CHECK = "range_check"
OVERLAY_RUN_REFINE = "refine"
OVERLAY_RUN_RECENTER = "recenter"


_overlay_lock = threading.Lock()


def begin_overlay_run(run: str | None) -> bool:
    # Take the overlay for run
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
    # Ask the run that has the overlay to stop (see var.overlay_run)
    if var.overlay_run is not None:
        var.overlay_stop_requested = True


def overlay_keep_going() -> bool:
    # False once the run that has the overlay was asked to stop
    return var.overlay_active and not var.overlay_stop_requested


# Recentering. settings.gui_recenter_eyes is the one request both eyes see
recenter_lock = threading.Lock()
recenter_armed: set = set()
recenter_done: set = set()
# An eye that finished waits this long, from its first frame, for the other
RECENTER_MAX_WAIT_S = 1.0
# Without frames the request expires. A NEXT target starts its own window once the dot is held.
RECENTER_REQUEST_S = 1.5


def request_recenter(settings) -> None:
    # Recenter both eyes once
    with recenter_lock:
        # Both eyes can finish before the worker releases the overlay.
        if settings.gui_recenter_eyes or var.overlay_run == OVERLAY_RUN_RECENTER:
            return
        recenter_armed.clear()
        recenter_done.clear()
        var.recenter_target = None
        var.recenter_id += 1
        request = var.recenter_id
        settings.gui_recenter_eyes = True
    timer = threading.Timer(RECENTER_REQUEST_S, _expire_recenter, (settings, request))
    timer.daemon = True
    timer.start()


def _expire_recenter(settings, request: int) -> None:
    with recenter_lock:
        if var.recenter_id == request and var.recenter_target is None:
            settings.gui_recenter_eyes = False


class RecenterTarget:
    # The overlay worker owns the timeout until both eyes finish or the dot goes away.
    def __init__(self, settings):
        self.settings = settings
        self.shown_at: float | None = None

    def pending(self) -> bool:
        with recenter_lock:
            return var.recenter_target is self and self.settings.gui_recenter_eyes

    def shown(self) -> None:
        with recenter_lock:
            self.shown_at = time.perf_counter()

    def close(self) -> None:
        with recenter_lock:
            if var.recenter_target is self:
                self.settings.gui_recenter_eyes = False
                var.recenter_target = None


def recenter_in_progress() -> bool:
    with recenter_lock:
        return bool(recenter_armed)


# Set by the app: shows the message for a lang key to the user, from any thread (it marshals onto the Tk thread)
_user_notifier = None


def set_user_notifier(notifier) -> None:
    global _user_notifier
    _user_notifier = notifier


def notify_user(key: str) -> None:
    # Tell the user about key (a lang key) if the app wired a notifier
    notifier = _user_notifier
    if notifier is not None:
        try:
            notifier(key)
        except Exception:
            pass  # the window is gone; the failure was logged by the caller


def report_overlay_failure(error, overlay, notify: bool) -> None:
    # Tell the user why an overlay run they started failed with error
    from utils.overlay_launch import OverlayExited

    if not notify:
        return
    if isinstance(error, FileNotFoundError):
        notify_user("status.overlay_missing")
    elif isinstance(error, OverlayExited) and not getattr(overlay, "signalled", False):
        notify_user("status.steamvr_not_running")
