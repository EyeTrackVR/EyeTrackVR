# Copyright (c) 2026 EyeTrackVR <3
# LICENSE: Babble Software Distribution License 1.0

import logging
import time
from dataclasses import dataclass

import cv2
import numpy as np

from calibration_state import RECENTER_MAX_WAIT_S, recenter_done, recenter_lock, var
from config import leap_lid_thresholds_for_eye, next_eyelid_tuning_active
from eye import EyeId, EyeInfoOrigin
from next_eye_coupling import brow_sync_range, lid_sync_range
from next_eye_gaze import (
    GAZE_MODE_DOMINANT,
    GAZE_MODE_FUSED,
    GAZE_MODE_INDEPENDENT,
    SquintYHold,
    dominant_eye_from_settings,
    gaze_mode_from_settings,
    select_eye_gaze,
)
from next_model import External_Run_NEXT, calibration_model_name, variant_from_settings
from next_smartcal import (
    NEXT_SMARTCAL_BROW_TARGET,
    NEXT_SMARTCAL_LID_TARGET,
    SMARTCAL_SPACE_ANGLE,
    bind_smartcal_to_model,
    model_gaze_to_tangents,
    next_smartcal_apply,
    next_smartcal_neutral_apply,
    smartcal_tangents_to_gaze,
)
from next_stereo_model import coordinator_generation, get_stereo_coordinator
from quest_link import is_quest_source
from quest_next import remote_coordinator
from next_output import output_channels
from osc.osc_message import OSCMessage, OSCMessageType
from utils.img_utils import eye_frame, quarter_turn
from utils.next_view import next_view
from utils.runtime_state import set_value as _set_runtime_value

logger = logging.getLogger(__name__)


def remap_leap_lid_openness(raw: float, close_t: float, wide_t: float) -> float:
    r = float(np.clip(raw, 0.0, 1.0))
    ct = float(np.clip(close_t, 0.0, 0.99))
    wt = float(np.clip(wide_t, 0.0, 1.0))
    if wt <= ct:
        wt = min(1.0, ct + 1e-3)
    if r <= ct:
        return 0.0
    if r >= 1.0:
        return 0.95
    if r >= wt:
        span = 1.0 - wt
        if span <= 1e-9:
            return 0.95
        t = (r - wt) / span
        return 0.75 + t * (0.95 - 0.75)
    span_mid = wt - ct
    if span_mid <= 1e-9:
        return 0.0
    t = (r - ct) / span_mid
    return float(t * 0.75)


@dataclass(frozen=True)
class NextExpressionTransform:
    lid_neutral: float | None = None
    brow_neutral: float | None = None
    lid_thresholds: tuple[float, float] | None = None

    def openness(self, eyelid: float, squeeze: float) -> tuple[float, float]:
        calibrated = next_smartcal_neutral_apply(
            eyelid * max(0.0, 1.0 - squeeze), self.lid_neutral, NEXT_SMARTCAL_LID_TARGET
        )
        if self.lid_thresholds is None:
            return calibrated, calibrated
        return calibrated, remap_leap_lid_openness(calibrated, *self.lid_thresholds)

    def brow(self, eyebrow: float) -> float:
        return next_smartcal_neutral_apply(eyebrow, self.brow_neutral, NEXT_SMARTCAL_BROW_TARGET)


NEXT_DFR_GAZE_LIMIT = 2.5


def _served_pupil(served, eye_id) -> float | None:
    pupil = getattr(served, "pupil", None)
    if pupil is None:
        return None
    return pupil[0 if eye_id == EyeId.LEFT else 1]


def _served_squint(served, eye_id) -> float | None:
    squint = getattr(served, "squint", None)
    if squint is None:
        return None
    return squint[0 if eye_id == EyeId.LEFT else 1]


