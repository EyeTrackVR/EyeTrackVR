# Copyright (c) 2026 EyeTrackVR <3
# LICENSE: Babble Software Distribution License 1.0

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
from next_model import (
    NEXT_FILTER_STEP_S,
    PUPIL_LID_HOLD,
    SHARED_GAZE_Y_SIGN,
    PupilFilter,
    SquintFilter,
    TimedMedian,
    calibration_model_name,
    feat_dim,
    feat_output_index,
    output_feat,
    pupil_output_index,
    squint_output_index,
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

_BROW_MEDIAN_WINDOW = 5
_GAZE_MEDIAN_WINDOW = 3

_FILTER_MUL = np.array([1.0, 10.0, 5.0, 1.0, 10.0, 5.0, 0.1, 0.1], dtype=np.float32)
_EYE_GAZE_FILTER_MUL = np.full(4, _FILTER_MUL[6], dtype=np.float32)

_DFR_CUTOFF, _DFR_BETA = 0.009486, 2.2875
_DEFAULT_CUTOFF = 0.003162


GAZE_SPACE_TAN = "tan"
_TAN_GAZE_UNIT = 0.5774


def _smoother_scale(base_cutoff: float) -> float:
    if not base_cutoff > 0:
        return 1.0
    return float(np.clip((_DEFAULT_CUTOFF / base_cutoff) ** 0.3, 0.2, 5.0))


_MEAN = np.array([0.485, 0.456, 0.406], dtype=np.float32).reshape(3, 1, 1)
_STD = np.array([0.229, 0.224, 0.225], dtype=np.float32).reshape(3, 1, 1)

_SYNC_WINDOW_S = 0.060
_STALE_AFTER_S = 0.25
_STABLE_MOTION = 0.012
_MOTION_SIZE = 48
_PEER_ACTIVE_S = 1.0
_PAIR_WAIT_S = 0.008

_OTHER_EYE = {EyeId.LEFT: EyeId.RIGHT, EyeId.RIGHT: EyeId.LEFT}


def stereo_model_file(variant: str):
    hybrid = model_file_for_variant(variant)
    return hybrid if os.path.exists(resource_path(hybrid)) else None


class _Frame:
    __slots__ = ("ts", "bgr", "chw", "thumb", "motion")

    def __init__(self, ts: float, bgr: np.ndarray):
        self.ts = float(ts)
        self.bgr = bgr
        self.chw = None
        self.thumb = None
        self.motion = None


class NEXT_Stereo_cls:
    def __init__(self, model_path: str, use_gpu: bool = False):
        self.model_path = model_path
        self.use_gpu = bool(use_gpu)
        onnxruntime.disable_telemetry_events()
        options = onnxruntime.SessionOptions()
        options.inter_op_num_threads = 1
        options.intra_op_num_threads = 2
        options.execution_mode = onnxruntime.ExecutionMode.ORT_SEQUENTIAL
        options.graph_optimization_level = onnxruntime.GraphOptimizationLevel.ORT_ENABLE_ALL
        options.enable_mem_pattern = not self.use_gpu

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
        self.input_dtype = np.float16 if "float16" in model_input.type else np.float32
        self.input_size = int(model_input.shape[-1])

        meta = ort_session.get_modelmeta().custom_metadata_map
        self.raw_input = meta.get("preprocess") == "rgb-raw-0-255"
        self.temporal_frames = max(1, int(meta.get("temporal_frames", 1)))
        self.frame_stride = max(1, int(meta.get("frame_stride", 2)))
        output_size = ort_session.get_outputs()[0].shape[-1]
        if model_input.shape[1] != 6 * self.temporal_frames or output_size not in (8, 12):
            raise ValueError("NEXT shared model requires 6*T input channels and 8 or 12 outputs")
        self.supports_single_eye = meta.get("hybrid") == "per-eye-gaze" and output_size == 12
        self.pupil_index = pupil_output_index(ort_session)
        self.squint_index = squint_output_index(ort_session)
        self.feat_index = feat_output_index(ort_session)
        self.feat_dim = feat_dim(ort_session)
        self.tap_index = tap_output_index(ort_session)
        self.tap_shape = tap_shape(ort_session)
        self._output_names = [o.name for o in ort_session.get_outputs()]
        self.gaze_space = meta.get("gaze_space", "norm")
        self.gaze_act = meta.get("gaze_act") or (
            "linear" if self.gaze_space == "norm" and self.supports_single_eye else "tanh"
        )
        self.gaze_y_sign = SHARED_GAZE_Y_SIGN

        black = np.zeros((3, self.input_size, self.input_size), dtype=np.float32)
        self.black = (black if self.raw_input else ((black - _MEAN) / _STD)).astype(self.input_dtype)
        self._input_buf = None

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
        self._last_expr = {EyeId.LEFT: None, EyeId.RIGHT: None}
        self.init_eye_gaze_state()

    def init_eye_gaze_state(self) -> None:
        self.eye_gaze_filter = OneEuroFilter(
            np.zeros(4, dtype=np.float32),
            min_cutoff=1.0,
            beta=0.0,
            step_s=NEXT_FILTER_STEP_S,
        )
        self.eye_gaze_filter.min_cutoff[:] = _DFR_CUTOFF * _EYE_GAZE_FILTER_MUL
        self.eye_gaze_filter.beta[:] = _DFR_BETA * _EYE_GAZE_FILTER_MUL
        self._eye_gaze_windows = [TimedMedian(_GAZE_MEDIAN_WINDOW) for _ in range(4)]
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
        self._squint_filters = {EyeId.LEFT: SquintFilter(), EyeId.RIGHT: SquintFilter()}
        self.last_raw_squint = None
        self.last_squint = None
        self._brow_open_hist = (deque(maxlen=4), deque(maxlen=4))
        self._brow_hold_val = [None, None]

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
        if frame.chw is None:
            bgr = frame.bgr
            dtype = getattr(self, "input_dtype", np.float32)
            # Fast 1-channel path for grayscale IR frames (avoids 3x resize + BGR2RGB traffic).
            is_gray = bgr.ndim == 2 or (bgr.ndim == 3 and bgr.shape[2] == 1)
            if not is_gray and bgr.ndim == 3 and bgr.shape[2] == 3:
                if (
                    bgr[0, 0, 0] == bgr[0, 0, 1]
                    and bgr[0, 0, 0] == bgr[0, 0, 2]
                    and np.array_equal(bgr[:, :, 0], bgr[:, :, 1])
                    and np.array_equal(bgr[:, :, 0], bgr[:, :, 2])
                ):
                    is_gray = True
            if is_gray:
                g = bgr if bgr.ndim == 2 else bgr[:, :, 0]
                g = cv2.resize(g, (self.input_size, self.input_size), interpolation=cv2.INTER_AREA)
                if self.raw_input:
                    g = g.astype(dtype, copy=False)
                else:
                    g = ((g.astype(np.float32) / 255.0 - _MEAN) / _STD).astype(dtype, copy=False)
                img = np.broadcast_to(g[np.newaxis, :, :], (3, self.input_size, self.input_size)).copy()
            else:
                img = cv2.resize(
                    bgr,
                    (self.input_size, self.input_size),
                    interpolation=cv2.INTER_AREA,
                )
                img = cv2.cvtColor(img, cv2.COLOR_BGR2RGB).transpose(2, 0, 1)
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
        if frame.thumb is None:
            small = cv2.resize(frame.bgr, (_MOTION_SIZE, _MOTION_SIZE), interpolation=cv2.INTER_AREA)
            frame.thumb = cv2.cvtColor(small, cv2.COLOR_BGR2GRAY).astype(np.float32)
        return frame.thumb

    def forward(self, x: np.ndarray) -> np.ndarray:
        x = x.astype(self.input_dtype, copy=False)
        refinement = getattr(self, "refinement", None)
        out_names = getattr(self, "_output_names", None)
        pupil_idx = getattr(self, "pupil_index", None)
        squint_idx = getattr(self, "squint_index", None)
        feat_idx = getattr(self, "feat_index", None)
        tap_idx = getattr(self, "tap_index", None)
        fetch = None
        if refinement is not None and out_names:
            fetch = [out_names[0]]
            if pupil_idx is not None and pupil_idx < len(out_names):
                fetch.append(out_names[pupil_idx])
            if squint_idx is not None and squint_idx < len(out_names):
                fetch.append(out_names[squint_idx])
            if feat_idx is not None and feat_idx < len(out_names) and refinement.needs_feat:
                fetch.append(out_names[feat_idx])
            if tap_idx is not None and tap_idx < len(out_names) and refinement.needs_tap:
                fetch.append(out_names[tap_idx])
        if self.uses_directml:
            with DML_INFERENCE_LOCK:
                result = self.ort_session.run(fetch, {self.input_name: x})
        else:
            result = self.ort_session.run(fetch, {self.input_name: x})
        if fetch is None:
            self.last_raw_pupil = (
                result[pupil_idx][0].astype(np.float32) if pupil_idx is not None and pupil_idx < len(result) else None
            )
            self.last_raw_squint = (
                result[squint_idx][0].astype(np.float32) if squint_idx is not None and squint_idx < len(result) else None
            )
            self.last_raw_feat = output_feat(result, feat_idx)
            self.last_raw_tap = output_feat(result, tap_idx)
            return result[0][0].astype(np.float32)
        by_name = dict(zip(fetch, result))
        self.last_raw_pupil = (
            by_name[out_names[pupil_idx]][0].astype(np.float32)
            if pupil_idx is not None and out_names[pupil_idx] in by_name
            else None
        )
        self.last_raw_squint = (
            by_name[out_names[squint_idx]][0].astype(np.float32)
            if squint_idx is not None and out_names[squint_idx] in by_name
            else None
        )
        raw_feat = by_name.get(out_names[feat_idx]) if feat_idx is not None else None
        raw_tap = by_name.get(out_names[tap_idx]) if tap_idx is not None else None
        self.last_raw_feat = None if raw_feat is None else np.asarray(raw_feat[0], dtype=np.float32)
        self.last_raw_tap = None if raw_tap is None else np.asarray(raw_tap[0], dtype=np.float32)
        return result[0][0].astype(np.float32)

    def postprocess(self, raw: np.ndarray, valid: dict, base_cutoff: float, base_beta: float) -> np.ndarray:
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
        eye_raw = raw[8:12].astype(np.float32) if raw.shape[0] >= 12 else None
        raw = raw[:8].copy()
        self.one_euro_filter.min_cutoff[:] = base_cutoff * _FILTER_MUL
        self.one_euro_filter.beta[:] = base_beta * _FILTER_MUL
        self.one_euro_filter.min_cutoff[6:8] = _DFR_CUTOFF * _FILTER_MUL[6:8]
        self.one_euro_filter.beta[6:8] = _DFR_BETA * _FILTER_MUL[6:8]
        self._set_smoother_scale(_smoother_scale(base_cutoff))

        raw[7] *= self.gaze_y_sign
        self.last_raw_gaze = (float(raw[6]), float(raw[7]))

        now = time.perf_counter()
        self._filter_pupil(raw, valid, now)
        self._filter_squint(valid, now)
        for eye, base in ((EyeId.LEFT, 0), (EyeId.RIGHT, 3)):
            if valid.get(eye, True):
                self._last_expr[eye] = raw[base : base + 3].copy()
            elif self._last_expr[eye] is not None:
                raw[base : base + 3] = self._last_expr[eye]

        model_gaze = raw[6:8].copy()
        valid_l, valid_r = valid.get(EyeId.LEFT, True), valid.get(EyeId.RIGHT, True)
        if eye_raw is not None:
            eye_raw[1] *= self.gaze_y_sign
            eye_raw[3] *= self.gaze_y_sign
        vec = np.zeros(12, dtype=np.float64)
        vec[:6] = raw[:6]
        vec[6:8] = model_gaze
        vec[8:12] = eye_raw if eye_raw is not None else np.tile(model_gaze, 2)
        smoothed_gaze = self._gaze_smoother(now, vec, valid_l, valid_r, gaze_only=True)[6:8]
        self._hold_brow_during_blink(raw, (valid_l, valid_r), self._gaze_smoother.trust, now)

        raw[0] = self._brow_l_window(float(raw[0]), now)
        raw[3] = self._brow_r_window(float(raw[3]), now)
        raw[6] = self._gaze_x_window(float(raw[6]), now)
        raw[7] = self._gaze_y_window(float(raw[7]), now)

        out = self.one_euro_filter(raw).astype(np.float32)
        self.last_dfr_gaze = (float(out[6]), float(out[7]))
        out[6:8] = smoothed_gaze
        if eye_raw is not None:
            self._filter_eye_gaze(eye_raw, valid, float(raw[1]), float(raw[4]), now)
        return out

    def _hold_brow_during_blink(self, raw, valid_pair, trust_pair, now) -> None:
        # Hold pre-blink brow across rapid blink closures (<0.55s) so upper-lid drop
        # cannot cause downward eyebrow jitter; release on prolonged intentional eye closure.
        hist = getattr(self, "_brow_open_hist", None)
        hold = getattr(self, "_brow_hold_val", None)
        if hist is None or hold is None:
            return
        gates = getattr(self._gaze_smoother, "gate", (None, None))
        for e, brow_i in ((0, 0), (1, 3)):
            if not valid_pair[e]:
                continue
            if trust_pair[e] > 0.0:
                hold[e] = None
                hist[e].append((now, float(raw[brow_i])))
                continue
            gate = gates[e] if e < len(gates) else None
            held_s = 0.0 if (gate is None or gate.t_held is None) else (now - gate.t_held)
            if held_s > 0.55:
                hold[e] = None
                continue
            if hold[e] is None and hist[e]:
                chosen = hist[e][0][1]
                for ts, val in reversed(hist[e]):
                    if 0.015 <= now - ts <= 0.05:
                        chosen = val
                        break
                else:
                    chosen = hist[e][-1][1]
                hold[e] = chosen
            if hold[e] is not None:
                raw[brow_i] = hold[e]

    def _filter_pupil(self, raw, valid, now) -> None:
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

    def _filter_squint(self, valid, now) -> None:
        squint = getattr(self, "last_raw_squint", None)
        self.last_raw_squint = None
        if squint is None:
            self.last_squint = None
            return
        filters = getattr(self, "_squint_filters", None)
        if filters is None:
            filters = self._squint_filters = {EyeId.LEFT: SquintFilter(), EyeId.RIGHT: SquintFilter()}
        self.last_squint = tuple(
            filters[eye](float(squint[i]), valid.get(eye, True), now)
            for i, eye in enumerate((EyeId.LEFT, EyeId.RIGHT))
        )

    def _filter_eye_gaze(self, eye_raw, valid, lid_l, lid_r, now) -> None:
        valid_l, valid_r = valid.get(EyeId.LEFT, True), valid.get(EyeId.RIGHT, True)
        eye = self._per_eye_gaze.update(eye_raw, valid_l, valid_r, lid_l, lid_r, now)
        self.last_raw_eye_gaze = eye.copy()
        dfr = eye.copy()
        for i, window in enumerate(self._eye_gaze_windows):
            dfr[i] = window(float(dfr[i]), now)
        self.last_dfr_eye_gaze = self.eye_gaze_filter(dfr).astype(np.float32)
        trust_l, trust_r = self._gaze_smoother.trust
        trust = (trust_l if valid_l else trust_r, trust_r if valid_r else trust_l)
        dt = self._gaze_smoother.dt
        self.last_eye_gaze = np.concatenate(
            [self._eye_gaze_snaps[i](now, eye[2 * i : 2 * i + 2], dt, trust[i]) for i in range(2)]
        ).astype(np.float32)


class SharedPass(NamedTuple):
    pass_id: int
    result: np.ndarray
    both_eyes: bool
    ts: float
    eye_gaze: np.ndarray | None = None
    raw_eye_gaze: np.ndarray | None = None
    dfr_eye_gaze: np.ndarray | None = None
    pupil: tuple | None = None
    raw_gaze: tuple | None = None
    dfr_gaze: tuple | None = None
    squint: tuple | None = None


def slice_stereo_result(result: np.ndarray, eye_id) -> tuple:
    ebL, elidL, sqL, ebR, elidR, sqR, gx, gy = (float(v) for v in result)
    if eye_id == EyeId.LEFT:
        return gx, gy, ebL, elidL, sqL
    return gx, gy, ebR, elidR, sqR


class StereoNextCoordinator:
    def __init__(self, model_path: str, use_gpu: bool = False):
        self.runner = NEXT_Stereo_cls(model_path, use_gpu)
        self.supports_single_eye = self.runner.supports_single_eye
        self.refinement = NextRefinement(
            calibration_model_name(str(model_path)) or os.path.basename(str(model_path)),
            self.runner.feat_dim,
            self.runner.tap_shape,
            linear=(getattr(self.runner, "gaze_act", "tanh") == "linear"),
        )
        self.runner.refinement = self.refinement
        self._state_lock = threading.Lock()
        self._submitted = threading.Condition(self._state_lock)
        self._infer_lock = threading.Lock()
        self.inference_count = 0
        self.paired = False
        keep = max(2, (self.runner.temporal_frames - 1) * self.runner.frame_stride + 2)
        self._hist = {
            EyeId.LEFT: deque(maxlen=keep),
            EyeId.RIGHT: deque(maxlen=keep),
        }
        self._ver = {EyeId.LEFT: 0, EyeId.RIGHT: 0}
        self._result = None
        self._raw_gaze = None
        self._dfr_gaze = None
        self._result_ver = None
        self._result_ts = {EyeId.LEFT: None, EyeId.RIGHT: None}
        self._pass = None
        self._served = {EyeId.LEFT: None, EyeId.RIGHT: None}
        self.expression_coupler = NextExpressionCoupler()
        self.last_mode = "none"
        self.last_skew_ms = 0.0

    def submit(self, eye_id, bgr_frame: np.ndarray, capture_ts: float) -> None:
        if capture_ts is None:
            capture_ts = time.perf_counter()
        with self._state_lock:
            history = self._hist[eye_id]
            if history and capture_ts - history[-1].ts > _STALE_AFTER_S:
                history.clear()
            history.append(_Frame(capture_ts, bgr_frame))
            self._ver[eye_id] += 1
            self._submitted.notify_all()

    def reset_eye(self, eye_id) -> None:
        with self._state_lock:
            self._hist[eye_id].clear()

    def peer_active(self, eye_id) -> bool:
        with self._state_lock:
            history = self._hist[_OTHER_EYE[eye_id]]
            last_ts = history[-1].ts if history else None
        return last_ts is not None and (time.perf_counter() - last_ts) <= _PEER_ACTIVE_S

    def run(self, eye_id, base_cutoff: float, base_beta: float):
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

            valid, skew, mode = self._policy(snapshot, time.perf_counter())
            x = self._build_input(snapshot, valid)
            raw = self.runner.forward(x)
            self.inference_count += 1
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
                    getattr(self.runner, "last_squint", None),
                )
                self._served[eye_id] = self._pass
                self.last_mode = mode
                self.last_skew_ms = skew * 1000.0
        return slice_stereo_result(out, eye_id)

    def served_pass(self, eye_id):
        with self._state_lock:
            return self._served[eye_id]

    def raw_gaze(self):
        with self._state_lock:
            return self._raw_gaze

    def dfr_gaze(self):
        with self._state_lock:
            return self._dfr_gaze

    def _wait_for_pair(self, eye_id) -> None:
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
        if self._result_ver == version:
            return True
        history = self._hist[eye_id]
        used_ts = self._result_ts[eye_id]
        return bool(history) and used_ts is not None and used_ts == history[-1].ts

    def _motion(self, history: list) -> float:
        if len(history) < 2:
            return 0.0
        newest = history[-1]
        if newest.motion is None:
            previous = self.runner.thumb(history[-2])
            current = self.runner.thumb(newest)
            newest.motion = float(np.mean(np.abs(current - previous)) / 255.0)
        return newest.motion

    def _policy(self, snapshot: dict, now: float):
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
        if max(self._motion(left), self._motion(right)) <= _STABLE_MOTION:
            return {EyeId.LEFT: True, EyeId.RIGHT: True}, skew, "both-stable"
        newest_is_left = ts_l > ts_r
        return (
            {EyeId.LEFT: newest_is_left, EyeId.RIGHT: not newest_is_left},
            skew,
            "left-fresh" if newest_is_left else "right-fresh",
        )

    def _eye_stack(self, history: list, usable: bool) -> list:
        frames = self.runner.temporal_frames
        if not usable or not history:
            return [self.runner.black] * frames
        stride = self.runner.frame_stride
        return [self.runner.chw(history[max(0, len(history) - 1 - (frames - 1 - k) * stride)]) for k in range(frames)]

    def _build_input(self, snapshot: dict, valid: dict) -> np.ndarray:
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
    with _coordinator_lock:
        return _coordinator


def get_stereo_coordinator(variant: str, use_gpu: bool = False):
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
        _coordinator_key = key
        _coordinator = coordinator
        _coordinator_generation += 1
        return coordinator
