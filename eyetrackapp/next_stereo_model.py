"""
------------------------------------------------------------------------------------------------------

                                               ,@@@@@@
                                            @@@@@@@@@@@            @@@
                                          @@@@@@@@@@@@      @@@@@@@@@@@
                                        @@@@@@@@@@@@@   @@@@@@@@@@@@@@
                                      @@@@@@@/         ,@@@@@@@@@@@@@
                                         /@@@@@@@@@@@@@@@  @@@@@@@@
                                    @@@@@@@@@@@@@@@@@@@@@@@@ @@@@@
                                @@@@@@@@                @@@@@

NEXT Hybrid / Stereo End-to-End Model.

A single ONNX forward pass that takes BOTH eyes at once and returns per-eye
expression outputs plus one shared gaze. ETVR, BSB and PSVR use their native
Hybrid models for one or two cameras, blacking out an unavailable eye. Legacy variants use
their stereo build when both eyes stream and their mono build otherwise.

ONNX contract (self-describing via metadata; see
E2E_ETVR_Stereo/src/export_onnx_stereo.py):
  input  'input'  : float32 [1, 6*T, H, W], raw RGB 0..255 (normalization baked
                    into the graph). Channels per time step = left-eye RGB (3)
                    then right-eye RGB (3); time steps oldest -> newest.
  output 'output' : float32 [1, 8] =
                    [eyebrow_l, eyelid_l, squeeze_l,
                     eyebrow_r, eyelid_r, squeeze_r,
                     gaze_x, gaze_y]
                    expressions sigmoid [0,1] (per eye); gaze tanh [-1,1] (shared).
  metadata        : missing_eye='black-frame', camera_timing='independent-latest',
                    gaze_y_axis='down'|'up', temporal_frames, frame_stride.
  ETVR exports from 112926 on add a second output 'pupil' : float32 [1, 2] =
                    [pupil_l, pupil_r], 0 constricted .. 1 dilated (see
                    next_model.PUPIL_OUTPUT_NAME); other exports have none.
  NEXT exports end with 'feat' : float32 [1, 2, d], each eye's tower
                    features, and 'tap' : float32 [1, 2, C, H, W], each eye's
                    spatial map before the tower's last 1x1 conv (both zero
                    for an absent eye), read by the user refinement
                    (next_refinement) and applied to the raw pass before any
                    filtering.
  Hybrid appends four monocular gaze values at [8:12]. The default tracker
  consumes [0:8], preserving shared gaze and per-eye expressions; [8:12] is
  smoothed separately for the opt-in per-eye gaze modes (next_eye_gaze).

CAMERA TIMING (the part the host app owns). The ETVR stereo model is trained to
be desync aware, but the timing decision itself is made out here, because frame
age is observable at capture time and ambiguous in pixels. Mirroring
E2E_ETVR_Stereo/src/infer_stereo.py, no inference path ever waits for the
slower camera; on every new frame from either eye:

  - both eyes fresh and within _SYNC_WINDOW_S: binocular gaze;
  - timestamp-skewed but nearly stationary: still binocular, because lag does
    not change a held gaze and the second view is more accurate;
  - timestamp-skewed and moving: black out the older eye, follow the newest;
  - older than _STALE_AFTER_S: that eye is treated as missing (black frame).

The one exception is a hardware-paired source (Steam Frame), whose cameras deliver
both eyes together with one capture time: there the first eye waits a few
milliseconds for its partner, so one pass covers the pair instead of two.

Black frames are the trained missing-eye sentinel, so the model's own monocular
gaze head takes over without any host-side special casing. Temporal histories
are kept per eye, so one camera stuttering never corrupts or stalls the other.

Algorithm App Implementation By: Prohurtz

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
------------------------------------------------------------------------------------------------------
"""

import os
import logging
import threading
import time
from collections import deque
from typing import NamedTuple

import numpy as np
import cv2
import onnxruntime

from eye import EyeId
from frame_eye import is_steam_frame
from next_model import (
    NEXT_FILTER_STEP_S,
    PUPIL_LID_HOLD,
    SHARED_GAZE_Y_SIGN,
    PupilFilter,
    TimedMedian,
    feat_dim,
    feat_output_index,
    output_feat,
    pupil_output_index,
    tap_output_index,
    tap_shape,
    model_file_for_variant,
    split_variant,
)
from next_eye_coupling import NextExpressionCoupler
from next_eye_gaze import PerEyeGaze
from next_refinement import NextRefinement
from next_smooth import GAZE_BAND, GAZE_LEAD, Smoother, Snap
from one_euro_filter import OneEuroFilter
from utils.misc_utils import resource_path
from utils.onnx_runtime import DML_INFERENCE_LOCK, create_inference_session

logger = logging.getLogger(__name__)

os.environ["OMP_NUM_THREADS"] = "1"

