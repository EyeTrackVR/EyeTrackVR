"""EyeProcessor's NEXT path: runs the mono or shared model on a frame and
turns its output into calibrated gaze, eyelid and eyebrow values.

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
"""

import logging
import time
from dataclasses import dataclass

import cv2
import numpy as np

from calibration_state import RECENTER_MAX_WAIT_S, recenter_done, recenter_lock, var
from config import DEFAULT_LID_CLOSE_THRESHOLD, DEFAULT_LID_WIDEN_THRESHOLD, EyeTrackSettingsConfig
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
    bind_smartcal_to_model,
    next_smartcal_gaze,
    smartcal_tangents_to_gaze,
    next_smartcal_neutral_apply,
)
from next_stereo_model import coordinator_generation, get_stereo_coordinator
from quest_link import is_quest_source
from quest_next import remote_coordinator
from osc.osc_message import OSCMessage, OSCMessageType
from utils.img_utils import eye_frame, quarter_turn
from utils.next_view import next_view
from utils.runtime_state import set_value as _set_runtime_value

logger = logging.getLogger(__name__)


def remap_leap_lid_openness(raw: float, close_t: float, wide_t: float) -> float:
    """Remap LEAP lid openness (0 closed .. 1 open): snap closed at/below close_t; cap at 0.75 until wide_t; then map to 0.95 at fully open."""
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


def leap_lid_thresholds_for_eye(settings: "EyeTrackSettingsConfig", eye_id: EyeId) -> tuple[float, float]:
    if eye_id == EyeId.LEFT:
        return (
            float(settings.leap_lid_close_threshold_left),
            float(settings.leap_lid_widen_threshold_left),
        )
    return (
        float(settings.leap_lid_close_threshold_right),
        float(settings.leap_lid_widen_threshold_right),
    )


def next_eyelid_tuning_active(settings: "EyeTrackSettingsConfig", eye_id: EyeId) -> bool:
    """True only after the user moves this eye away from NEXT's raw defaults."""
    close_t, widen_t = leap_lid_thresholds_for_eye(settings, eye_id)
    return abs(close_t - DEFAULT_LID_CLOSE_THRESHOLD) > 1e-9 or abs(widen_t - DEFAULT_LID_WIDEN_THRESHOLD) > 1e-9


@dataclass(frozen=True)
class NextExpressionTransform:
    """One eye's mapping from NEXT lid/brow output to the values it sends:
    Smart Calib's neutral anchors (None = not calibrated or turned off) and,
    once Manual Eyelid Tuning is moved off its defaults, the close/widen
    remap. Published to the eye coupler so the peer eye can map this eye too."""

    lid_neutral: float | None = None
    brow_neutral: float | None = None
    lid_thresholds: tuple[float, float] | None = None

    def openness(self, eyelid: float, squeeze: float) -> tuple[float, float]:
        """(calibrated, output) openness. Openness is the lid aperture scaled
        down by squeeze, so a forceful squint reads as more closed."""
        calibrated = next_smartcal_neutral_apply(
            eyelid * max(0.0, 1.0 - squeeze), self.lid_neutral, NEXT_SMARTCAL_LID_TARGET
        )
        if self.lid_thresholds is None:
            return calibrated, calibrated
        return calibrated, remap_leap_lid_openness(calibrated, *self.lid_thresholds)

    def brow(self, eyebrow: float) -> float:
        return next_smartcal_neutral_apply(eyebrow, self.brow_neutral, NEXT_SMARTCAL_BROW_TARGET)


# Foveated rendering follows the eyes past the avatar's eye range (1.0), which stops at
# 15 degrees up by default: an eye really looking 25 degrees up must move the sharp
# region there. 2.5 is about 34 degrees up and past the display edge sideways and down.
NEXT_DFR_GAZE_LIMIT = 2.5


def _served_pupil(served, eye_id) -> float | None:
    """This eye's pupil dilation from a SharedPass, or None without one."""
    pupil = getattr(served, "pupil", None)
    if pupil is None:
        return None
    return pupil[0 if eye_id == EyeId.LEFT else 1]


