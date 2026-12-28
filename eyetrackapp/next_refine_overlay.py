# Copyright (c) 2026 EyeTrackVR <3
# LICENSE: Babble Software Distribution License 1.0

import logging
import struct
import time
from contextlib import ExitStack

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
    ExpressionCaptureController,
    expression_steps,
    fit_expression_refinement,
)
from utils.async_call import Async
from utils.misc_utils import PlaySound, SND_ASYNC, SND_FILENAME, resource_path
from utils.overlay_launch import (
    CMD_DOT,
    CMD_END_PASS,
    CMD_START_PASS,
    CMD_TEXT,
    SIG_DOT_HELD,
    SIG_PASS_ENDED,
    SIG_PASS_RUNNING,
    SIG_READY,
    OverlaySession,
    OverlayStopped,
    announce,
    can_launch_toast,
)

logger = logging.getLogger(__name__)

POLL_S = 0.05
PROMPT_GAP_S = 0.5
SPEECH_TIMEOUT_S = 15.0
SPOKEN_SHARE = 0.5
_CHIME_AFTER = (STEP_CLOSED,)


def active_refinement():
    try:
        from next_stereo_model import current_coordinator

        return getattr(current_coordinator(), "refinement", None)
    except Exception:
        return None


def _sentences(text: str) -> str:
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    return " ".join(line if line[-1] in ".!?:;,\u3002\uff01\uff1f" else line + "." for line in lines)


def speak_prompt(key: str):
    from data_collection_tts import _reading_seconds, speak
    from localization import get_active_language, tr, tr_english

    text = _sentences(tr(key))
    return speak(text, get_active_language(), _sentences(tr_english(key))), _reading_seconds(text)


def wait_spoken(overlay, voice, keep_going, clock=time.monotonic) -> None:
    spoken, reading_s = voice
    started = clock()
    while not spoken.is_set() and clock() - started < SPEECH_TIMEOUT_S:
        overlay.pause(POLL_S, keep_going)
    elapsed = clock() - started
    if elapsed < SPOKEN_SHARE * reading_s:
        overlay.pause(reading_s - elapsed, keep_going)
    overlay.pause(PROMPT_GAP_S, keep_going)


def run_capture(overlay, controller, keep_going=overlay_keep_going, clock=time.monotonic, speak=speak_prompt) -> None:
    from localization import tr

    overlay.wait_for(SIG_READY, keep_going)
    overlay.send_text(CMD_TEXT, tr("refine.intro"))
    wait_spoken(overlay, speak("refine.intro"), keep_going, clock)
    overlay.send(CMD_START_PASS)
    overlay.wait_for(SIG_PASS_RUNNING, keep_going)
    shown = None
    while True:
        voice = None
        for kind, value in controller.tick(clock()):
            if kind == "text":
                if value != shown:
                    overlay.send_text(CMD_TEXT, tr(value))
                    voice, shown = speak(value), value
            elif kind == "dot":
                overlay.send(CMD_DOT, *value)
                overlay.wait_for(SIG_DOT_HELD, keep_going)
            elif kind == "captured" and value in _CHIME_AFTER:
                PlaySound(resource_path("assets/audio/completed.wav"), SND_FILENAME | SND_ASYNC)
        if voice is not None:
            wait_spoken(overlay, voice, keep_going, clock)
        if controller.done:
            break
        overlay.pause(POLL_S, keep_going)
    overlay.send(CMD_END_PASS)
    overlay.wait_for(SIG_PASS_ENDED, keep_going)


def fit_and_store(refinement, controller, frames, settings, baseconfig):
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
            "NEXT expression refinement (%s): relaxed lid %.3f at the centre, closed end %.3f, relaxed brow %s, "
            "pupil range %s",
            key,
            float(eye.surface.open_at((0.0, 0.0))[0]) if eye.surface else float("nan"),
            eye.surface.closed if eye.surface else float("nan"),
            "-" if eye.brow_neutral is None else f"{eye.brow_neutral:.3f}",
            eye.pupil_range,
        )
    return state


def reset_next_expression_refinement(baseconfig) -> None:
    baseconfig.settings.next_refine_expression = None
    baseconfig.save()
    logger.info("NEXT expression refinement cleared.")


@Async
def next_expression_refine_overlay(settings, baseconfig, *, notify: bool = False) -> None:
    refinement = active_refinement()
    if refinement is None:
        logger.warning("NEXT expression refinement needs a running shared NEXT model.")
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
        with ExitStack() as session:
            overlay = session.enter_context(OverlaySession("interactive"))
            session.callback(overlay.quit_interactive)
            refinement.suspend_expression = True
            refinement.start_recording()
            try:
                run_capture(overlay, controller)
                frames = refinement.stop_recording()
            except OverlayStopped:
                logger.info("NEXT expression refinement stopped.")
                return
            if frames is None or not overlay_keep_going():
                return
            from localization import tr

            refinement.suspend_expression = False
            result_overlay = overlay
            if can_launch_toast(overlay.log_text()):
                session.close()
                result_overlay = None
            if not overlay_keep_going():
                return
            state = fit_and_store(refinement, controller, frames, settings, baseconfig)
            applied = state is not None
            shown = announce(
                tr("refine.applied" if applied else "refine.not_applied"), applied, overlay_keep_going, result_overlay
            )
            if notify and overlay_keep_going():
                if not applied:
                    notify_user("refine.failed")
                elif result_overlay is not None and not shown:
                    notify_user("refine.applied")
    except TimeoutError:
        logger.warning("NEXT expression refinement timed out before completion.")
    except (OSError, struct.error) as e:
        logger.warning("NEXT expression refinement overlay error (%s). Make sure SteamVR is running.", e)
        report_overlay_failure(e, overlay, notify)
    finally:
        refinement.suspend_expression = False
        refinement.stop_recording()
        end_overlay_run()
