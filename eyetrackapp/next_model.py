# Copyright (c) 2026 EyeTrackVR <3
# LICENSE: Babble Software Distribution License 1.0

import os
import logging
import ntpath
import time
from collections import deque
import numpy as np
import cv2
import onnxruntime
from eye import EyeId
from next_smooth import Snap
from one_euro_filter import OneEuroFilter
from utils.misc_utils import resource_path
from utils.onnx_runtime import DML_INFERENCE_LOCK, create_inference_session

logger = logging.getLogger(__name__)

os.environ["OMP_NUM_THREADS"] = "1"

NEXT_FILTER_STEP_S = 1.0 / 120.0

_BROW_MEDIAN_WINDOW = 5

_GAZE_MEDIAN_WINDOW = 3


class TimedMedian:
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


PUPIL_OUTPUT_NAME = "pupil"
_PUPIL_MEDIAN_WINDOW = 9
_PUPIL_MIN_CUTOFF = 1.0
_PUPIL_BETA = 2.0
PUPIL_LID_HOLD = 0.25


def pupil_output_index(session) -> int | None:
    for i, output in enumerate(session.get_outputs()):
        if output.name == PUPIL_OUTPUT_NAME:
            return i
    return None


SQUINT_OUTPUT_NAME = "squint"


def squint_output_index(session) -> int | None:
    for i, output in enumerate(session.get_outputs()):
        if output.name == SQUINT_OUTPUT_NAME:
            return i
    return None


class SquintFilter:
    def __init__(self):
        self._snap = Snap(0.07, 0.04, 0.14)
        self._t: float | None = None
        self.value: float | None = None

    def __call__(self, raw, usable: bool, now: float) -> float | None:
        if raw is None or not usable or not np.isfinite(raw):
            return self.value
        x = float(np.clip(raw, 0.0, 1.0))
        dt = NEXT_FILTER_STEP_S if self._t is None else min(max(now - self._t, 1e-4), 0.25)
        self._t = now
        self.value = float(np.clip(self._snap(now, [x], dt)[0], 0.0, 1.0))
        return self.value


FEAT_OUTPUT_NAME = "feat"


def feat_output_index(session) -> int | None:
    for i, output in enumerate(session.get_outputs()):
        if output.name == FEAT_OUTPUT_NAME:
            return i
    return None


def feat_dim(session) -> int | None:
    index = feat_output_index(session)
    if index is None:
        return None
    dim = session.get_outputs()[index].shape[-1]
    return int(dim) if isinstance(dim, int) else None


def output_feat(result, index) -> np.ndarray | None:
    if index is None or index >= len(result):
        return None
    return np.asarray(result[index][0], dtype=np.float32)


TAP_OUTPUT_NAME = "tap"


def tap_output_index(session) -> int | None:
    for i, output in enumerate(session.get_outputs()):
        if output.name == TAP_OUTPUT_NAME:
            return i
    return None


def tap_shape(session) -> tuple | None:
    index = tap_output_index(session)
    if index is None:
        return None
    dims = session.get_outputs()[index].shape[2:]
    return tuple(int(v) for v in dims) if len(dims) == 3 and all(isinstance(v, int) for v in dims) else None


class PupilFilter:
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


HMD_TYPES = ("ETVR", "BSB", "PSVR")
HMD_ALIASES = {"TOBII": "PSVR", "PSVR/TOBII": "PSVR"}
DEFAULT_MODEL_VARIANT = "ETVR"
MODEL_DATES = {"ETVR": "122926", "BSB": "122926", "PSVR": "122926"}
# Eye rotation (yaw, up, down degrees) the models were trained to call +-1. Not the output limits in config.py
MODEL_GAZE_RANGE_DEG = {"ETVR": (36.0, 20.0, 40.0), "BSB": (30.5, 20.0, 40.0), "PSVR": (35.6, 20.0, 40.0)}
MODEL_SIZES = ("LITE", "NORMAL", "LARGE", "XL")
DEFAULT_MODEL_SIZE = "NORMAL"
_SIZE_FILES = {
    "LITE": ("NEXT_LITE_{hmd}_{date}.onnx", "NEXT_{hmd}_{date}.fp16.onnx"),
    "NORMAL": (),
    "LARGE": ("NEXT_LARGE_{hmd}_{date}.onnx",),
    "XL": ("NEXT_XL_{hmd}_{date}.onnx", "NEXT_LARGE_{hmd}_{date}.onnx"),
}
MODEL_VARIANTS = tuple(HMD_TYPES) + tuple(
    f"{hmd} {size}" for size in reversed(MODEL_SIZES) if size != DEFAULT_MODEL_SIZE for hmd in HMD_TYPES
)
SHARED_GAZE_Y_SIGN = -1.0