# Same running-median jitter reject as the mono model (see next_model.py): a
# short causal median kills single-frame spikes before the One-Euro derivative
# term can amplify them. Applied to the two eyebrows and the shared gaze.
_BROW_MEDIAN_WINDOW = 5
_GAZE_MEDIAN_WINDOW = 3

# Per-output One-Euro multipliers, in the model's 8-output order. Mirrors the
# mono ordering intent: eyebrows filtered most, gaze & squeeze next, eyelids
# least, duplicated across the left/right expression triples.
#          ebL  elidL  sqL   ebR  elidR  sqR   gx   gy
_FILTER_MUL = np.array([1.0, 10.0, 5.0, 1.0, 10.0, 5.0, 0.1, 0.1], dtype=np.float32)
# Hybrid per-eye gaze [8:12] (see next_eye_gaze) gets exactly the shared gaze's
# median and One-Euro settings, on a separate filter so [0:8] is untouched.
_EYE_GAZE_FILTER_MUL = np.full(4, _FILTER_MUL[6], dtype=np.float32)

# Foveated rendering wants fast response, so its gaze always runs the median +
# One-Euro chain at fixed settings, whatever the slider says. The slider tunes the
# VRChat gaze (Smoother) instead. Lighter than the slider default (0.003162, 1.525):
# 3x the cutoff and 1.5x the speed term settle a large saccade in ~175 ms instead
# of ~235 ms and a small one ~45% sooner, with resting jitter still far below the
# raw signal's. This stream also feeds the gaze shared memory (SteamVR driver,
# OpenXR layer, dashboard gaze marker).
_DFR_CUTOFF, _DFR_BETA = 0.009486, 2.2875
_DEFAULT_CUTOFF = 0.003162  # slider default: Smoother runs unscaled here


# A model stamped gaze_space=tan outputs the tangent of the gaze angle; the
# others output a position in the collection overlay's range, where +-1 was
# about 30 degrees. The same eye movement is tan(30 deg) as large in tangents,
# and so is the frame noise, so the Smoother's bands shrink by that much.
GAZE_SPACE_TAN = "tan"
_TAN_GAZE_UNIT = 0.5774


def _smoother_scale(base_cutoff: float) -> float:
    """Time/band scale of the VRChat gaze Smoother for a min_cutoff slider
    value: 1.0 at the default, larger (steadier) as the slider goes up."""
    if not base_cutoff > 0:
        return 1.0
    return float(np.clip((_DEFAULT_CUTOFF / base_cutoff) ** 0.3, 0.2, 5.0))


# ImageNet normalization constants (CHW), only used for the (not expected)
# legacy case where an export didn't bake normalization into the graph.
_MEAN = np.array([0.485, 0.456, 0.406], dtype=np.float32).reshape(3, 1, 1)
_STD = np.array([0.229, 0.224, 0.225], dtype=np.float32).reshape(3, 1, 1)

# Timing policy, matching the defaults of E2E_ETVR_Stereo/src/infer_stereo.py.
# Max capture-time skew that still fuses two moving eyes binocularly.
_SYNC_WINDOW_S = 0.035
# Age at which a camera is considered gone and its eye is blacked out.
_STALE_AFTER_S = 0.25
# Mean normalized frame delta below which an eye counts as stationary, in which
# case a skewed pair is still fused (lag cannot change a held gaze).
_STABLE_MOTION = 0.012
# Downscale used for that motion estimate.
_MOTION_SIZE = 48
# How long the peer eye may be silent before the caller drops back to the mono
# model. Deliberately much longer than _STALE_AFTER_S: a short stutter is
# absorbed inside the stereo pass (peer blacked out, monocular head), and only a
# camera that is really gone flips the whole tracker back to mono. Prevents
# mode flapping around the staleness boundary.
_PEER_ACTIVE_S = 1.0
# Paired sources only: how long an eye waits for the other half of its pair.
_PAIR_WAIT_S = 0.008

_OTHER_EYE = {EyeId.LEFT: EyeId.RIGHT, EyeId.RIGHT: EyeId.LEFT}


def stereo_model_file(variant: str):
    """The shared Hybrid ONNX for a GUI variant, or None if absent.

    Every headset and model size uses the same export as the per-eye
    fallback."""
    hybrid = model_file_for_variant(variant)
    return hybrid if os.path.exists(resource_path(hybrid)) else None


class _Frame:
    """One captured eye frame plus its lazily computed derivatives.

    Preprocessing is deferred so that frames submitted while the tracker is
    still running the mono model (peer not up yet) cost nothing beyond the
    append."""

    __slots__ = ("ts", "bgr", "chw", "thumb", "motion")

    def __init__(self, ts: float, bgr: np.ndarray):
        self.ts = float(ts)
        self.bgr = bgr
        self.chw = None
        self.thumb = None
        self.motion = None