class NextProcessingMixin:
    _next_squint_hold: SquintYHold | None = None  # state of gui_NEXT_squint_y_hold
    # What the running model's gaze means: "tan" = tangent of the gaze angle
    # (exports stamped gaze_space=tan), "norm" = a position in the collection
    # overlay's range. A Smart Calib fit only applies to the kind it was made on.
    _next_gaze_space: str = "norm"
    _next_smartcal_gaze_space: str | None = None
    _next_fit_mismatch_logged: bool = False
    # The running model as a calibration knows it (calibration_model_name),
    # None until a model has run, and the model file that name came from.
    # The _next_smartcal_* values are the calibration in effect on it.
    _next_model: str | None = None
    _next_model_path = None
    # This eye's pupil dilation from the model's pupil head (0 constricted ..
    # 1 dilated), None when the running export has none. UPDATE prefers it
    # over the image-based estimate.
    next_pupil: float | None = None
    # The shared model's user refinement (next_refinement), None on the
    # per-eye fallback. Its expression part replaces Smart Calib's anchors.
    _next_refinement = None
    # What the recenter offset was taken from: the model-space gaze that became
    # the centre, and the mapping it was read through (_next_recenter_mapping).
    _next_recenter_gaze: tuple[float, float] | None = None
    _next_recenter_fit: tuple | None = None
    _next_recenter_id: int = 0  # the request being served (calibration_state.var.recenter_id)
    _next_lid_error_log: float = -1e9  # time.monotonic() of the last logged NEXT lid failure

    def _next_bind_smartcal(self, model_path) -> None:
        """Keep the Smart Calib in effect the one made on the running model
        (next_smartcal.bind_smartcal_to_model). Called every frame; it only
        acts when the model file changes."""
        if model_path == self._next_model_path:
            return
        self._next_model_path = model_path
        model = calibration_model_name(model_path)
        if model is None or model == self._next_model:
            return
        self._next_model = model
        bind_smartcal_to_model(self, model)

    def _next_gaze_out(self, raw_x: float, raw_y: float) -> tuple[float, float, bool]:
        """Output gaze (not clipped) for a model gaze, and whether it is on the
        output scale (+-1 = the configured gaze limits). The Smart Calib fit
        when there is one for this kind of model; otherwise a tangent-space
        model's own angles as a fraction of the limits; otherwise the model
        value as it is."""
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
            x, y = next_smartcal_gaze(
                self._next_smartcal_w, self._next_smartcal_b, self._next_smartcal_warp, raw_x, raw_y, self.settings
            )
            return x, y, True
        if self._next_gaze_space == "tan":
            x, y = smartcal_tangents_to_gaze(raw_x, raw_y, self.settings)
            return x, y, True
        return raw_x, raw_y, False

    def NEXTM(self):
        """NEXT tracking with native single/dual-eye Hybrid inference.

        Hybrid keeps the shared session active even with one camera; missing
        or stale eyes use the trained black sentinel. Legacy variants switch
        between their separate mono and stereo builds. Inference never waits
        for the other camera (see next_stereo_model).

        All downstream handling (flips, smart-cal, recenter, lid remap, OSC) is
        shared by both paths via _next_apply()."""
        if self.current_raw_frame is None:
            return
        # No copy: nothing mutates or keeps thresh, and while NEXT is active the
        # preview swaps it for the model input anyway (output_images_and_update).
        self.thresh = self.current_image_gray
        result = self._next_infer()
        if result is not None:
            outputs, extra = result
            self._next_apply(*outputs, **extra)

    def _next_lid_wanted(self) -> bool:
        """True while NEXT only supplies the eyelid for a pupil tracker (DADDY,
        AHRAC, RANSAC 3D). NEXT and LEAP read their own lids."""
        s = self.settings
        return bool(s.gui_NEXT_lid) and not (s.gui_NEXT or s.gui_NEXT_BSB or s.gui_LEAP)

    def _next_lid_update(self) -> None:
        """Set self.eyeopen from the NEXT model, leaving the tracker's gaze,
        recenter and calibration alone. A model failure must not cost the
        tracker its frame, so it is logged (at most every 5 s) and skipped."""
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
        eyeopen_raw, eyeopen = self._next_expression_transform().openness(eyelid, squeeze)
        _set_runtime_value(f"raw_lid_{int(self.eye_id)}", float(eyeopen_raw))
        self.eyeopen = 0.0 if eyeopen < 0.08 else eyeopen

    def _next_infer(self):
        """Run the model on the current raw frame. Returns _next_apply's
        (positional, keyword) arguments, or None when there is no result."""
        base_cutoff = float(self.settings.gui_min_cutoff)
        base_beta = float(self.settings.gui_speed_coefficient)

        # OpenCV can release the GIL. Use the same settings for the picture,
        # the preview cache and the history even if the user turns a camera meanwhile.
        raw, setup, angle = self.current_raw_frame, self.settings.gui_setup_mode, self.config.rotation_angle
        view = next_view(self.settings, self.config)
        next_frame = self._next_picture(raw, setup, angle, view)
        self._next_frame = (raw, setup, angle, view, next_frame)

        variant = variant_from_settings(self.settings)
        coord = self._next_coordinator(variant, self.settings.gui_use_gpu)
        if coord is None and is_quest_source(getattr(self.config, "capture_source", None)):
            return None  # no picture to fall back on
        turn = (quarter_turn(angle), setup == "bigscreen", view)
        if turn != getattr(self, "_next_turn", turn):
            # The temporal frame stack must not mix pictures turned or cropped two ways.
            if self.next_runner is not None:
                self.next_runner.reset_history()
            if coord is not None:
                coord.reset_eye(self.eye_id)
        self._next_turn = turn
        self._next_refinement = getattr(coord, "refinement", None)
        if self._next_refinement is not None:
            self._next_refinement.sync(self.settings)
        if coord is not None:
            # The Frame's two cameras deliver each pair together, and a Bigscreen's
            # two eyes are halves of one frame: wait for the pair, one pass covers both.
            coord.paired = setup in ("frame", "bigscreen")
            # Publish independently; Hybrid can infer immediately from this
            # eye alone, while legacy stereo still needs an active peer.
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
                # Per-eye gaze modes (strabismus / amblyopia, see next_eye_gaze):
                # swap in the Hybrid's monocular gaze of the same pass. Recenter
                # then references the dominant eye, so it can't zero a real
                # deviation the way a per-eye recenter would.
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
        return (gaze_x, gaze_y, eyebrow, eyelid, squeeze), dict(
            raw_gaze=self.next_runner.raw_gaze,
            pupil=getattr(self.next_runner, "pupil", None),
        )

    def _next_coordinator(self, variant, use_gpu):
        source = getattr(self.config, "capture_source", None)
        key = (variant, bool(use_gpu), coordinator_generation(), source)
        cached = getattr(self, "_next_coord_cache", None)
        if cached is not None and cached[0] == key:
            return cached[1]
        coord = get_stereo_coordinator(variant, use_gpu)
        if is_quest_source(source):
            coord = remote_coordinator(coord)  # the Quest runs the model
        self._next_coord_cache = ((variant, bool(use_gpu), coordinator_generation(), source), coord)
        return coord

    def _next_picture(self, raw, setup, angle, view):
        frame = eye_frame(raw, setup, self.eye_id == EyeId.LEFT, angle, view)
        # The model and tracking preview both expect BGR, including for mono cameras.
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
        """Handle a mono/stereo handover: reset the incoming model's temporal
        history so it can't splice pre-handover frames into its motion stack,
        and log the switch once (not per frame)."""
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
        """Foveated-rendering gaze: the model's unfiltered gaze through the same
        Smart Calib transform, flips and recenter offset as the OSC gaze, with no
        median / One-Euro smoothing. Call after the recenter offset is updated."""
        x, y = self._next_calibrate_flip(raw_x, raw_y, limit=NEXT_DFR_GAZE_LIMIT)
        return x - self._next_recenter_offset_x, y - self._next_recenter_offset_y

    def _next_recenter_mapping(self) -> tuple:
        """Identifies what turns model gaze into gaze angles now: the model, its
        Smart Calib fit and its session gaze refinement."""
        return (
            self._next_model,
            self._next_gaze_space,
            self._next_smartcal_w,
            self._next_smartcal_b,
            self._next_smartcal_warp,
            getattr(self.settings, "next_refine_gaze", None),
        )

    def _next_recenter(self, gaze, shared: bool = False) -> None:
        """Update the recenter offset, which the output and foveation gaze are
        measured from. While a recenter is requested, ``gaze`` (model space)
        becomes the centre; the offset lives in memory only and is never saved.

        gui_recenter_eyes is shared by both eye threads: each follows the gaze
        for _recenter_delay_s, keeps its last reading, and the one that finds
        both done clears the flag, or stops waiting for a camera that sends
        nothing. ``shared``: ``gaze`` comes from a pass both eyes read, so both
        take the one centre (var.recenter_gaze), also an eye whose camera was
        out at the time. Two readings a frame apart, or an old and a new one,
        would turn the eyes against each other.

        An offset corrects the mapping it was taken through. A new Smart Calib
        centres the gaze itself, so the offset goes with the mapping it
        replaces; kept, it would push the new centre off by what was wrong with
        the old one. A calibration that changed nothing keeps it."""
        fit = self._next_recenter_mapping()
        if self.settings.gui_recenter_eyes:
            now = time.perf_counter()
            if self._next_recenter_armed_at is None or self._next_recenter_id != var.recenter_id:
                self._next_recenter_armed_at = now
                self._next_recenter_id = var.recenter_id
                with recenter_lock:
                    recenter_done.discard(self.eye_id)
            held = now - self._next_recenter_armed_at
            if self.eye_id not in recenter_done:
                self._next_recenter_gaze, self._next_recenter_fit = gaze, fit
            if held >= self._recenter_delay_s:
                both = getattr(getattr(self, "baseconfig", None), "eye_display_id", None) == EyeId.BOTH
                expected = {EyeId.LEFT, EyeId.RIGHT} if both else {self.eye_id}
                with recenter_lock:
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
        # Worked out again every frame: it follows the flips and gaze limits.
        self._next_recenter_offset_x, self._next_recenter_offset_y = self._next_calibrate_flip(
            *self._next_recenter_gaze, limit=NEXT_DFR_GAZE_LIMIT
        )

    def _next_calibrate_flip(self, raw_x: float, raw_y: float, limit: float = 1.0) -> tuple[float, float]:
        """A model-space gaze through this eye's Smart Calib transform and
        user flips, exactly as the OSC gaze gets them (before recenter).
        ``limit`` bounds the result: 1.0 is the avatar's full eye range."""
        x, y, scaled = self._next_gaze_out(raw_x, raw_y)
        if scaled:
            # Bounded, so a strong transform can't throw the gaze anywhere.
            x = float(np.clip(x, -limit, limit))
            y = float(np.clip(y, -limit, limit))
        if self.eye_id == EyeId.RIGHT:
            if self.settings.gui_flip_x_axis_right:
                x = -x
        elif self.settings.gui_flip_x_axis_left:
            x = -x
        if self.settings.gui_flip_y_axis:
            y = -y
        return x, y

    def _next_expression_transform(self) -> NextExpressionTransform:
        calibrate = self.settings.gui_NEXT_calib_lids_brows
        refinement = getattr(self, "_next_refinement", None)
        if refinement is not None and refinement.expression_active(0 if self.eye_id == EyeId.LEFT else 1):
            # The expression refinement already puts this user's neutral lid at
            # 0.75 and brow at 0.5 (lid surface + brow anchor): no second anchor.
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
        """Left/right eyelid and eyebrow sync (gui_NEXT_lid_sync / _brow_sync,
        see next_eye_coupling). Compared in output space, after each eye's Smart
        Calib anchor and lid remap: the anchors exist to take out per-eye
        neutral bias, so before them a static offset would eat the threshold
        and the mean would be re-split by the two anchors. Before the closed
        snap, so a coupled blink snaps on both eyes or neither."""
        coupler, served = shared
        coupler.publish(self.eye_id, transform)
        lid_range = lid_sync_range(getattr(self.settings, "gui_NEXT_lid_sync", 0))
        brow_range = brow_sync_range(getattr(self.settings, "gui_NEXT_brow_sync", 0))
        if served is None or (lid_range[1] <= 0.0 and brow_range[1] <= 0.0):
            return eyeopen, eyebrow
        coupled = coupler.couple(self.eye_id, served, lid_range, brow_range)
        return (eyeopen, eyebrow) if coupled is None else coupled

    def _next_squint_y(self, gaze_y, shared):
        """Optional hold on vertical gaze while the lids hide the pupil
        (gui_NEXT_squint_y_hold, see next_eye_gaze.SquintYHold). The shared gaze
        reads both eyes, so unless each eye has its own gaze it stays trusted
        while either eye is open: a wink must not freeze it."""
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
    ):
        """Shared NEXT post-processing for the mono and stereo model paths:
        user-configured flips, smart-calibration, recenter, eyelid remap, and
        the OSC enqueue. Inputs preserve the model's native axis orientation.
        ``raw_gaze`` is the same gaze before the runner's filtering (Smart Calib
        capture, and the foveated-rendering gaze self.dfr_x / dfr_y when
        ``dfr_gaze`` is not given). ``dfr_gaze`` is the shared runner's gaze
        for foveated rendering: median + One-Euro at fixed settings. ``shared`` is the
        stereo path's (expression coupler, served pass), None on the per-eye
        fallback, which has no paired reading to couple against.
        ``recenter_gaze`` (per-eye gaze modes only) is the model-space gaze the
        recenter offset is taken from instead of this eye's own: the dominant
        eye's, so recentering keeps a real deviation between the eyes.
        ``pupil`` is this eye's filtered pupil dilation from the model's pupil
        head, None for exports without one (see next_pupil)."""
        # Raw model gaze, before user-configured flips, in [-1, 1].
        model_gaze_x, model_gaze_y = gaze_x, gaze_y

        # Openness as the model reports it: lid aperture scaled down by squeeze,
        # so a forceful squint reads as more closed. This is the channel the
        # lid calibration and every downstream consumer work on.
        eyeopen_raw = eyelid * max(0.0, 1.0 - squeeze)

        # ── NEXT Smart Calibration ────────────────────────────────────────────
        # Capture and apply calibration in the model's native coordinate space;
        # NEXT does not impose an algorithm-specific Y-axis inversion.
        sc_gaze_x, sc_gaze_y = model_gaze_x, model_gaze_y

        # While the overlay shows Smart Calib or range check dots, every frame
        # goes to the run's trace. The run decides which frames capture a dot
        # (gaze_capture) and records the whole trace. Lid and brow ride along:
        # the user holds a neutral face for the whole sequence, so they are
        # captures of "eyes normally open, brow at rest".
        # Gaze is captured before the median and One-Euro filters. Their lag
        # would otherwise carry the previous dot's fixation into the capture;
        # the fit's per-dot median already rejects frame noise.
        _sc_trace = self._next_smartcal_trace
        if _sc_trace is not None:
            cap_x, cap_y = raw_gaze if raw_gaze is not None else (sc_gaze_x, sc_gaze_y)
            _sc_trace.append((time.monotonic(), cap_x, cap_y, eyeopen_raw, eyebrow))

        # Apply the fitted transform (smart calib): raw model gaze -> true gaze
        # angle -> output gaze as a fraction of the configured gaze limits.
        # Smart Calib is NEXT's only calibration, so a fitted transform always
        # applies.
        _cal_x, _cal_y, _scaled = self._next_gaze_out(sc_gaze_x, sc_gaze_y)
        if _scaled:
            gaze_x, gaze_y = float(_cal_x), float(_cal_y)

        if self.eye_id == EyeId.RIGHT:
            if self.settings.gui_flip_x_axis_right:
                gaze_x = -gaze_x
        else:
            if self.settings.gui_flip_x_axis_left:
                gaze_x = -gaze_x
        if self.settings.gui_flip_y_axis:
            gaze_y = -gaze_y

        # The gaze the recenter offset is taken off, below. On the output scale
        # it may be past the avatar's eye range (+-1), which an eye often is:
        # full "up" is only 15 degrees by default. Clipping to +-1 before the
        # offset, as this used to, cut the range on one side of each axis by the
        # offset: after a recenter 0.2 to the right, the output topped out at
        # 0.8 however far right the eye looked, while left still reached -1.
        unclipped_x, unclipped_y = gaze_x, gaze_y
        if _scaled:
            # Still bounded (as the foveation gaze is), so a strong transform
            # can't throw the gaze anywhere.
            unclipped_x = float(np.clip(gaze_x, -NEXT_DFR_GAZE_LIMIT, NEXT_DFR_GAZE_LIMIT))
            unclipped_y = float(np.clip(gaze_y, -NEXT_DFR_GAZE_LIMIT, NEXT_DFR_GAZE_LIMIT))
            # Keep the result in the model's native output range so a strong
            # transform can't push extreme values downstream to OSC.
            gaze_x = float(np.clip(gaze_x, -1.0, 1.0))
            gaze_y = float(np.clip(gaze_y, -1.0, 1.0))

        self.rawx = gaze_x
        self.rawy = gaze_y

        # Lid/brow smart calibration: re-anchor this user's neutral face onto
        # the target output values (normal-open lid, neutral brow), leaving
        # fully closed and fully open/raised where they are. Captured by the
        # same dot sequence as the gaze fit; a no-op until that has run. The
        # same transform then applies the Manual Eyelid Tuning remap, if any.
        transform = self._next_expression_transform()
        eyeopen_raw, eyeopen = transform.openness(eyelid, squeeze)
        eyebrow = transform.brow(eyebrow)

        # Eyelid openness before the close/widen remap. Publish on the same
        # runtime channel LEAP uses so the settings-menu lid visualizer shows a
        # live indicator for NEXT too; this is what makes the close/widen
        # markers tunable against live tracking when NEXT calibration is
        # enabled. Post lid-calibration, so the markers and the remap below all
        # read the same scale.
        _set_runtime_value(f"raw_lid_{int(self.eye_id)}", float(eyeopen_raw))

        # No classic ellipse path here: NEXT calibrates with Smart Calib only
        # (see eyetrackapp's _next_smartcal_selected), so cal_osc is never fed
        # by this tracker and its saved recenter never runs: this one does.
        self._next_recenter(
            recenter_gaze if recenter_gaze is not None else (model_gaze_x, model_gaze_y), shared is not None
        )
        gaze_x = unclipped_x - self._next_recenter_offset_x
        gaze_y = unclipped_y - self._next_recenter_offset_y
        if _scaled:
            gaze_x = float(np.clip(gaze_x, -1.0, 1.0))
            gaze_y = float(np.clip(gaze_y, -1.0, 1.0))

        dfr_source = dfr_gaze if dfr_gaze is not None else raw_gaze
        if dfr_source is not None:
            self.dfr_x, self.dfr_y = self._next_dfr_gaze(*dfr_source)
        else:  # runner without a raw tap: fall back to the OSC gaze
            self.dfr_x, self.dfr_y = gaze_x, gaze_y

        # Fresh installs preserve the model's eyelid output (Smart Calib's
        # neutral anchor aside) until the user changes Manual Eyelid Tuning.
        self.eyeopen = eyeopen
        if shared is not None:
            self.eyeopen, eyebrow = self._next_couple_eyes(shared, transform, self.eyeopen, eyebrow)

        # Snap to fully-closed: NEXT openness near zero is treated as a blink so
        # the eye reports a clean 0.0 instead of jittering just above closed.
        if self.eyeopen < 0.08:
            self.eyeopen = 0.0

        gaze_y = self._next_squint_y(gaze_y, shared)

        dx = gaze_x - self.out_x
        dy = gaze_y - self.out_y
        self.avg_velocity = float(np.sqrt(dx * dx + dy * dy))
        self.out_x = gaze_x
        self.out_y = gaze_y

        self.squeeze = squeeze
        self.next_eyebrow = eyebrow
        self.next_pupil = None if pupil is None else float(pupil)
        self._enqueue_osc_message(
            OSCMessage(
                type=OSCMessageType.EYEBROW_INFO,
                data=(self.eye_id, eyebrow),
            )
        )
        self.current_algorithm = EyeInfoOrigin.NEXT