def split_variant(variant: str) -> tuple:
    parts = str(variant or DEFAULT_MODEL_VARIANT).upper().split()
    hmd = HMD_ALIASES.get(parts[0], parts[0]) if parts else DEFAULT_MODEL_VARIANT
    if hmd not in HMD_TYPES:
        hmd = DEFAULT_MODEL_VARIANT
    size = parts[1] if len(parts) > 1 and parts[1] in MODEL_SIZES else DEFAULT_MODEL_SIZE
    return hmd, size


def compose_variant(hmd: str, size: str = DEFAULT_MODEL_SIZE) -> str:
    hmd, size = split_variant(f"{hmd} {size}")
    return hmd if size == DEFAULT_MODEL_SIZE else f"{hmd} {size}"


def variant_from_settings(settings) -> str:
    hmd, legacy_size = split_variant(getattr(settings, "gui_model_variant", DEFAULT_MODEL_VARIANT))
    size = str(getattr(settings, "gui_model_size", "") or legacy_size).upper()
    return compose_variant(hmd, size)


def model_gaze_range_deg(settings) -> tuple:
    hmd, _ = split_variant(getattr(settings, "gui_model_variant", DEFAULT_MODEL_VARIANT))
    return MODEL_GAZE_RANGE_DEG[hmd]


def model_file_for_variant(variant: str) -> str:
    hmd, size = split_variant(variant)
    date = MODEL_DATES[hmd]
    for name in _SIZE_FILES[size]:
        candidate = f"assets/models/{name.format(hmd=hmd, date=date)}"
        if os.path.exists(resource_path(candidate)):
            return candidate
    return f"assets/models/NEXT_{hmd}_{date}.onnx"


def calibration_model_name(model_path):
    if not isinstance(model_path, str) or not model_path:
        return None
    # ntpath splits on both / and \, so the name is the same on every system
    return ntpath.basename(model_path).replace(".fp16", "")


_MEAN = np.array([0.485, 0.456, 0.406], dtype=np.float32).reshape(3, 1, 1)
_STD = np.array([0.229, 0.224, 0.225], dtype=np.float32).reshape(3, 1, 1)
_MONO_FILTER_MUL = np.array([1.0, 10.0, 5.0, 0.1, 0.1], dtype=np.float32)


