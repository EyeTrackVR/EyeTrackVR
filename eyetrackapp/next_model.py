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
                              ,@@@                        @@@@&
                                             @@@@@@.       @@@@
                                   @@@     @@@@@@@@@/      @@@@@
                                   ,@@@.     @@@@@@((@     @@@@(
                                   //@@@        ,,  @@@@  @@@@@
                                   @@@(                @@@@@@@
                                   @@@  @          @@@@@@@@#
                                       @@@@@@@@@@@@@@@@@
                                      @@@@@@@@@@@@@(

NEXT End-to-End Model: raw RGB inference (gaze, eyebrow, eyelid, squint).
Models: NEXT (LEAPv2_Training/NEXT), one export family per headset.
Algorithm App Implementation By: Prohurtz

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
------------------------------------------------------------------------------------------------------
"""

import os
import logging
import time
from collections import deque
import numpy as np
import cv2
import onnxruntime
from eye import EyeId
from one_euro_filter import OneEuroFilter
from utils.misc_utils import resource_path
from utils.onnx_runtime import DML_INFERENCE_LOCK, create_inference_session

logger = logging.getLogger(__name__)

os.environ["OMP_NUM_THREADS"] = "1"

# NEXT smoothing is tuned in time, not per inference pass. Both eyes feed one
# shared filter, so two cameras used to mean twice the passes and a visibly
# faster response than one camera (or than slower cameras). Every NEXT filter
# now steps at this fixed rate: 120 Hz, i.e. two 60 fps eyes, which keeps the
# established dual-eye feel and gives one eye the same response.
NEXT_FILTER_STEP_S = 1.0 / 120.0

# Median window (samples at NEXT_FILTER_STEP_S) applied to the raw eyebrow before the One-Euro filter.
# A running median rejects very fast jitter from single frame spikes and frame to
# frame oscillation that the One Euro speed term would otherwise pass, and it
# costs only ~(N-1)/2 frames of lag, which is negligible for a slow brow signal.
# Odd window so the median is a real sample. Bump higher for stronger rejection.
_BROW_MEDIAN_WINDOW = 5

# Same idea for the two gaze channels. The model under-drives its output range
# (empirically ~±0.6 even at full gaze), so calibration must apply a gain > 1 to
# reach the full ±1 output which also multiplies any raw jitter. A single
# spurious spike frame (observed frame-to-frame gaze jumps up to ~0.46) then gets
# amplified into a jump toward the extremes ("snaps to a corner even when not
# looking there"). A short causal median rejects those isolated spikes before
# they enter the One-Euro derivative term (which would otherwise amplify them).
# Window 3 = only ~1 frame of lag, so gaze stays responsive; bump to 5 for
# stronger rejection at the cost of a touch more lag.
_GAZE_MEDIAN_WINDOW = 3


class TimedMedian:
    """Causal running median over a fixed span of time rather than a fixed
    number of passes. The span is `samples` steps of NEXT_FILTER_STEP_S, so at
    lower pass rates it holds fewer samples (less lag), but never fewer than
    three: rejecting a one-frame spike needs one frame either side."""

    def __init__(self, samples: int, step_s: float = NEXT_FILTER_STEP_S, min_samples: int = 3):
        self.span_s = (samples - 0.5) * step_s
        self.min_samples = min(min_samples, samples)
        self._items = deque(maxlen=samples)

    def __call__(self, value: float, t: float) -> float:
        items = self._items
        items.append((t, value))
        while len(items) > self.min_samples and t - items[0][0] > self.span_s:
            items.popleft()
        n = len(items)
        if n == 1:
            return float(value)
        if n == 3:
            a, b, c = items[0][1], items[1][1], items[2][1]
            return float(max(min(a, b), min(max(a, b), c)))
        values = sorted(v for _, v in items)
        if n % 2:
            return float(values[n // 2])
        return float((values[n // 2 - 1] + values[n // 2]) / 2.0)


# Pupil dilation head (ETVR exports from 112926 on): a second ONNX output named
# "pupil" = [pupil_l, pupil_r], each 0 (constricted) .. 1 (dilated). The export
# stamps the scale as pupil_scale "pupil-over-iris-diameter;0=0.15;1=0.70".
# Models without the output report None and the app keeps its old dilation.
PUPIL_OUTPUT_NAME = "pupil"
# Pupil size changes over hundreds of milliseconds, far slower than gaze, so it
# gets its own fixed smoothing (the slider is tuned for gaze/lids): a median to
# drop single-frame spikes, then a One-Euro at ~1 Hz that speeds up a little on
# a real light response.
_PUPIL_MEDIAN_WINDOW = 9
_PUPIL_MIN_CUTOFF = 1.0
_PUPIL_BETA = 2.0
# Raw model eyelid below this: the lid covers too much of the pupil to read its
# size, so the last real value is held (a blink must not read as constriction).
PUPIL_LID_HOLD = 0.25


def pupil_output_index(session) -> int | None:
    """Index of the pupil output in *session*'s outputs, or None without one."""
    for i, output in enumerate(session.get_outputs()):
        if output.name == PUPIL_OUTPUT_NAME:
            return i
    return None


# Tower features (NEXT exports from Claude-Track): an output named "feat",
# float32 [B, 2, d] = each eye's input to the shared heads, left then right,
# zero for an absent eye; d is stamped as feat_dim. The user refinement
# (next_refinement) fits its ridge adapters on them.
FEAT_OUTPUT_NAME = "feat"


def feat_output_index(session) -> int | None:
    """Index of the feat output in *session*'s outputs, or None without one."""
    for i, output in enumerate(session.get_outputs()):
        if output.name == FEAT_OUTPUT_NAME:
            return i
    return None


def feat_dim(session) -> int | None:
    """Per-eye feature width d of the feat output, or None without one."""
    index = feat_output_index(session)
    if index is None:
        return None
    dim = session.get_outputs()[index].shape[-1]
    return int(dim) if isinstance(dim, int) else None


def output_feat(result, index) -> np.ndarray | None:
    """The first batch row of an ONNX result's output *index* (feat [2, d] or
    tap [2, C, H, W]) as float32, or None."""
    if index is None or index >= len(result):
        return None
    return np.asarray(result[index][0], dtype=np.float32)


# The tower's spatial map before its last 1x1 conv: an output named "tap",
# float32 [B, 2, C, H, W], left then right, zero for an absent eye. The session
# gaze refinement's spatial adapter reads it.
TAP_OUTPUT_NAME = "tap"


def tap_output_index(session) -> int | None:
    """Index of the tap output in *session*'s outputs, or None without one."""
    for i, output in enumerate(session.get_outputs()):
        if output.name == TAP_OUTPUT_NAME:
            return i
    return None


def tap_shape(session) -> tuple | None:
    """(C, H, W) of the tap output, or None without one (or a dynamic shape)."""
    index = tap_output_index(session)
    if index is None:
        return None
    dims = session.get_outputs()[index].shape[2:]
    return tuple(int(v) for v in dims) if len(dims) == 3 and all(isinstance(v, int) for v in dims) else None


class PupilFilter:
    """One eye's pupil dilation: median + One-Euro at fixed settings, holding
    the last value while the eye is unusable (black sentinel, closed lid)."""

    def __init__(self):
        self._median = TimedMedian(_PUPIL_MEDIAN_WINDOW)
        self._filter = None
        self.value: float | None = None

    def __call__(self, raw, usable: bool, now: float) -> float | None:
        if raw is None or not usable or not np.isfinite(raw):
            return self.value
        x = float(np.clip(raw, 0.0, 1.0))
        x = self._median(x, now)
        if self._filter is None:
            self._filter = OneEuroFilter(
                np.array([x], dtype=np.float32),
                min_cutoff=_PUPIL_MIN_CUTOFF,
                beta=_PUPIL_BETA,
                step_s=NEXT_FILTER_STEP_S,
            )
            self.value = x
        else:
            self.value = float(np.clip(self._filter(np.array([x], dtype=np.float32))[0], 0.0, 1.0))
        return self.value


# A NEXT model is picked by two settings: the headset (HMD) it was trained for
# and its size. The headset selects the matching NEXT export family.
HMD_TYPES = ("ETVR", "BSB", "PSVR")
# PSVR and Tobii share one model family (the PSVR model is trained on the
# Tobii dataset), so older TOBII selections resolve to PSVR.
HMD_ALIASES = {"TOBII": "PSVR", "PSVR/TOBII": "PSVR"}
DEFAULT_MODEL_VARIANT = "ETVR"
# Model sizes, lightest first (the GUI slider runs left -> right in this order).
# All are NEXT exports with the 12-output per-eye-gaze contract:
#   LITE   NEXT_<HMD>_<DATE>.fp16.onnx    NORMAL at half precision
#   NORMAL NEXT_<HMD>_<DATE>.onnx         MobileNetV3-Small, 1.46M (default)
#   LARGE  NEXT_LARGE_<HMD>_<DATE>.onnx   MobileNetV3-Large, 3.85M
#   XL     NEXT_XL_<HMD>_<DATE>.onnx      EfficientNet-B0, 5.17M (ETVR, BSB)
# <DATE> is the headset's entry in MODEL_DATES, the training run its shipped exports come from.
MODEL_DATES = {"ETVR": "121126", "BSB": "121026", "PSVR": "121026"}
MODEL_SIZES = ("LITE", "NORMAL", "LARGE", "XL")
DEFAULT_MODEL_SIZE = "NORMAL"
# Files tried per size, in order; the first one on disk wins. PSVR has no XL,
# so XL falls back to its Large model.
_SIZE_FILES = {
    "LITE": ("NEXT_{hmd}_{date}.fp16.onnx",),
    "NORMAL": (),
    "LARGE": ("NEXT_LARGE_{hmd}_{date}.onnx",),
    "XL": ("NEXT_XL_{hmd}_{date}.onnx", "NEXT_LARGE_{hmd}_{date}.onnx"),
}
# Every selectable "<HMD>[ <SIZE>]" variant string (NORMAL carries no suffix).
MODEL_VARIANTS = tuple(HMD_TYPES) + tuple(
    f"{hmd} {size}" for size in reversed(MODEL_SIZES) if size != DEFAULT_MODEL_SIZE for hmd in HMD_TYPES
)
# The exports emit gaze Y positive down; the app's convention is the opposite.
SHARED_GAZE_Y_SIGN = -1.0


def split_variant(variant: str) -> tuple:
    """(hmd, size) for a "<HMD>[ <SIZE>]" variant string. Aliases (TOBII)
    resolve to their headset; unknown parts fall back to the defaults."""
    parts = str(variant or DEFAULT_MODEL_VARIANT).upper().split()
    hmd = HMD_ALIASES.get(parts[0], parts[0]) if parts else DEFAULT_MODEL_VARIANT
    if hmd not in HMD_TYPES:
        hmd = DEFAULT_MODEL_VARIANT
    size = parts[1] if len(parts) > 1 and parts[1] in MODEL_SIZES else DEFAULT_MODEL_SIZE
    return hmd, size


def compose_variant(hmd: str, size: str = DEFAULT_MODEL_SIZE) -> str:
    """Inverse of split_variant: the canonical variant string for a pair."""
    hmd, size = split_variant(f"{hmd} {size}")
    return hmd if size == DEFAULT_MODEL_SIZE else f"{hmd} {size}"


def variant_from_settings(settings) -> str:
    """The NEXT variant selected by the headset + model size settings."""
    hmd, legacy_size = split_variant(getattr(settings, "gui_model_variant", DEFAULT_MODEL_VARIANT))
    size = str(getattr(settings, "gui_model_size", "") or legacy_size).upper()
    return compose_variant(hmd, size)


def model_file_for_variant(variant: str) -> str:
    """Map a variant name to its ONNX file path.

    Every headset and size is a NEXT export for one or two cameras.
    If a requested size isn't present on disk, fall back to the headset's
    NORMAL model so the selection still tracks."""
    hmd, size = split_variant(variant)
    date = MODEL_DATES[hmd]
    for name in _SIZE_FILES[size]:
        candidate = f"assets/models/{name.format(hmd=hmd, date=date)}"
        if os.path.exists(resource_path(candidate)):
            return candidate
    return f"assets/models/NEXT_{hmd}_{date}.onnx"


def calibration_model_name(model_path):
    """The name a user calibration is tied to: the model's file name, or None
    without a file. LITE is NORMAL at half precision and reads the same, so
    the two share one name."""
    if not isinstance(model_path, str) or not model_path:
        return None
    return os.path.basename(model_path).replace(".fp16", "")


# ImageNet normalization constants (CHW channel order after BGR->RGB)
_MEAN = np.array([0.485, 0.456, 0.406], dtype=np.float32).reshape(3, 1, 1)
_STD = np.array([0.229, 0.224, 0.225], dtype=np.float32).reshape(3, 1, 1)
_MONO_FILTER_MUL = np.array([1.0, 10.0, 5.0, 0.1, 0.1], dtype=np.float32)


class NEXT_cls:
    """End-to-end eye tracker wrapping the ONNX-exported MobileNetV3-Small model.

    Input:  raw BGR frame at any resolution.
    Output: (gaze_x, gaze_y, eyebrow, eyelid, squeeze)
      - gaze_x / gaze_y : tanh range [-1, 1]
      - eyebrow / eyelid / squeeze : sigmoid range [0, 1]
    """

    def __init__(self, variant: str = DEFAULT_MODEL_VARIANT, use_gpu: bool = False, eye_id=EyeId.LEFT):
        self.variant = variant
        self.model_path = model_file_for_variant(variant)
        self.use_gpu = bool(use_gpu)
        self.eye_id = eye_id
        onnxruntime.disable_telemetry_events()
        options = onnxruntime.SessionOptions()
        options.inter_op_num_threads = 1
        options.intra_op_num_threads = 1
        options.execution_mode = onnxruntime.ExecutionMode.ORT_SEQUENTIAL
        options.graph_optimization_level = onnxruntime.GraphOptimizationLevel.ORT_ENABLE_ALL
        options.enable_mem_pattern = False

        ort_session, self.uses_directml = create_inference_session(
            resource_path(self.model_path),
            options,
            use_gpu=self.use_gpu,
            component=f"NEXT {variant}",
            logger=logger,
        )

        self.ort_session = ort_session
        model_input = ort_session.get_inputs()[0]
        self.input_name = model_input.name
        # fp16 ("Lite") models exported with half-precision I/O need a float16 feed;
        # builds that keep float32 I/O (casting internally) need float32. Match the
        # session's declared input type so either export works without special-casing.
        self.input_dtype = np.float16 if "float16" in model_input.type else np.float32

        # Input resolution comes from the graph, not a hardcoded constant: newer
        # NEXT exports run at 192px; legacy models can use other sizes.
        self.input_size = int(model_input.shape[-1])

        # Preprocessing contract comes from the metadata stamped at export. Newer
        # exports bake /255 + ImageNet normalization into the graph and take raw
        # 0..255 RGB; legacy exports (no metadata) expect normalized input, so we
        # apply /255 + normalization here to match. Getting this wrong double- or
        # un-normalizes the input and produces garbage predictions.
        meta = ort_session.get_modelmeta().custom_metadata_map
        self.raw_input = meta.get("preprocess") == "rgb-raw-0-255"
        # Normally Hybrid uses the shared coordinator. This per-eye fallback
        # must also honor the Hybrid contract if a shared session is unavailable.
        self.hybrid = meta.get("hybrid") == "per-eye-gaze"
        self.gaze_space = meta.get("gaze_space", "norm")
        # Pupil dilation head (see PUPIL_OUTPUT_NAME); only a Hybrid export
        # says which slot is this eye's.
        self._pupil_index = pupil_output_index(ort_session) if self.hybrid else None
        self._pupil_filter = PupilFilter()
        self.last_pupil = None
        self._feat_index = feat_output_index(ort_session)
        self.last_feat = None
        self._tap_index = tap_output_index(ort_session)
        self.last_tap = None

        # Temporal exports stack T frames channel-wise (oldest -> newest,
        # `frame_stride` camera frames apart) and declare it in the metadata.
        # Single-frame models have no such keys and skip the history buffer
        # entirely, so this is fully backward compatible.
        self.temporal_frames = int(meta.get("temporal_frames", 1))
        self.frame_stride = int(meta.get("frame_stride", 2))
        self._frame_history = deque(maxlen=(self.temporal_frames - 1) * self.frame_stride + 1)

        # Initialize with dummy arrays; updated dynamically in run()
        self.one_euro_filter = OneEuroFilter(
            np.zeros(5, dtype=np.float32),
            min_cutoff=1.0,
            beta=0.0,
            step_s=NEXT_FILTER_STEP_S,
        )

        # Recent raw eyebrow values for the running-median jitter reject (see run()).
        self._brow_window = TimedMedian(_BROW_MEDIAN_WINDOW)
        # Recent raw gaze values for the same spike reject on x / y (see run()).
        self._gaze_x_window = TimedMedian(_GAZE_MEDIAN_WINDOW)
        self._gaze_y_window = TimedMedian(_GAZE_MEDIAN_WINDOW)

    def _black_frame(self, img):
        black = getattr(self, "_black", None)
        if black is None or black.shape != img.shape or black.dtype != img.dtype:
            black = np.zeros_like(img)
            if not self.raw_input:
                black = ((black - _MEAN) / _STD).astype(img.dtype, copy=False)
            self._black = black
        return black

    def reset_history(self):
        """Drop the temporal frame stack. Called when this model takes over
        again after the stereo model has been driving (see eye_processor's
        mono/stereo switch): without it the first stacks would splice frames
        from before the handover into the current motion history."""
        self._frame_history.clear()

    def run(self, bgr_frame: np.ndarray, base_cutoff: float = 0.0004, base_beta: float = 0.9):
        # Update filter parameters based on smoothing slider base values
        # Array order: [eyebrow, eyelid, squeeze, gaze_x, gaze_y]

        # User requested:
        # - Eyebrows filtered the most (lowest cutoff/beta)
        # - Gaze & Squeeze next
        # - Eyelids the least (highest cutoff/beta)

        # We apply multipliers to the base slider values to achieve this ordering.
        self.one_euro_filter.min_cutoff[:] = base_cutoff * _MONO_FILTER_MUL
        self.one_euro_filter.beta[:] = base_beta * _MONO_FILTER_MUL

        """Return (gaze_x, gaze_y, eyebrow, eyelid, squeeze) for *bgr_frame*."""
        img = cv2.resize(bgr_frame, (self.input_size, self.input_size), interpolation=cv2.INTER_AREA)
        # Raw 0..255 RGB, HWC -> CHW.
        img = cv2.cvtColor(img, cv2.COLOR_BGR2RGB).astype(np.float32)
        img = img.transpose(2, 0, 1)
        # Legacy exports expect /255 + ImageNet normalization here; newer exports
        # bake it into the graph and take raw 0..255 (see self.raw_input).
        if not self.raw_input:
            img = (img / 255.0 - _MEAN) / _STD
        if getattr(self, "hybrid", False):
            black = self._black_frame(img)
            img = np.concatenate((img, black) if self.eye_id == EyeId.LEFT else (black, img), axis=0)
        if self.temporal_frames > 1:
            # Channel-stack the history oldest -> newest at frame_stride
            # spacing; while the buffer is still filling (first few frames
            # after start) pad with the oldest frame available.
            self._frame_history.append(img)
            h = self._frame_history
            img = np.concatenate(
                [
                    h[max(0, len(h) - 1 - (self.temporal_frames - 1 - k) * self.frame_stride)]
                    for k in range(self.temporal_frames)
                ],
                axis=0,
            )
        img = img[np.newaxis]  # NCHW batch dim
        # Cast to the model's input dtype (no-op for float32 I/O; fp16 for Lite builds
        # that take half-precision input). Output is coerced back to float32 below.
        img = img.astype(self.input_dtype, copy=False)

        if self.uses_directml:
            with DML_INFERENCE_LOCK:
                result = self.ort_session.run(None, {self.input_name: img})
        else:
            result = self.ort_session.run(None, {self.input_name: img})
        raw = result[0][0].astype(np.float32)
        self.last_feat = output_feat(result, getattr(self, "_feat_index", None))
        self.last_tap = output_feat(result, getattr(self, "_tap_index", None))
        if getattr(self, "hybrid", False):
            base = 0 if self.eye_id == EyeId.LEFT else 3
            # Same gaze-Y convention as the shared Hybrid/stereo runner.
            raw = np.concatenate((raw[base : base + 3], [raw[6], raw[7] * SHARED_GAZE_Y_SIGN]))
        pupil_index = getattr(self, "_pupil_index", None)
        if pupil_index is not None and pupil_index < len(result):
            pupil_raw = float(result[pupil_index][0][0 if self.eye_id == EyeId.LEFT else 1])
            self.last_pupil = self._pupil_filter(pupil_raw, float(raw[1]) >= PUPIL_LID_HOLD, time.perf_counter())

        # Gaze straight from the model, before any filtering: foveated
        # rendering wants it unsmoothed (see EyeInfo.dfr_x).
        self.last_raw_gaze = (float(raw[3]), float(raw[4]))

        # Reject super-fast jitter with a running median before smoothing, so
        # single-frame spikes never enter the One-Euro's derivative term (which
        # would amplify them). Applied to the eyebrow and both gaze channels;
        # eyelid/squeeze are untouched. Gaze uses a shorter window to stay
        # responsive (see _GAZE_MEDIAN_WINDOW). Array order: [eyebrow, eyelid,
        # squeeze, gaze_x, gaze_y].
        now = time.perf_counter()
        raw[0] = self._brow_window(float(raw[0]), now)
        raw[3] = self._gaze_x_window(float(raw[3]), now)
        raw[4] = self._gaze_y_window(float(raw[4]), now)

        out = self.one_euro_filter(raw)

        return float(out[3]), float(out[4]), float(out[0]), float(out[1]), float(out[2])
        #       gaze_x         gaze_y         eyebrow        eyelid         squeeze


class External_Run_NEXT:
    def __init__(self, variant: str = DEFAULT_MODEL_VARIANT, use_gpu: bool = False, eye_id=EyeId.LEFT):
        self.variant = variant
        self.use_gpu = bool(use_gpu)
        self.algo = NEXT_cls(variant, self.use_gpu, eye_id)

    def run(self, bgr_frame: np.ndarray, base_cutoff: float = 0.0004, base_beta: float = 0.9):
        """Run End2End inference on a raw BGR frame.

        Returns (gaze_x, gaze_y, eyebrow, eyelid, squeeze).
        """
        return self.algo.run(bgr_frame, base_cutoff, base_beta)

    @property
    def raw_gaze(self):
        """(gaze_x, gaze_y) of the last run() before median and One-Euro filtering, or None."""
        return getattr(self.algo, "last_raw_gaze", None)

    @property
    def gaze_space(self):
        return getattr(self.algo, "gaze_space", "norm")

    @property
    def pupil(self):
        """Filtered pupil dilation (0 constricted .. 1 dilated) of the last
        run(), or None when the model has no pupil output."""
        return getattr(self.algo, "last_pupil", None)

    @property
    def feat(self):
        """[2, d] tower features of the last run() (see FEAT_OUTPUT_NAME), or None."""
        return getattr(self.algo, "last_feat", None)

    @property
    def tap(self):
        """[2, C, H, W] spatial map of the last run() (see TAP_OUTPUT_NAME), or None."""
        return getattr(self.algo, "last_tap", None)

    def reset_history(self):
        """Drop the temporal frame stack (see NEXT_cls.reset_history)."""
        self.algo.reset_history()