class NextProcessingMixin:
    _next_squint_hold: SquintYHold | None = None
    _next_gaze_space: str = "norm"
    _next_smartcal_gaze_space: str | None = None
    _next_fit_mismatch_logged: bool = False
    _next_model: str | None = None
    _next_model_path = None
    next_pupil: float | None = None
    next_squint: float = float("nan")
    _next_refinement = None
    _next_recenter_gaze: tuple[float, float] | None = None
    _next_recenter_fit: tuple | None = None
    _next_recenter_id: int = 0
    _next_lid_error_log: float = -1e9

    def _next_bind_smartcal(self, model_path) -> None:
        if model_path == self._next_model_path:
            return
        self._next_model_path = model_path
        model = calibration_model_name(model_path)
        if model is None or model == self._next_model:
            return
        self._next_model = model
        bind_smartcal_to_model(self, model)

    def _next_gaze_pre_limit(self, raw_x: float, raw_y: float) -> tuple[float, float, bool]:
        fitted = self._next_smartcal_w is not None and self._next_smartcal_b is not None
        if fitted and (self._next_smartcal_gaze_space or "norm") != self._next_gaze_space:
            if not self._next_fit_mismatch_logged:
                self._next_fit_mismatch_logged = True
                logger.warning(
                    "NEXT smart cal (eye %s): the stored fit was made on a model with %s gaze and this "
                    "model outputs %s gaze; ignoring it. Re-run NEXT Smart Calib.",
                    self.eye_id,
                    self._next_smartcal_gaze_space or "norm",
                    self._next_gaze_space,
                )
            fitted = False
        if fitted:
            x, y = next_smartcal_apply(
                self._next_smartcal_w, self._next_smartcal_b, self._next_smartcal_warp, raw_x, raw_y
            )
            return float(x), float(y), self._next_smartcal_warp == SMARTCAL_SPACE_ANGLE
        if self._next_gaze_space != "tan":
            raw_x, raw_y = model_gaze_to_tangents(raw_x, raw_y, self.settings)
        return float(raw_x), float(raw_y), True

    def _next_gaze_out(self, raw_x: float, raw_y: float) -> tuple[float, float, bool]:
        x, y, is_tan = self._next_gaze_pre_limit(raw_x, raw_y)
        if is_tan:
            x, y = smartcal_tangents_to_gaze(x, y, self.settings)
        return x, y, True

    def NEXTM(self):
        if self.current_raw_frame is None:
            return
        self.thresh = self.current_image_gray
        result = self._next_infer()
        if result is not None:
            outputs, extra = result
            self._next_apply(*outputs, **extra)

    def _next_lid_wanted(self) -> bool:
        s = self.settings
        return bool(s.gui_NEXT_lid) and not (s.gui_NEXT or s.gui_NEXT_BSB or s.gui_LEAP)

    def _next_lid_update(self) -> None:
        if self.current_raw_frame is None:
            return
        try:
            result = self._next_infer()
        except Exception:
            now = time.monotonic()
            if now - self._next_lid_error_log >= 5.0:
                self._next_lid_error_log = now
                logger.exception("NEXT lid failed on a frame (%s); eyelid not updated", self.eye_id)
            return
        if result is None:
            return
        _gaze_x, _gaze_y, _eyebrow, eyelid, squeeze = result[0]
        extra = result[1] if len(result) > 1 and isinstance(result[1], dict) else {}
        eyeopen_raw, eyeopen = self._next_expression_transform().openness(eyelid, squeeze)
        _set_runtime_value(f"raw_lid_{int(self.eye_id)}", float(eyeopen_raw))
        self.eyeopen = 0.0 if eyeopen < 0.08 else eyeopen
        self.squeeze = 0.0 if float(squeeze) < 0.05 else float(squeeze)
        squint = extra.get("squint")
        self.next_squint = float("nan") if squint is None else (0.0 if float(squint) < 0.05 else float(squint))

    def _next_infer(self):
        base_cutoff = float(self.settings.gui_min_cutoff)
        base_beta = float(self.settings.gui_speed_coefficient)

        raw, setup, angle = self.current_raw_frame, self.settings.gui_setup_mode, self.config.rotation_angle
        view = next_view(self.settings, self.config)
        next_frame = self._next_picture(raw, setup, angle, view)
        self._next_frame = (raw, setup, angle, view, next_frame)

        variant = variant_from_settings(self.settings)
        coord = self._next_coordinator(variant, self.settings.gui_use_gpu)
        if coord is None and is_quest_source(getattr(self.config, "capture_source", None)):
            return None
        turn = (quarter_turn(angle), setup == "bigscreen", view)
        if turn != getattr(self, "_next_turn", turn):
            if self.next_runner is not None:
                self.next_runner.reset_history()
            if coord is not None:
                coord.reset_eye(self.eye_id)
        self._next_turn = turn
        self._next_refinement = getattr(coord, "refinement", None)
        if self._next_refinement is not None:
            self._next_refinement.sync(self.settings)
        if coord is not None:
            coord.paired = setup in ("frame", "bigscreen")
            coord.submit(self.eye_id, next_frame, self.current_capture_ts)
            if coord.supports_single_eye or coord.peer_active(self.eye_id):
                self._next_mode_changed(True)
                self._next_gaze_space = getattr(getattr(coord, "runner", None), "gaze_space", "norm")
                self._next_bind_smartcal(getattr(getattr(coord, "runner", None), "model_path", None))
                gaze_x, gaze_y, eyebrow, eyelid, squeeze = coord.run(self.eye_id, base_cutoff, base_beta)
                served = coord.served_pass(self.eye_id)
                raw_gaze = getattr(served, "raw_gaze", None)
                dfr_gaze = getattr(served, "dfr_gaze", None)
                if raw_gaze is None:
                    raw_gaze = coord.raw_gaze()
                if dfr_gaze is None:
                    dfr_gaze = coord.dfr_gaze()
                extra = {}
                mode = gaze_mode_from_settings(self.settings)
                eye_gaze = getattr(served, "eye_gaze", None)
                if mode != GAZE_MODE_FUSED and eye_gaze is not None:
                    dominant = dominant_eye_from_settings(self.settings)
                    gaze_x, gaze_y = select_eye_gaze(eye_gaze, self.eye_id, mode, dominant)
                    if served.raw_eye_gaze is not None:
                        raw_gaze = select_eye_gaze(served.raw_eye_gaze, self.eye_id, mode, dominant)
                    if served.dfr_eye_gaze is not None:
                        dfr_gaze = select_eye_gaze(served.dfr_eye_gaze, self.eye_id, mode, dominant)
                    extra["recenter_gaze"] = select_eye_gaze(eye_gaze, dominant, GAZE_MODE_DOMINANT, dominant)
                sq = _served_squint(served, self.eye_id)
                if sq is not None:
                    extra["squint"] = sq
                return (gaze_x, gaze_y, eyebrow, eyelid, squeeze), dict(
                    raw_gaze=raw_gaze,
                    dfr_gaze=dfr_gaze,
                    shared=(coord.expression_coupler, served),
                    pupil=_served_pupil(served, self.eye_id),
                    **extra,
                )

        self._next_mode_changed(False)
        if self.next_runner is None:
            self.next_runner = External_Run_NEXT(variant, self.settings.gui_use_gpu, self.eye_id)
        gaze_space = getattr(self.next_runner, "gaze_space", "norm")
        self._next_gaze_space = gaze_space if isinstance(gaze_space, str) else "norm"
        self._next_bind_smartcal(getattr(self.next_runner, "model_path", None))
        gaze_x, gaze_y, eyebrow, eyelid, squeeze = self.next_runner.run(next_frame, base_cutoff, base_beta)
        mono_extra = dict(
            raw_gaze=self.next_runner.raw_gaze,
            pupil=getattr(self.next_runner, "pupil", None),
        )
        mono_sq = getattr(self.next_runner, "squint", None)
        if isinstance(mono_sq, (int, float, np.floating)):
            mono_extra["squint"] = float(mono_sq)
        return (gaze_x, gaze_y, eyebrow, eyelid, squeeze), mono_extra

    def _next_coordinator(self, variant, use_gpu):
        source = getattr(self.config, "capture_source", None)
        key = (variant, bool(use_gpu), coordinator_generation(), source)
        cached = getattr(self, "_next_coord_cache", None)
        if cached is not None and cached[0] == key:
            return cached[1]
        coord = get_stereo_coordinator(variant, use_gpu)
        if is_quest_source(source):
            coord = remote_coordinator(coord)
        self._next_coord_cache = ((variant, bool(use_gpu), coordinator_generation(), source), coord)
        return coord

    def _next_picture(self, raw, setup, angle, view):
        frame = eye_frame(raw, setup, self.eye_id == EyeId.LEFT, angle, view)
        if frame.ndim == 2 or frame.shape[2] == 1:
            return cv2.cvtColor(frame, cv2.COLOR_GRAY2BGR)
        return frame

    def _next_preview_frame(self):
        raw, setup, angle = self.current_raw_frame, self.settings.gui_setup_mode, self.config.rotation_angle
        view = next_view(self.settings, self.config)
        cached = getattr(self, "_next_frame", None)
        if cached is not None and cached[0] is raw and cached[1:4] == (setup, angle, view):
            return cached[4]
        return self._next_picture(raw, setup, angle, view)

    def _next_mode_changed(self, stereo: bool) -> None:
        if self._next_stereo_engaged is stereo:
            return
        self._next_stereo_engaged = stereo
        self._next_squint_hold = None
        if not stereo and self.next_runner is not None:
            self.next_runner.reset_history()
        logger.info(
            "NEXT %s: %s model",
            "LEFT" if self.eye_id == EyeId.LEFT else "RIGHT",
            "shared Hybrid/stereo" if stereo else "per-eye",
        )

    def _next_dfr_gaze(self, raw_x: float, raw_y: float) -> tuple[float, float]:
        return self._next_gaze_recentered(raw_x, raw_y, limit=NEXT_DFR_GAZE_LIMIT)

    def _next_recenter_mapping(self) -> tuple:
        return (
            self._next_model,
            self._next_gaze_space,
            self._next_smartcal_w,
            self._next_smartcal_b,
            self._next_smartcal_warp,
            getattr(self.settings, "next_refine_gaze", None),
        )

    def _next_recenter(self, gaze, shared: bool = False) -> None:
        fit = self._next_recenter_mapping()
        if self.settings.gui_recenter_eyes:
            with recenter_lock:
                if not self.settings.gui_recenter_eyes:
                    return  # the timer or the other eye finished while we waited
                target = var.recenter_target
                if target is None and getattr(self.settings, "gui_use_overlay_cal", False):
                    from calibration_state import RecenterTarget
                    from overlay_calibration import next_recenter_overlay

                    # Reserve the one launch before either eye can answer the request.
                    var.recenter_target = target = RecenterTarget(self.settings)
                    try:
                        next_recenter_overlay(target)
                    except RuntimeError:
                        # Thread creation failed, so no worker owns the timeout.
                        var.recenter_target = None
                        self.settings.gui_recenter_eyes = False
                        logger.exception("NEXT recenter: could not start the overlay worker.")
                        return
                now = time.perf_counter()
                if target is not None and (target.shown_at is None or now - target.shown_at < self._recenter_delay_s):
                    return  # keep the old centre until the eyes have settled on the dot
                if self._next_recenter_armed_at is None or self._next_recenter_id != var.recenter_id:
                    self._next_recenter_armed_at = now if target is None else target.shown_at
                    self._next_recenter_id = var.recenter_id
                    recenter_done.discard(self.eye_id)
                held = now - self._next_recenter_armed_at
                if self.eye_id not in recenter_done:
                    self._next_recenter_gaze, self._next_recenter_fit = gaze, fit
                if held >= self._recenter_delay_s:
                    both = getattr(getattr(self, "baseconfig", None), "eye_display_id", None) == EyeId.BOTH
                    expected = {EyeId.LEFT, EyeId.RIGHT} if both else {self.eye_id}
                    if shared and self.eye_id not in recenter_done:
                        if var.recenter_gaze is None or var.recenter_gaze[0] != self._next_recenter_id:
                            var.recenter_gaze = (self._next_recenter_id, gaze)
                        self._next_recenter_gaze = var.recenter_gaze[1]
                    recenter_done.add(self.eye_id)
                    if expected <= recenter_done or held >= RECENTER_MAX_WAIT_S:
                        recenter_done.clear()
                        self.settings.gui_recenter_eyes = False
                        self._next_recenter_armed_at = None
        else:
            self._next_recenter_armed_at = None
            missed = var.recenter_gaze if shared and self._next_recenter_id != var.recenter_id else None
            if missed is not None and missed[0] == var.recenter_id:
                self._next_recenter_id = missed[0]
                self._next_recenter_gaze, self._next_recenter_fit = missed[1], fit
        if self._next_recenter_gaze is None:
            return
        if fit != self._next_recenter_fit:
            self._next_recenter_gaze = self._next_recenter_fit = var.recenter_gaze = None
            self._next_recenter_offset_x = self._next_recenter_offset_y = 0.0
            logger.info("NEXT recenter (eye %s): dropped, the gaze calibration changed.", self.eye_id)
            return
        self._next_recenter_offset_x, self._next_recenter_offset_y = self._next_calibrate_flip(
            *self._next_recenter_gaze, limit=NEXT_DFR_GAZE_LIMIT
        )

    def _next_apply_flips(self, x: float, y: float) -> tuple[float, float]:
        if self.eye_id == EyeId.RIGHT:
            if self.settings.gui_flip_x_axis_right:
                x = -x
        elif self.settings.gui_flip_x_axis_left:
            x = -x
        if self.settings.gui_flip_y_axis:
            y = -y
        return x, y

    def _next_calibrate_flip(self, raw_x: float, raw_y: float, limit: float = 1.0) -> tuple[float, float]:
        x, y, scaled = self._next_gaze_out(raw_x, raw_y)
        if scaled:
            x = float(np.clip(x, -limit, limit))
            y = float(np.clip(y, -limit, limit))
        return self._next_apply_flips(x, y)

    def _next_gaze_recentered(self, raw_x: float, raw_y: float, limit: float = 1.0) -> tuple[float, float]:
        x, y, is_tan = self._next_gaze_pre_limit(raw_x, raw_y)
        if is_tan and self._next_recenter_gaze is not None:
            # Subtract recenter in tangent space BEFORE the asymmetric up/down pitch_limit
            # division so the 15 deg / 40 deg slope change sits at the recentered zero instead
            # of introducing a 3.13x kink at raw y=0.
            rx0, ry0, _ = self._next_gaze_pre_limit(*self._next_recenter_gaze)
            x, y = smartcal_tangents_to_gaze(x - rx0, y - ry0, self.settings)
            x = float(np.clip(x, -limit, limit))
            y = float(np.clip(y, -limit, limit))
            return self._next_apply_flips(x, y)
        if is_tan:
            x, y = smartcal_tangents_to_gaze(x, y, self.settings)
        x = float(np.clip(x, -NEXT_DFR_GAZE_LIMIT, NEXT_DFR_GAZE_LIMIT))
        y = float(np.clip(y, -NEXT_DFR_GAZE_LIMIT, NEXT_DFR_GAZE_LIMIT))
        x, y = self._next_apply_flips(x, y)
        x -= self._next_recenter_offset_x
        y -= self._next_recenter_offset_y
        return float(np.clip(x, -limit, limit)), float(np.clip(y, -limit, limit))

    def _next_expression_transform(self) -> NextExpressionTransform:
        calibrate = self.settings.gui_NEXT_calib_lids_brows
        refinement = getattr(self, "_next_refinement", None)
        if refinement is not None and refinement.expression_active(0 if self.eye_id == EyeId.LEFT else 1):
            calibrate = False
        return NextExpressionTransform(
            lid_neutral=self._next_smartcal_lid_neutral if calibrate else None,
            brow_neutral=self._next_smartcal_brow_neutral if calibrate else None,
            lid_thresholds=(
                leap_lid_thresholds_for_eye(self.settings, self.eye_id)
                if next_eyelid_tuning_active(self.settings, self.eye_id)
                else None
            ),
        )

    def _next_couple_eyes(self, shared, transform, eyeopen, eyebrow):
        coupler, served = shared
        coupler.publish(self.eye_id, transform)
        lid_range = lid_sync_range(getattr(self.settings, "gui_NEXT_lid_sync", 0))
        brow_range = brow_sync_range(getattr(self.settings, "gui_NEXT_brow_sync", 0))
        if served is None or (lid_range[1] <= 0.0 and brow_range[1] <= 0.0):
            return eyeopen, eyebrow
        coupled = coupler.couple(self.eye_id, served, lid_range, brow_range)
        return (eyeopen, eyebrow) if coupled is None else coupled

    def _next_squint_y(self, gaze_y, shared):
        if not getattr(self.settings, "gui_NEXT_squint_y_hold", False):
            self._next_squint_hold = None
            return gaze_y
        if self._next_squint_hold is None:
            self._next_squint_hold = SquintYHold()
        openness = self.eyeopen
        if shared is not None and gaze_mode_from_settings(self.settings) != GAZE_MODE_INDEPENDENT:
            peer = shared[0].peer_openness(self.eye_id, shared[1])
            if peer is not None:
                openness = max(openness, peer)
        return self._next_squint_hold.apply(gaze_y, openness, time.perf_counter())

    def _next_apply(
        self,
        gaze_x,
        gaze_y,
        eyebrow,
        eyelid,
        squeeze,
        raw_gaze=None,
        shared=None,
        recenter_gaze=None,
        dfr_gaze=None,
        pupil=None,
        squint=None,
    ):
        model_gaze_x, model_gaze_y = gaze_x, gaze_y

        eyeopen_raw = eyelid * max(0.0, 1.0 - squeeze)

        sc_gaze_x, sc_gaze_y = model_gaze_x, model_gaze_y

        _sc_trace = self._next_smartcal_trace
        if _sc_trace is not None:
            cap_x, cap_y = raw_gaze if raw_gaze is not None else (sc_gaze_x, sc_gaze_y)
            _sc_trace.append((time.monotonic(), cap_x, cap_y, eyeopen_raw, eyebrow))

        self.rawx, self.rawy = self._next_calibrate_flip(sc_gaze_x, sc_gaze_y, limit=1.0)

        transform = self._next_expression_transform()
        eyeopen_raw, eyeopen = transform.openness(eyelid, squeeze)
        eyebrow = transform.brow(eyebrow)

        _set_runtime_value(f"raw_lid_{int(self.eye_id)}", float(eyeopen_raw))

        self._next_recenter(
            recenter_gaze if recenter_gaze is not None else (model_gaze_x, model_gaze_y), shared is not None
        )
        gaze_x, gaze_y = self._next_gaze_recentered(sc_gaze_x, sc_gaze_y, limit=1.0)

        dfr_source = dfr_gaze if dfr_gaze is not None else raw_gaze
        if dfr_source is not None:
            self.dfr_x, self.dfr_y = self._next_dfr_gaze(*dfr_source)
        else:
            self.dfr_x, self.dfr_y = gaze_x, gaze_y

        self.eyeopen = eyeopen
        if shared is not None:
            self.eyeopen, eyebrow = self._next_couple_eyes(shared, transform, self.eyeopen, eyebrow)

        if self.eyeopen < 0.08:
            self.eyeopen = 0.0

        gaze_y = self._next_squint_y(gaze_y, shared)

        dx = gaze_x - self.out_x
        dy = gaze_y - self.out_y
        self.avg_velocity = float(np.sqrt(dx * dx + dy * dy))
        self.out_x = gaze_x
        self.out_y = gaze_y

        self.squeeze = 0.0 if float(squeeze) < 0.05 else float(squeeze)
        self.next_eyebrow = eyebrow
        self.next_pupil = None if pupil is None else float(pupil)
        self.next_squint = float("nan") if squint is None else (0.0 if float(squint) < 0.05 else float(squint))
        if "eyebrow" in output_channels(self.settings):
            self._enqueue_osc_message(
                OSCMessage(
                    type=OSCMessageType.EYEBROW_INFO,
                    data=(self.eye_id, eyebrow),
                )
            )
        self.current_algorithm = EyeInfoOrigin.NEXT
