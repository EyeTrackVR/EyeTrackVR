# Classic calibrations and recentering driven by the in-headset overlay
# Copyright (c) 2026 EyeTrackVR <3
# LICENSE: Babble Software Distribution License 1.0

import logging
import math
import socket
import struct
import threading
import time

import numpy as np

from calibration_state import (
    OVERLAY_RUN_RECENTER,
    RECENTER_REQUEST_S,
    RecenterTarget,
    begin_overlay_run,
    end_overlay_run,
    overlay_keep_going,
    recenter_in_progress,
    report_overlay_failure,
    var,
)
from next_smartcal import OVERLAY_GAZE_RANGE_DEFAULT, parse_overlay_gaze_range
from utils import gaze_preview
from utils.async_call import Async
from utils.misc_utils import PlaySound, SND_ASYNC, SND_FILENAME, resource_path
from utils.overlay_launch import (
    CMD_DOT,
    CMD_HIDE_TEXT,
    CMD_START_PASS,
    SIG_DOT_HELD,
    SIG_PASS_RUNNING,
    SIG_READY,
    OverlayExited,
    OverlaySession,
    OverlayStopped,
)

logger = logging.getLogger(__name__)


@Async
def center_overlay_calibrate(self):
    if not begin_overlay_run(None):
        return
    try:
        with OverlaySession("center") as overlay:
            overlay.recv()  # the overlay's only signal: the centre dot was shown
            overlay.finish()
    except (OSError, struct.error) as e:
        logger.warning(
            "Center-overlay calibration failed (%s). Make sure SteamVR is running.",
            e,
        )
    finally:
        if not recenter_in_progress():
            self.settings.gui_recenter_eyes = False
        self.calibration_start_time = None
        end_overlay_run()


@Async
def next_recenter_overlay(target: RecenterTarget) -> None:
    # Classic centre mode fades out as it signals. Interactive holds the dot
    # until we ask it to quit, so both eyes can settle and sample it.
    if not begin_overlay_run(OVERLAY_RUN_RECENTER):
        logger.info("NEXT recenter skipped: the headset overlay is busy.")
        target.close()
        return

    def keep_going():
        return overlay_keep_going() and target.pending()

    try:
        with OverlaySession("interactive", timeout=10.0) as overlay:
            try:
                overlay.wait_for(SIG_READY, keep_going)
                overlay.send(CMD_START_PASS)
                overlay.send(CMD_HIDE_TEXT)
                overlay.wait_for(SIG_PASS_RUNNING, keep_going)
                overlay.send(CMD_DOT, 0.0, 0.0)
                overlay.wait_for(SIG_DOT_HELD, keep_going)
                target.shown()
                overlay.pause(RECENTER_REQUEST_S, keep_going)
            except OverlayStopped:
                pass  # the eyes finished, or the app stopped the run
            finally:
                target.close()  # no late sample while the runtime fades out
                overlay.quit_interactive()
    except (OSError, struct.error) as e:
        logger.warning("NEXT recenter failed (%s). Check the headset runtime and calibration-overlay.log.", e)
    finally:
        target.close()  # also cancel if the session could not start
        end_overlay_run()


@Async
def overlay_calibrate_3d(self):
    if not begin_overlay_run(None):
        return
    try:
        with OverlaySession() as overlay:
            while var.overlay_active:
                message = struct.unpack("!l", overlay.recv())[0]
                self.settings.gui_recenter_eyes = False
                self.settings.grab_3d_point = True
                logger.debug("3D overlay calibration message: %s", message)
                if message == 9:
                    overlay.finish()
                    break
    except (OSError, struct.error) as e:
        logger.warning(
            "3D calibration overlay error (%s). Make sure SteamVR is running.",
            e,
        )
    finally:
        self.settings.gui_recenter_eyes = False
        end_overlay_run()


_gaze_preview_stop = threading.Event()


def stop_gaze_preview() -> None:
    _gaze_preview_stop.set()


@Async
def gaze_preview_overlay(settings, *, notify: bool = False) -> None:
    # Show the output gaze live in the headset until stopped or the overlay is closed
    if not begin_overlay_run(None):
        return
    overlay = None
    _gaze_preview_stop.clear()
    gaze_preview.set_running(True)
    stream = gaze_preview.GazePreviewStream(settings)
    try:
        with OverlaySession("preview", timeout=30.0) as overlay:
            while struct.unpack(">i", overlay.recv(16)[:4])[0] != gaze_preview.SIG_READY:
                pass
            from localization import tr

            stream.send_text(tr("tracking.preview_panel"))
            gaze_preview.set_active(stream)
            # The overlay sends nothing more; it runs until stopped or closed
            while not _gaze_preview_stop.wait(0.25):
                code = overlay.process.poll()
                if code is not None:
                    raise OverlayExited(f"calibration overlay exited with code {code}")
            gaze_preview.set_active(None)
            stream.quit()
            overlay.finish()
    except (OSError, struct.error) as e:
        logger.warning("Gaze preview overlay stopped (%s). Make sure SteamVR is running.", e)
        report_overlay_failure(e, overlay, notify)
    finally:
        gaze_preview.set_active(None)
        gaze_preview.set_running(False)
        stream.close()
        end_overlay_run()


def _mark_next_classic_calibration_active(eye_processor) -> None:
    # Record whether the latest ellipse fit belongs to NEXT or a pixel tracker
    eye_processor.config.next_classic_calibration_active = bool(getattr(eye_processor, "_next_active", False))


# -- Overlay ellipse calibration (port 2112) --