class NEXT_cls:
    def __init__(self, variant: str = DEFAULT_MODEL_VARIANT, use_gpu: bool = False, eye_id=EyeId.LEFT):
        self.variant = variant
        self.model_path = model_file_for_variant(variant)
        self.use_gpu = bool(use_gpu)
        self.eye_id = eye_id
        onnxruntime.disable_telemetry_events()
        options = onnxruntime.SessionOptions()
        options.inter_op_num_threads = 1
        options.intra_op_num_threads = 2
        options.execution_mode = onnxruntime.ExecutionMode.ORT_SEQUENTIAL
        options.graph_optimization_level = onnxruntime.GraphOptimizationLevel.ORT_ENABLE_ALL
        options.enable_mem_pattern = not self.use_gpu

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
        self.input_dtype = np.float16 if "float16" in model_input.type else np.float32

        self.input_size = int(model_input.shape[-1])

        meta = ort_session.get_modelmeta().custom_metadata_map
        self.raw_input = meta.get("preprocess") == "rgb-raw-0-255"
        self.hybrid = meta.get("hybrid") == "per-eye-gaze"
        self.gaze_space = meta.get("gaze_space", "norm")
        self._pupil_index = pupil_output_index(ort_session) if self.hybrid else None
        self._pupil_filter = PupilFilter()
        self.last_pupil = None
        self._squint_index = squint_output_index(ort_session) if self.hybrid else None
        self._squint_filter = SquintFilter()
        self.last_squint = None
        self._feat_index = feat_output_index(ort_session)
        self.last_feat = None
        self._tap_index = tap_output_index(ort_session)
        self.last_tap = None

        self.temporal_frames = int(meta.get("temporal_frames", 1))
        self.frame_stride = int(meta.get("frame_stride", 2))
        self._frame_history = deque(maxlen=(self.temporal_frames - 1) * self.frame_stride + 1)

        self.one_euro_filter = OneEuroFilter(
            np.zeros(5, dtype=np.float32),
            min_cutoff=1.0,
            beta=0.0,
            step_s=NEXT_FILTER_STEP_S,
        )

        self._brow_window = TimedMedian(_BROW_MEDIAN_WINDOW)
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
        self._frame_history.clear()

    def run(self, bgr_frame: np.ndarray, base_cutoff: float = 0.0004, base_beta: float = 0.9):
        self.one_euro_filter.min_cutoff[:] = base_cutoff * _MONO_FILTER_MUL
        self.one_euro_filter.beta[:] = base_beta * _MONO_FILTER_MUL

        img = cv2.resize(bgr_frame, (self.input_size, self.input_size), interpolation=cv2.INTER_AREA)
        img = cv2.cvtColor(img, cv2.COLOR_BGR2RGB).astype(np.float32)
        img = img.transpose(2, 0, 1)
        if not self.raw_input:
            img = (img / 255.0 - _MEAN) / _STD
        if getattr(self, "hybrid", False):
            black = self._black_frame(img)
            img = np.concatenate((img, black) if self.eye_id == EyeId.LEFT else (black, img), axis=0)
        if self.temporal_frames > 1:
            self._frame_history.append(img)
            h = self._frame_history
            img = np.concatenate(
                [
                    h[max(0, len(h) - 1 - (self.temporal_frames - 1 - k) * self.frame_stride)]
                    for k in range(self.temporal_frames)
                ],
                axis=0,
            )
        img = img[np.newaxis]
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
            raw = np.concatenate((raw[base : base + 3], [raw[6], raw[7] * SHARED_GAZE_Y_SIGN]))
        now = time.perf_counter()
        pupil_index = getattr(self, "_pupil_index", None)
        if pupil_index is not None and pupil_index < len(result):
            pupil_raw = float(result[pupil_index][0][0 if self.eye_id == EyeId.LEFT else 1])
            self.last_pupil = self._pupil_filter(pupil_raw, float(raw[1]) >= PUPIL_LID_HOLD, now)
        squint_index = getattr(self, "_squint_index", None)
        if squint_index is not None and squint_index < len(result):
            squint_raw = float(result[squint_index][0][0 if self.eye_id == EyeId.LEFT else 1])
            self.last_squint = self._squint_filter(squint_raw, True, now)

        self.last_raw_gaze = (float(raw[3]), float(raw[4]))

        raw[0] = self._brow_window(float(raw[0]), now)
        raw[3] = self._gaze_x_window(float(raw[3]), now)
        raw[4] = self._gaze_y_window(float(raw[4]), now)

        out = self.one_euro_filter(raw)

        return float(out[3]), float(out[4]), float(out[0]), float(out[1]), float(out[2])


class External_Run_NEXT:
    def __init__(self, variant: str = DEFAULT_MODEL_VARIANT, use_gpu: bool = False, eye_id=EyeId.LEFT):
        self.variant = variant
        self.use_gpu = bool(use_gpu)
        self.algo = NEXT_cls(variant, self.use_gpu, eye_id)

    def run(self, bgr_frame: np.ndarray, base_cutoff: float = 0.0004, base_beta: float = 0.9):
        return self.algo.run(bgr_frame, base_cutoff, base_beta)

    @property
    def raw_gaze(self):
        return getattr(self.algo, "last_raw_gaze", None)

    @property
    def gaze_space(self):
        return getattr(self.algo, "gaze_space", "norm")

    @property
    def pupil(self):
        return getattr(self.algo, "last_pupil", None)

    @property
    def squint(self):
        return getattr(self.algo, "last_squint", None)

    @property
    def feat(self):
        return getattr(self.algo, "last_feat", None)

    @property
    def tap(self):
        return getattr(self.algo, "last_tap", None)

    def reset_history(self):
        self.algo.reset_history()