class NEXT_Stereo_cls:
    """Wraps Hybrid/stereo ONNX and smooths its primary eight outputs."""

    def __init__(self, model_path: str, use_gpu: bool = False):
        self.model_path = model_path
        self.use_gpu = bool(use_gpu)
        onnxruntime.disable_telemetry_events()
        options = onnxruntime.SessionOptions()
        options.inter_op_num_threads = 1
        # The Frame has 8 cores and nothing else for the eye model to share with,
        # and one thread caps a pass rate below its 72 fps cameras.
        options.intra_op_num_threads = 2 if is_steam_frame() else 1
        options.execution_mode = onnxruntime.ExecutionMode.ORT_SEQUENTIAL
        options.graph_optimization_level = onnxruntime.GraphOptimizationLevel.ORT_ENABLE_ALL
        options.enable_mem_pattern = False

        ort_session, self.uses_directml = create_inference_session(
            resource_path(model_path),
            options,
            use_gpu=self.use_gpu,
            component="NEXT Stereo",
            logger=logger,
        )
        self.ort_session = ort_session

        model_input = ort_session.get_inputs()[0]
        self.input_name = model_input.name
        # fp16 stereo exports keep float32 I/O (keep_io_types=True), so this is
        # float32 in practice; honor whatever the graph declares regardless.
        self.input_dtype = np.float16 if "float16" in model_input.type else np.float32
        self.input_size = int(model_input.shape[-1])

        meta = ort_session.get_modelmeta().custom_metadata_map
        # Stereo exports bake /255 + ImageNet normalization into the graph.
        self.raw_input = meta.get("preprocess") == "rgb-raw-0-255"
        # Temporal stereo stacks T left/right PAIRS channel-wise (6*T), oldest
        # -> newest, frame_stride camera frames apart.
        self.temporal_frames = max(1, int(meta.get("temporal_frames", 1)))
        self.frame_stride = max(1, int(meta.get("frame_stride", 2)))
        output_size = ort_session.get_outputs()[0].shape[-1]
        if model_input.shape[1] != 6 * self.temporal_frames or output_size not in (8, 12):
            raise ValueError("NEXT shared model requires 6*T input channels and 8 or 12 outputs")
        self.supports_single_eye = meta.get("hybrid") == "per-eye-gaze" and output_size == 12
        self.pupil_index = pupil_output_index(ort_session)
        self.feat_index = feat_output_index(ort_session)
        self.feat_dim = feat_dim(ort_session)
        self.tap_index = tap_output_index(ort_session)
        self.tap_shape = tap_shape(ort_session)
        self.gaze_space = meta.get("gaze_space", "norm")
        # Gaze Y is normalized to the app's convention, which is whatever the
        # deployed mono NEXT exports do (they carry no axis stamp, and their
        # output is correct downstream with no flip). Every stereo export
        # shipped so far comes out inverted against that and has to be negated
        # here, or Y flips the moment the tracker hands over between the mono
        # and the stereo model.
        #
        # The declared gaze_y_axis does NOT predict this and is deliberately
        # not consulted: ETVR stereo declares 'down', BSB stereo declares 'up'
        # (its head negates the mono head's Y), and both were observed flipped
        # in the app. Re-check on a headset if a future export changes its
        # convention; SHARED_GAZE_Y_SIGN also controls the per-eye Hybrid fallback.
        self.gaze_y_sign = SHARED_GAZE_Y_SIGN

        # Trained missing-eye sentinel: a spatially constant black frame, in
        # whatever input space this export expects.
        black = np.zeros((3, self.input_size, self.input_size), dtype=np.float32)
        self.black = (black if self.raw_input else ((black - _MEAN) / _STD)).astype(self.input_dtype)
        self._input_buf = None

        # Fixed-step filter and time-span medians: one eye (one pass per frame)
        # and two eyes (a pass per frame of either eye) respond identically.
        self.one_euro_filter = OneEuroFilter(
            np.zeros(8, dtype=np.float32),
            min_cutoff=1.0,
            beta=0.0,
            step_s=NEXT_FILTER_STEP_S,
        )
        self._brow_l_window = TimedMedian(_BROW_MEDIAN_WINDOW)
        self._brow_r_window = TimedMedian(_BROW_MEDIAN_WINDOW)
        self._gaze_x_window = TimedMedian(_GAZE_MEDIAN_WINDOW)
        self._gaze_y_window = TimedMedian(_GAZE_MEDIAN_WINDOW)
        # Last raw expression triple each eye produced while it was actually
        # fed to the model (see postprocess).
        self._last_expr = {EyeId.LEFT: None, EyeId.RIGHT: None}
        self.init_eye_gaze_state()

    def init_eye_gaze_state(self) -> None:
        """Smoothing state of the Hybrid per-eye gaze [x_l, y_l, x_r, y_r];
        last_eye_gaze / last_raw_eye_gaze stay None for an 8-output export."""
        self.eye_gaze_filter = OneEuroFilter(
            np.zeros(4, dtype=np.float32),
            min_cutoff=1.0,
            beta=0.0,
            step_s=NEXT_FILTER_STEP_S,
        )
        self.eye_gaze_filter.min_cutoff[:] = _DFR_CUTOFF * _EYE_GAZE_FILTER_MUL
        self.eye_gaze_filter.beta[:] = _DFR_BETA * _EYE_GAZE_FILTER_MUL
        self._eye_gaze_windows = [TimedMedian(_GAZE_MEDIAN_WINDOW) for _ in range(4)]
        # VRChat gaze goes through next_smooth (steady on a still eye, immediate
        # on a move, held through blinks, one-eye passes bridged). The median +
        # One-Euro chain above runs alongside it at fixed settings for DFR.
        self._gaze_smoother = Smoother()
        self._eye_gaze_snaps = [Snap(*GAZE_BAND, lead=GAZE_LEAD) for _ in range(2)]
        self._gaze_scale = (1.0, 1.0)
        self._per_eye_gaze = PerEyeGaze()
        self.last_eye_gaze = None
        self.last_raw_eye_gaze = None
        self.last_dfr_gaze = None
        self.last_dfr_eye_gaze = None
        self._pupil_filters = {EyeId.LEFT: PupilFilter(), EyeId.RIGHT: PupilFilter()}
        self.last_raw_pupil = None
        self.last_pupil = None

    # Overlay positions unless the export says otherwise (see GAZE_SPACE_TAN).
    gaze_space = "norm"

    def _set_smoother_scale(self, scale: float) -> None:
        unit = _TAN_GAZE_UNIT if self.gaze_space == GAZE_SPACE_TAN else 1.0
        if (scale, unit) == self._gaze_scale:
            return
        self._gaze_scale = (scale, unit)
        tau, d0, d1 = GAZE_BAND[0] * scale, GAZE_BAND[1] * scale * unit, GAZE_BAND[2] * scale * unit
        for snap in (*self._gaze_smoother.g.values(), *self._eye_gaze_snaps):
            snap.tau, snap.d0, snap.d1 = tau, d0, d1

    def chw(self, frame: _Frame) -> np.ndarray:
        """One BGR eye frame -> [3, H, W] in the model's input dtype (raw 0..255
        RGB, or normalized for the legacy non-baked case). Cached on the frame."""
        if frame.chw is None:
            img = cv2.resize(
                frame.bgr,
                (self.input_size, self.input_size),
                # Area averaging matches the antialiased downscale the models were trained on.
                interpolation=cv2.INTER_AREA,
            )
            img = cv2.cvtColor(img, cv2.COLOR_BGR2RGB).transpose(2, 0, 1)
            dtype = getattr(self, "input_dtype", np.float32)
            if self.raw_input:
                img = img.astype(dtype)
            else:
                img = ((img.astype(np.float32) / 255.0 - _MEAN) / _STD).astype(dtype, copy=False)
            frame.chw = img
        return frame.chw

    def input_buffer(self, channels: int) -> np.ndarray:
        shape = (1, channels, self.input_size, self.input_size)
        buf = getattr(self, "_input_buf", None)
        if buf is None or buf.shape != shape:
            buf = np.empty(shape, dtype=getattr(self, "input_dtype", np.float32))
            self._input_buf = buf
        return buf

    def thumb(self, frame: _Frame) -> np.ndarray:
        """Small grayscale copy used for the stationary-eye test."""
        if frame.thumb is None:
            small = cv2.resize(frame.bgr, (_MOTION_SIZE, _MOTION_SIZE), interpolation=cv2.INTER_AREA)
            frame.thumb = cv2.cvtColor(small, cv2.COLOR_BGR2GRAY).astype(np.float32)
        return frame.thumb

    def forward(self, x: np.ndarray) -> np.ndarray:
        """Raw 8- or 12-vector for one prepared [1, 6*T, H, W] input. The raw
        [pupil_l, pupil_r] of the same pass, if the export has them, is left in
        last_raw_pupil for postprocess()."""
        x = x.astype(self.input_dtype, copy=False)
        if self.uses_directml:
            with DML_INFERENCE_LOCK:
                result = self.ort_session.run(None, {self.input_name: x})
        else:
            result = self.ort_session.run(None, {self.input_name: x})
        index = getattr(self, "pupil_index", None)
        self.last_raw_pupil = result[index][0].astype(np.float32) if index is not None and index < len(result) else None
        self.last_raw_feat = output_feat(result, getattr(self, "feat_index", None))
        self.last_raw_tap = output_feat(result, getattr(self, "tap_index", None))
        return result[0][0].astype(np.float32)

    def postprocess(self, raw: np.ndarray, valid: dict, base_cutoff: float, base_beta: float) -> np.ndarray:
        """Axis normalization, missing-eye expression hold, median spike reject
        and One-Euro smoothing. Returns the filtered 8-vector in model order.
        The user refinement (next_refinement), when one is set, is applied to
        the raw pass first, so every output and every filter sees it."""
        refinement = getattr(self, "refinement", None)
        if refinement is not None:
            raw, self.last_raw_pupil = refinement.process(
                raw,
                self.gaze_y_sign,
                getattr(self, "last_raw_feat", None),
                valid,
                getattr(self, "last_raw_pupil", None),
                (EyeId.LEFT, EyeId.RIGHT),
                getattr(self, "last_raw_tap", None),
            )
        self.last_raw_feat = None
        self.last_raw_tap = None
        # Hybrid extends the legacy stereo contract in place. Its auxiliary
        # monocular gaze heads are not expression/filter channels; they are
        # smoothed on their own below (per-eye gaze modes).
        eye_raw = raw[8:12].astype(np.float32) if raw.shape[0] >= 12 else None
        raw = raw[:8].copy()
        self.one_euro_filter.min_cutoff[:] = base_cutoff * _FILTER_MUL
        self.one_euro_filter.beta[:] = base_beta * _FILTER_MUL
        # The gaze channels of this filter feed DFR and ignore the sliders.
        self.one_euro_filter.min_cutoff[6:8] = _DFR_CUTOFF * _FILTER_MUL[6:8]
        self.one_euro_filter.beta[6:8] = _DFR_BETA * _FILTER_MUL[6:8]
        self._set_smoother_scale(_smoother_scale(base_cutoff))

        raw[7] *= self.gaze_y_sign
        # Shared gaze straight from the model, before any filtering: foveated
        # rendering wants it unsmoothed (see EyeInfo.dfr_x).
        self.last_raw_gaze = (float(raw[6]), float(raw[7]))

        # An eye fed a black frame has its expressions zeroed by design, which
        # downstream would read as a blink plus a dropped eyebrow. Gaze is
        # meant to follow the newest eye, but expressions are not: hold that
        # eye's last real values instead, so a lagging or stuttering camera
        # can't fake a blink. The zeros never reach the smoothing state either.
        now = time.perf_counter()
        self._filter_pupil(raw, valid, now)
        for eye, base in ((EyeId.LEFT, 0), (EyeId.RIGHT, 3)):
            if valid.get(eye, True):
                self._last_expr[eye] = raw[base : base + 3].copy()
            elif self._last_expr[eye] is not None:
                raw[base : base + 3] = self._last_expr[eye]

        # Running-median spike reject on the two eyebrows and the shared gaze.
        model_gaze = raw[6:8].copy()
        raw[0] = self._brow_l_window(float(raw[0]), now)
        raw[3] = self._brow_r_window(float(raw[3]), now)
        raw[6] = self._gaze_x_window(float(raw[6]), now)
        raw[7] = self._gaze_y_window(float(raw[7]), now)

        out = self.one_euro_filter(raw).astype(np.float32)
        valid_l, valid_r = valid.get(EyeId.LEFT, True), valid.get(EyeId.RIGHT, True)
        if eye_raw is not None:
            # The export negates channels 9 and 11 together with 7.
            eye_raw[1] *= self.gaze_y_sign
            eye_raw[3] *= self.gaze_y_sign
        self.last_dfr_gaze = (float(out[6]), float(out[7]))
        # Raw lids drive the blink hold; the model's own per-eye gaze (the
        # fused gaze itself on an 8-output export) bridges one-eye passes.
        vec = np.zeros(12, dtype=np.float64)
        vec[:6] = raw[:6]
        vec[6:8] = model_gaze
        vec[8:12] = eye_raw if eye_raw is not None else np.tile(model_gaze, 2)
        out[6:8] = self._gaze_smoother(now, vec, valid_l, valid_r, gaze_only=True)[6:8]
        if eye_raw is not None:
            self._filter_eye_gaze(eye_raw, valid, float(raw[1]), float(raw[4]), now)
        return out

    def _filter_pupil(self, raw, valid, now) -> None:
        """Per-eye pupil dilation of this pass (last_pupil = (left, right),
        None without a pupil head). Read before the missing-eye expression hold:
        an eye on the black sentinel or with its lid too far down to see the
        pupil keeps its last value instead of reading as constricted."""
        pupil = getattr(self, "last_raw_pupil", None)
        self.last_raw_pupil = None
        if pupil is None:
            self.last_pupil = None
            return
        filters = self._pupil_filters
        self.last_pupil = tuple(
            filters[eye](
                float(pupil[i]),
                valid.get(eye, True) and float(raw[3 * i + 1]) >= PUPIL_LID_HOLD,
                now,
            )
            for i, eye in enumerate((EyeId.LEFT, EyeId.RIGHT))
        )

    def _filter_eye_gaze(self, eye_raw, valid, lid_l, lid_r, now) -> None:
        """Per-eye gaze for the independent / dominant gaze modes. Unusable
        eyes (black sentinel, wink) are rebuilt before any filtering, so the
        sentinel's zeros never reach the filter state."""
        valid_l, valid_r = valid.get(EyeId.LEFT, True), valid.get(EyeId.RIGHT, True)
        eye = self._per_eye_gaze.update(eye_raw, valid_l, valid_r, lid_l, lid_r, now)
        self.last_raw_eye_gaze = eye.copy()
        # DFR: the median + One-Euro chain at fixed settings.
        dfr = eye.copy()
        for i, window in enumerate(self._eye_gaze_windows):
            dfr[i] = window(float(dfr[i]), now)
        self.last_dfr_eye_gaze = self.eye_gaze_filter(dfr).astype(np.float32)
        # VRChat: an eye rebuilt from its peer is as trustworthy as the peer.
        trust_l, trust_r = self._gaze_smoother.trust
        trust = (trust_l if valid_l else trust_r, trust_r if valid_r else trust_l)
        dt = self._gaze_smoother.dt
        self.last_eye_gaze = np.concatenate(
            [self._eye_gaze_snaps[i](now, eye[2 * i : 2 * i + 2], dt, trust[i]) for i in range(2)]
        ).astype(np.float32)