# The overlay's opening orbit: anything shorter hasn't seen the full gaze range
ELLIPSE_PARTIAL_MIN_S = 9.0

# The fit below sizes the ellipse by how far the pupil travelled
_ELLIPSE_RANGE_SCALE_MAX = 3.0


def ellipse_range_scale(gaze_range) -> tuple:
    # : how many times further the overlay's default dot range reaches than gaze_range, the range it really used
    if gaze_range is None:
        return 1.0, 1.0

    def tan(degrees):
        return math.tan(math.radians(degrees))

    def bounded(scale):
        return min(_ELLIPSE_RANGE_SCALE_MAX, max(1.0 / _ELLIPSE_RANGE_SCALE_MAX, scale))

    yaw, top, bottom, _centre = gaze_range
    full_yaw, full_top, full_bottom, _centre = OVERLAY_GAZE_RANGE_DEFAULT
    return bounded(tan(full_yaw) / tan(yaw)), bounded((tan(full_top) - tan(full_bottom)) / (tan(top) - tan(bottom)))


def _overlay_ellipse_scale(overlay) -> tuple:
    # ellipse_range_scale for the range this overlay run logged
    try:
        gaze_range = parse_overlay_gaze_range(overlay.log_text())
    except Exception:
        logger.exception("Ellipse cal: could not read the overlay's dot range")
        gaze_range = None
    scale = ellipse_range_scale(gaze_range)
    if gaze_range is None:
        logger.warning("Ellipse cal: the overlay did not report where it drew the dots; assuming its full range.")
    elif max(abs(scale[0] - 1.0), abs(scale[1] - 1.0)) > 0.01:
        logger.info(
            "Ellipse cal: the dots spanned +-%.1f deg sideways and %.1f..%.1f deg elevation, less than the full "
            "range, so the fit is scaled %.2fx sideways and %.2fx vertically.",
            *gaze_range[:3],
            *scale,
        )
    return scale


def _fit_and_save_ellipse(ep, scale) -> bool:
    # Fit an eye's ellipse from its samples, grown by scale (sideways, vertical), and save it
    evecs, axes = ep.cal.fit_ellipse()
    if isinstance(evecs, int) and isinstance(axes, int) and evecs == 0 and axes == 0:
        return False
    axes = np.asarray(axes, dtype=float) * np.asarray(scale, dtype=float)
    ep.cal.axes = axes
    ep.config.calib_evecs = list(evecs.tolist() if hasattr(evecs, "tolist") else evecs)
    ep.config.calib_axes = axes.tolist()
    if ep.cal.center is not None:
        ep.config.calib_XOFF = float(ep.cal.center[0])
        ep.config.calib_YOFF = float(ep.cal.center[1])
    _mark_next_classic_calibration_active(ep)
    ep.baseconfig.save()
    return True


@Async
def overlay_ellipse_calibrate(eye_processors: list, settings, baseconfig, *, notify: bool = False) -> None:
    # Launch the overlay in ellipse-calibration mode
    if not begin_overlay_run(None):
        return
    overlay = None
    try:
        with OverlaySession("ellipse") as overlay:
            # Reset calibration samples so this run starts fresh
            for ep in eye_processors:
                ep.cal.xs = []
                ep.cal.ys = []
                ep.cal.fitted = False

            sampling_started = None
            while var.overlay_active:
                try:
                    data = overlay.recv()
                except (socket.timeout, OverlayExited) as e:
                    logger.warning("Overlay ellipse calibration ended early: %s", e)
                    report_overlay_failure(e, overlay, notify)
                    # Save a partial fit if enough of the path was sampled before the overlay stopped
                    _enough_sampled = (
                        sampling_started is not None and time.monotonic() - sampling_started >= ELLIPSE_PARTIAL_MIN_S
                    )
                    _saved_partial = False
                    scale = _overlay_ellipse_scale(overlay) if _enough_sampled else (1.0, 1.0)
                    for ep in eye_processors:
                        ep._ellipse_collect_active = False
                        if _enough_sampled and len(ep.cal.xs) >= 2 and _fit_and_save_ellipse(ep, scale):
                            logger.info(
                                "Ellipse cal: partial fit saved from %d samples (overlay stopped)",
                                len(ep.cal.xs),
                            )
                            _saved_partial = True
                    if _saved_partial:
                        settings.calib_mode = "classic"
                        PlaySound(resource_path("assets/audio/completed.wav"), SND_FILENAME | SND_ASYNC)
                    break
                if not data or len(data) < 4:
                    continue

                signal = struct.unpack("!l", data)[0]

                if signal == 0:
                    # Start continuous per-frame sampling
                    logger.debug("Overlay ellipse calibration: sampling started")
                    sampling_started = time.monotonic()
                    for ep in eye_processors:
                        ep._ellipse_collect_active = True

                elif signal == 9:
                    # Stop sampling, fit, and save
                    scale = _overlay_ellipse_scale(overlay)
                    for ep in eye_processors:
                        ep._ellipse_collect_active = False
                        if _fit_and_save_ellipse(ep, scale):
                            logger.info("Ellipse cal: fitted from %d samples", len(ep.cal.xs))
                    settings.calib_mode = "classic"
                    PlaySound(resource_path("assets/audio/completed.wav"), SND_FILENAME | SND_ASYNC)
                    overlay.finish()
                    break

    except (OSError, struct.error) as e:
        logger.warning("Ellipse overlay calibration error: %s", e)
        report_overlay_failure(e, overlay, notify)
    finally:
        # Always clear collect flag so cal_osc doesn't keep sampling
        for ep in eye_processors:
            ep._ellipse_collect_active = False
        end_overlay_run()
