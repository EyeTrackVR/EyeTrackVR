"""The per-user NEXT expression refinement run: a guided sequence in the
overlay (next_refinement.ExpressionCaptureController), then the fit, stored in
settings.next_refine_expression.

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
"""

import logging
import struct
import time

from calibration_state import (
    OVERLAY_RUN_REFINE,
    begin_overlay_run,
    end_overlay_run,
    notify_user,
    overlay_keep_going,
    report_overlay_failure,
)
from next_refinement import (
    STEP_CLOSED,
    STEP_SQUEEZE,
    ExpressionCaptureController,
    expression_steps,
    fit_expression_refinement,
)
from utils.async_call import Async
from utils.misc_utils import PlaySound, SND_ASYNC, SND_FILENAME, resource_path
from utils.overlay_launch import (
    CMD_DOT,
    CMD_END_PASS,
    CMD_QUIT,
    CMD_START_PASS,
    CMD_TEXT,
    SIG_DOT_HELD,
    SIG_PASS_ENDED,
    SIG_PASS_RUNNING,
    SIG_READY,
    OverlaySession,
    OverlayStopped,
)

logger = logging.getLogger(__name__)

POLL_S = 0.05
RESULT_S = 4.0
# Steps done with the eyes shut end on a sound, since the text cannot be read.
_CHIME_AFTER = (STEP_CLOSED, STEP_SQUEEZE)


def active_refinement():
    """The running shared NEXT model's NextRefinement, or None."""
    try:
        from next_stereo_model import current_coordinator

        return getattr(current_coordinator(), "refinement", None)
    except Exception:
        return None


def run_capture(overlay, controller, keep_going=overlay_keep_going, clock=time.monotonic) -> None:
    """Drive the overlay through the controller's steps until it is done."""
    from localization import tr

    overlay.wait_for(SIG_READY, keep_going)
    overlay.send_text(CMD_TEXT, tr("refine.intro"))
    overlay.send(CMD_START_PASS)
    overlay.wait_for(SIG_PASS_RUNNING, keep_going)
    while True:
        for kind, value in controller.tick(clock()):
            if kind == "text":
                overlay.send_text(CMD_TEXT, tr(value))
            elif kind == "dot":
                overlay.send(CMD_DOT, *value)
                overlay.wait_for(SIG_DOT_HELD, keep_going)
            elif kind == "captured" and value in _CHIME_AFTER:
                PlaySound(resource_path("assets/audio/completed.wav"), SND_FILENAME | SND_ASYNC)
        if controller.done:
            break
        overlay.pause(POLL_S, keep_going)
    overlay.send(CMD_END_PASS)
    overlay.wait_for(SIG_PASS_ENDED, keep_going)


def fit_and_store(refinement, controller, frames, settings, baseconfig):
    """Fit the expression refinement from the recorded frames and store it;
    a failed fit keeps the previous one. Returns the new state or None."""
    state = fit_expression_refinement(controller.step_frames(frames), refinement.model, refinement.feat_dim)
    if state is None:
        logger.warning(
            "NEXT expression refinement: not enough usable frames (%d recorded); kept the previous one.", len(frames)
        )
        return None
    settings.next_refine_expression = state.to_dict()
    baseconfig.save()
    for key, eye in state.eyes.items():
        logger.info(
            "NEXT expression refinement (%s): adapter %s, lid closed %.3f wide %.3f, pupil range %s",
            key,
            "on" if eye.adapter is not None else "off (did not beat the model)",
            eye.surface.closed if eye.surface else float("nan"),
            eye.surface.wide if eye.surface else float("nan"),
            eye.pupil_range,
        )
    return state


def reset_next_expression_refinement(baseconfig) -> None:
    """Forget the per-user expression refinement (the session gaze refinement stays)."""
    baseconfig.settings.next_refine_expression = None
    baseconfig.save()
    logger.info("NEXT expression refinement cleared.")


@Async
def next_expression_refine_overlay(settings, baseconfig, *, notify: bool = False) -> None:
    """Run the guided expression capture in the overlay and fit the result."""
    refinement = active_refinement()
    if refinement is None or not refinement.feat_dim:
        logger.warning("NEXT expression refinement needs a running shared NEXT model with a feat output.")
        if notify:
            notify_user("refine.no_model")
        return
    if not begin_overlay_run(OVERLAY_RUN_REFINE):
        return
    controller = ExpressionCaptureController(
        expression_steps(pupil=bool(getattr(settings, "gui_NEXT_refine_pupil", False)))
    )
    overlay = None
    try:
        with OverlaySession("interactive") as overlay:
            from localization import tr

            # The capture is what the model itself reads; the gaze refinement
            # stays on (the lid surface reads the model's own gaze anyway).
            refinement.suspend_expression = True
            refinement.start_recording()
            try:
                run_capture(overlay, controller)
                frames = refinement.stop_recording()
                refinement.suspend_expression = False
                state = fit_and_store(refinement, controller, frames, settings, baseconfig)
                overlay.send_text(CMD_TEXT, tr("refine.saved" if state is not None else "refine.failed"))
                if state is not None:
                    PlaySound(resource_path("assets/audio/completed.wav"), SND_FILENAME | SND_ASYNC)
                overlay.pause(RESULT_S, overlay_keep_going)
            except OverlayStopped:
                logger.info("NEXT expression refinement stopped.")
            overlay.send(CMD_QUIT)
            overlay.finish()
    except TimeoutError:
        logger.warning("NEXT expression refinement timed out before completion.")
    except (OSError, struct.error) as e:
        logger.warning("NEXT expression refinement overlay error (%s). Make sure SteamVR is running.", e)
        report_overlay_failure(e, overlay, notify)
    finally:
        refinement.suspend_expression = False
        refinement.stop_recording()
        end_overlay_run()