class SharedPass(NamedTuple):
    """One shared pass as an eye was served it (see next_eye_coupling)."""

    pass_id: int  # increasing per coordinator
    result: np.ndarray  # filtered 8-vector
    both_eyes: bool  # neither eye was the black-frame sentinel
    ts: float  # perf_counter when the pass was filtered
    # Hybrid per-eye gaze [x_l, y_l, x_r, y_r] of the same pass (filtered /
    # unfiltered), None for 8-output exports. See next_eye_gaze.
    eye_gaze: np.ndarray | None = None
    raw_eye_gaze: np.ndarray | None = None
    # Foveated-rendering gaze of the same pass (fixed One-Euro chain).
    dfr_eye_gaze: np.ndarray | None = None
    # Filtered (left, right) pupil dilation, 0..1, each None until that eye
    # was seen; None for exports without a pupil head.
    pupil: tuple | None = None
    raw_gaze: tuple | None = None
    dfr_gaze: tuple | None = None


def slice_stereo_result(result: np.ndarray, eye_id) -> tuple:
    """Extract one eye's (gaze_x, gaze_y, eyebrow, eyelid, squeeze) from the
    8-output stereo result. Gaze is shared; expressions are per eye."""
    ebL, elidL, sqL, ebR, elidR, sqR, gx, gy = (float(v) for v in result)
    if eye_id == EyeId.LEFT:
        return gx, gy, ebL, elidL, sqL
    return gx, gy, ebR, elidR, sqR


