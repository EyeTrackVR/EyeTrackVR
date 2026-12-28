"""Keep tracking responsive when the preview is paused, and diagnose UI stalls."""

import ctypes
import logging
import os
import sys
import threading
import time

logger = logging.getLogger(__name__)


class _PowerState(ctypes.Structure):
    _fields_ = [("version", ctypes.c_uint32), ("control", ctypes.c_uint32), ("state", ctypes.c_uint32)]


def request_tracking_timing():
    """Keep Windows from throttling tracking and ignoring timeBeginPeriod when hidden."""
    if sys.platform != "win32":
        return None
    # ProcessPowerThrottling. Keep unrelated bits and restore the original policy on stop.
    execution_speed, ignore_timer_resolution = 1, 4
    mask = execution_speed | (ignore_timer_resolution if sys.getwindowsversion().build >= 22000 else 0)
    try:
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        get, apply = kernel.GetProcessInformation, kernel.SetProcessInformation
        for call in (get, apply):
            call.argtypes = (ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(_PowerState), ctypes.c_uint32)
        process = ctypes.c_void_p(-1)  # current process
        old = _PowerState(1, 0, 0)
        if not get(process, 4, ctypes.byref(old), ctypes.sizeof(old)):
            raise ctypes.WinError(ctypes.get_last_error())
        new = _PowerState(1, old.control | mask, old.state & ~mask)
        if not apply(process, 4, ctypes.byref(new), ctypes.sizeof(new)):
            raise ctypes.WinError(ctypes.get_last_error())
    except (AttributeError, OSError) as exc:
        logger.debug("Windows tracking timing policy unavailable: %s", exc)
        return None

    def restore():
        if not apply(process, 4, ctypes.byref(old), ctypes.sizeof(old)):
            logger.debug("Could not restore Windows timing policy: %s", ctypes.get_last_error())

    return restore


def _thread_stacks():
    # Bug reports may include this log. Keep only file names, functions and line numbers.
    stacks = []
    frames = sys._current_frames()
    for thread in threading.enumerate():
        if thread is threading.current_thread():
            continue
        frame = frames.get(thread.ident)
        stack = []
        while frame is not None and len(stack) < 16:
            code = frame.f_code
            stack.append(f"{os.path.basename(code.co_filename)}:{frame.f_lineno} {code.co_name}")
            frame = frame.f_back
        if stack:
            stacks.append(f"{thread.name}: " + " <- ".join(stack))
    return "\n".join(stacks)


class TrackingHealth:
    def __init__(self, eyes):
        self.eyes = eyes
        self.last_tick = time.monotonic()
        self.focus = None
        self._stop = threading.Event()
        self._stalled = False
        self._sample = None
        self._sampled_focus = None
        self._last_report = -float("inf")

    def start(self):
        threading.Thread(target=self._watch, name="UI watchdog", daemon=True).start()

    def stop(self):
        self._stop.set()

    def tick(self, focus):
        self.last_tick = time.monotonic()
        self.focus = focus

    def _watch(self):
        while not self._stop.wait(1):
            try:
                self.check(time.monotonic())
            except Exception:
                # A camera can be replaced between started() and reading its counters.
                self._sample = None
                logger.debug("Skipping a tracking health sample", exc_info=True)

    def check(self, now):
        elapsed = now - self.last_tick
        if elapsed >= 8:
            if not self._stalled:
                self._stalled = True
                logger.warning("UI tick overdue by %.1f s. Thread stacks:\n%s", elapsed, _thread_stacks())
            return
        if self._stalled:
            self._stalled = False
            logger.info("UI ticks resumed")
        # Measure one sustained interval after a focus change. No Tk calls on this thread.
        focus = self.focus
        if focus != self._sampled_focus:
            self._sample = None
            self._sampled_focus = focus
        if focus is None or now - self._last_report < 10:
            return
        sample = self._sample
        if sample is None:
            self._sample = (now, focus, self._counts())
        elif sample[1] == focus and sample[2] is not None and now - sample[0] >= 3:
            rates = []
            for key, count in self._counts().items():
                before = sample[2].get(key)
                if before is not None and count >= before:
                    rates.append(f"{key}={(count - before) / (now - sample[0]):.1f}")
            if rates:
                logger.info("Tracking FPS (%s): %s", "focused" if focus else "background", ", ".join(rates))
                self._last_report = now
            self._sample = (now, focus, None)

    def _counts(self):
        counts = {}
        for eye in self.eyes:
            if not eye.started():
                continue
            tracker = eye.ransac
            side = eye.eye_id.name
            counts[f"{side} capture"] = eye._effective_camera().frame_number
            counts[f"{side} output"] = tracker.output_count
            cache = getattr(tracker, "_next_coord_cache", None)
            if tracker._next_active and cache and hasattr(cache[1], "inference_count"):
                counts["NEXT passes"] = cache[1].inference_count
        return counts