class StereoNextCoordinator:
    """Shared across both eye threads: owns the single stereo session, the two
    per-eye frame histories and the no-wait timing policy.

    Each eye thread submit()s every frame it captures (cheap: the frame is only
    stored), and calls run() to get its slice of the result. Legacy models
    also require peer_active(); Hybrid works with either eye alone. run() never
    waits for the peer camera: it infers from whatever each eye has right now, with the
    older/stale eye replaced by the trained black-frame sentinel when keeping it
    would smear a moving gaze."""

    def __init__(self, model_path: str, use_gpu: bool = False):
        self.runner = NEXT_Stereo_cls(model_path, use_gpu)
        self.supports_single_eye = self.runner.supports_single_eye
        # The user refinement this model applies (synced from the settings by
        # the eye threads) and the pass recorder the calibration runs read.
        self.refinement = NextRefinement(os.path.basename(str(model_path)), self.runner.feat_dim, self.runner.tap_shape)
        self.runner.refinement = self.refinement
        self._state_lock = threading.Lock()
        self._submitted = threading.Condition(self._state_lock)
        self._infer_lock = threading.Lock()
        # Set by the eye threads when both eyes come from one paired source.
        self.paired = False
        keep = max(2, (self.runner.temporal_frames - 1) * self.runner.frame_stride + 2)
        self._hist = {
            EyeId.LEFT: deque(maxlen=keep),
            EyeId.RIGHT: deque(maxlen=keep),
        }
        self._ver = {EyeId.LEFT: 0, EyeId.RIGHT: 0}
        self._result = None  # latest filtered 8-vector
        self._raw_gaze = None  # (gaze_x, gaze_y) of the same pass, before filtering
        self._dfr_gaze = None  # same pass through the fixed One-Euro chain (DFR)
        self._result_ver = None  # (left_ver, right_ver) it was computed from
        # Capture timestamp each eye actually contributed to _result, None when
        # that eye was blacked out. Used to skip a redundant second pass.
        self._result_ts = {EyeId.LEFT: None, EyeId.RIGHT: None}
        self._pass = None  # SharedPass of _result
        self._served = {EyeId.LEFT: None, EyeId.RIGHT: None}
        self.expression_coupler = NextExpressionCoupler()
        self.last_mode = "none"
        self.last_skew_ms = 0.0

    def submit(self, eye_id, bgr_frame: np.ndarray, capture_ts: float) -> None:
        """Publish this eye's newest frame. Cheap by design: no preprocessing
        happens until a stereo pass actually consumes the frame."""
        # Capture timestamps come from the camera thread's perf_counter, the
        # same clock the timing policy compares against.
        if capture_ts is None:
            capture_ts = time.perf_counter()
        with self._state_lock:
            history = self._hist[eye_id]
            # A gap longer than the staleness window means the temporal history
            # would splice pre-gap frames into the stack. Start that eye over.
            if history and capture_ts - history[-1].ts > _STALE_AFTER_S:
                history.clear()
            history.append(_Frame(capture_ts, bgr_frame))
            self._ver[eye_id] += 1
            self._submitted.notify_all()

    def reset_eye(self, eye_id) -> None:
        """Drop this eye's frame history (its camera picture changed, e.g. a new
        rotation): the temporal stack must not mix the old and new pictures."""
        with self._state_lock:
            self._hist[eye_id].clear()

    def peer_active(self, eye_id) -> bool:
        """True when the other eye is streaming, i.e. two eyes are connected and
        the stereo model should be driving both of them."""
        with self._state_lock:
            history = self._hist[_OTHER_EYE[eye_id]]
            last_ts = history[-1].ts if history else None
        return last_ts is not None and (time.perf_counter() - last_ts) <= _PEER_ACTIVE_S

    def run(self, eye_id, base_cutoff: float, base_beta: float):
        """Run (or reuse) one stereo pass and return this eye's
        (gaze_x, gaze_y, eyebrow, eyelid, squeeze)."""
        # One session, one inference at a time. The waiting eye re-reads the
        # state afterwards and skips its own pass if the peer's pass already
        # consumed this eye's newest frame. Two eyes on one camera (bigscreen)
        # therefore cost exactly one pass per frame, and a CPU-bound session
        # with two independent cameras degrades to one pass per pair instead of
        # queueing up.
        if self.paired:
            self._wait_for_pair(eye_id)
        with self._infer_lock:
            with self._state_lock:
                version = (self._ver[EyeId.LEFT], self._ver[EyeId.RIGHT])
                if self._result is not None and self._covered_locked(eye_id, version):
                    self._served[eye_id] = self._pass
                    return slice_stereo_result(self._result, eye_id)
                snapshot = {
                    EyeId.LEFT: list(self._hist[EyeId.LEFT]),
                    EyeId.RIGHT: list(self._hist[EyeId.RIGHT]),
                }

            # Preprocessing and inference run outside the state lock so the
            # peer eye thread can keep publishing frames meanwhile.
            valid, skew, mode = self._policy(snapshot, time.perf_counter())
            x = self._build_input(snapshot, valid)
            raw = self.runner.forward(x)
            out = self.runner.postprocess(raw, valid, base_cutoff, base_beta)
            raw_gaze = getattr(self.runner, "last_raw_gaze", None)
            dfr_gaze = getattr(self.runner, "last_dfr_gaze", None)

            with self._state_lock:
                self._result = out
                self._raw_gaze = raw_gaze
                self._dfr_gaze = dfr_gaze
                self._result_ver = version
                for eye in (EyeId.LEFT, EyeId.RIGHT):
                    self._result_ts[eye] = snapshot[eye][-1].ts if valid[eye] and snapshot[eye] else None
                previous = self._pass.pass_id if self._pass is not None else -1
                self._pass = SharedPass(
                    previous + 1,
                    out,
                    bool(valid[EyeId.LEFT] and valid[EyeId.RIGHT]),
                    time.perf_counter(),
                    getattr(self.runner, "last_eye_gaze", None),
                    getattr(self.runner, "last_raw_eye_gaze", None),
                    getattr(self.runner, "last_dfr_eye_gaze", None),
                    getattr(self.runner, "last_pupil", None),
                    raw_gaze,
                    dfr_gaze,
                )
                self._served[eye_id] = self._pass
                self.last_mode = mode
                self.last_skew_ms = skew * 1000.0
        return slice_stereo_result(out, eye_id)

    def served_pass(self, eye_id):
        """The SharedPass this eye's latest run() answered from, or None."""
        with self._state_lock:
            return self._served[eye_id]

    def raw_gaze(self):
        """Shared (gaze_x, gaze_y) of the latest pass before median and One-Euro
        filtering, or None before the first pass."""
        with self._state_lock:
            return self._raw_gaze

    def dfr_gaze(self):
        """Shared (gaze_x, gaze_y) of the latest pass for foveated rendering:
        median + One-Euro at fixed settings. None before the first pass."""
        with self._state_lock:
            return self._dfr_gaze

    def _wait_for_pair(self, eye_id) -> None:
        """Give the other half of this eye's camera pair a moment to arrive, so
        one pass covers both eyes and the peer's run() reuses it. Never waits for
        a peer that is absent or stale."""
        peer = _OTHER_EYE[eye_id]
        with self._submitted:
            own = self._hist[eye_id]
            if not own:
                return
            ts = own[-1].ts

            def peer_caught_up():
                h = self._hist[peer]
                return not h or h[-1].ts >= ts or ts - h[-1].ts > _STALE_AFTER_S

            self._submitted.wait_for(peer_caught_up, timeout=_PAIR_WAIT_S)

    def _covered_locked(self, eye_id, version) -> bool:
        """True when the stored result already answers this eye's newest frame:
        either nothing changed at all since it was computed, or the pass that
        produced it fed in a frame of this eye with the same capture time."""
        if self._result_ver == version:
            return True
        history = self._hist[eye_id]
        used_ts = self._result_ts[eye_id]
        return bool(history) and used_ts is not None and used_ts == history[-1].ts

    def _motion(self, history: list) -> float:
        """Mean normalized frame-to-frame delta for one eye, cached per frame."""
        if len(history) < 2:
            return 0.0
        newest = history[-1]
        if newest.motion is None:
            previous = self.runner.thumb(history[-2])
            current = self.runner.thumb(newest)
            newest.motion = float(np.mean(np.abs(current - previous)) / 255.0)
        return newest.motion

    def _policy(self, snapshot: dict, now: float):
        """Decide which eyes feed this pass. Returns (valid, skew_s, mode)."""
        left, right = snapshot[EyeId.LEFT], snapshot[EyeId.RIGHT]
        fresh_l = bool(left) and (now - left[-1].ts) <= _STALE_AFTER_S
        fresh_r = bool(right) and (now - right[-1].ts) <= _STALE_AFTER_S
        if not (fresh_l and fresh_r):
            mode = "left-only" if fresh_l else "right-only" if fresh_r else "none"
            return {EyeId.LEFT: fresh_l, EyeId.RIGHT: fresh_r}, 0.0, mode

        ts_l, ts_r = left[-1].ts, right[-1].ts
        skew = abs(ts_l - ts_r)
        if skew <= _SYNC_WINDOW_S:
            return {EyeId.LEFT: True, EyeId.RIGHT: True}, skew, "both-synced"
        # Skewed. A stationary pair is still worth fusing: the lag cannot have
        # changed a held gaze, and two views are more accurate than one.
        if max(self._motion(left), self._motion(right)) <= _STABLE_MOTION:
            return {EyeId.LEFT: True, EyeId.RIGHT: True}, skew, "both-stable"
        newest_is_left = ts_l > ts_r
        return (
            {EyeId.LEFT: newest_is_left, EyeId.RIGHT: not newest_is_left},
            skew,
            "left-fresh" if newest_is_left else "right-fresh",
        )

    def _eye_stack(self, history: list, usable: bool) -> list:
        """This eye's T time steps, oldest -> newest. An unusable eye becomes
        the trained black-frame sentinel at every step."""
        frames = self.runner.temporal_frames
        if not usable or not history:
            return [self.runner.black] * frames
        stride = self.runner.frame_stride
        return [self.runner.chw(history[max(0, len(history) - 1 - (frames - 1 - k) * stride)]) for k in range(frames)]

    def _build_input(self, snapshot: dict, valid: dict) -> np.ndarray:
        """[1, 6*T, H, W], left then right within each time step."""
        left = self._eye_stack(snapshot[EyeId.LEFT], valid[EyeId.LEFT])
        right = self._eye_stack(snapshot[EyeId.RIGHT], valid[EyeId.RIGHT])
        frames = self.runner.temporal_frames
        buf = self.runner.input_buffer(6 * frames)
        for k in range(frames):
            buf[0, 6 * k : 6 * k + 3] = left[k]
            buf[0, 6 * k + 3 : 6 * k + 6] = right[k]
        return buf


_coordinator: StereoNextCoordinator | None = None
_coordinator_key = None
_coordinator_generation = 0
_coordinator_lock = threading.Lock()


def coordinator_generation() -> int:
    return _coordinator_generation


def current_coordinator():
    """The coordinator in use, or None; never builds one."""
    with _coordinator_lock:
        return _coordinator


def get_stereo_coordinator(variant: str, use_gpu: bool = False):
    """Process-wide coordinator (one ONNX session shared by both eyes), or
    None when the selected variant has no shared build or its session cannot
    be created. A None result selects the per-eye NEXT fallback.

    Rebuilt when the headset, model size or execution device changes."""
    global _coordinator, _coordinator_key, _coordinator_generation
    hmd, size = split_variant(variant)
    key = (hmd, size, bool(use_gpu))
    with _coordinator_lock:
        if _coordinator_key == key:
            return _coordinator
        path = stereo_model_file(variant)
        coordinator = None
        if path is None:
            logger.info(
                "No shared NEXT model for variant %s; using the per-eye model for both eyes.",
                hmd,
            )
        else:
            try:
                coordinator = StereoNextCoordinator(path, use_gpu)
                logger.info("NEXT shared model loaded: %s", path)
            except Exception as exc:
                logger.warning(
                    "NEXT Stereo session unavailable (%s); falling back to the per-eye model.",
                    exc,
                )
        # Cached even when None so a missing model isn't retried every frame.
        _coordinator_key = key
        _coordinator = coordinator
        _coordinator_generation += 1
        return coordinator
