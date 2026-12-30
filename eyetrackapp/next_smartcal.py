# Copyright (c) 2026 EyeTrackVR <3
# LICENSE: Babble Software Distribution License 1.0

import json
import logging
import math
import re
import struct
import time
from contextlib import ExitStack
from dataclasses import asdict, dataclass, field

import numpy as np

from calibration_state import (
    OVERLAY_RUN_SMARTCAL,
    begin_overlay_run,
    end_overlay_run,
    notify_user,
    overlay_keep_going,
    report_overlay_failure,
)
from config import next_eyelid_tuning_active
from eye import EyeId
from next_eye_gaze import GAZE_MODE_FUSED, dominant_eye_from_settings, gaze_mode_from_settings
from next_model import model_gaze_range_deg
from next_refinement import (
    BROW_NEUTRAL,
    BROW_NEUTRAL_MAX,
    BROW_NEUTRAL_MIN,
    GAZE_MIN_LID,
    LID_MIN_SPAN,
    LINEAR_GAZE_LIMIT,
    anchor_brow,
    capture_windows,
    fit_gaze_refinement,
    frames_between,
    invert_mapping,
    trim_dot_frames,
)
from utils.async_call import Async
from gaze_capture import GazeTrace, open_lid
from utils.overlay_launch import (
    CMD_DOT,
    CMD_END_PASS,
    CMD_HIDE_TEXT,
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


_SMARTCAL_WARP_CLAMP = 0.999
SMARTCAL_SPACE_ANGLE = "angle"

SMARTCAL_CONFIG_FIELDS = (
    "next_smartcal_w",
    "next_smartcal_b",
    "next_smartcal_warp",
    "next_smartcal_gaze_space",
    "next_smartcal_lid_neutral",
    "next_smartcal_brow_neutral",
)


def bind_smartcal_to_model(ep, model: str) -> bool:
    config = ep.config
    made_on = getattr(config, "next_smartcal_model", None)
    stored = {name: getattr(config, name, None) for name in SMARTCAL_CONFIG_FIELDS}
    in_effect = made_on == model
    for name, value in stored.items():
        if isinstance(value, (list, tuple)):
            value = list(value)
        setattr(ep, "_" + name, value if in_effect else None)
    ep._next_fit_mismatch_logged = False
    if not in_effect and any(value is not None for value in stored.values()):
        logger.warning(
            "NEXT smart cal (eye %s): the stored calibration was made on %s and the model running "
            "now is %s, so it is off. Run NEXT Smart Calib on this model.",
            getattr(ep, "eye_id", "?"),
            made_on or "an earlier model",
            model,
        )
    return in_effect


def _claim_for_model(ep) -> None:
    model = getattr(ep, "_next_model", None)
    if model is None or getattr(ep.config, "next_smartcal_model", None) == model:
        return
    for name in SMARTCAL_CONFIG_FIELDS:
        setattr(ep.config, name, None)
    ep.config.next_smartcal_model = model


OVERLAY_GAZE_RANGE_DEFAULT = (30.0, 15.0, -40.0, 0.0)

_NUM = r"-?\d+(?:\.\d+)?(?:e[-+]?\d+)?"
_GAZE_RANGE_RE = re.compile(
    rf"Gaze range.*? m \((?P<centre>{_NUM})[^\s)]* elev\)"
    rf".*? m \([^\d)-]*(?P<yaw>{_NUM})[^\s)]*\) x "
    rf".*? m \((?P<top>{_NUM})[^\s.\d]*\.\.(?P<bottom>{_NUM})[^\s)]* elev\)"
)


def parse_overlay_gaze_range(log_text):
    found = None
    for found in _GAZE_RANGE_RE.finditer(log_text or ""):
        pass
    if found is None:
        return None
    yaw, top, bottom, centre = (float(found[k]) for k in ("yaw", "top", "bottom", "centre"))
    if not (5.0 <= yaw <= 89.0 and bottom < centre < top and -89.0 <= bottom and top <= 89.0):
        return None
    return yaw, top, bottom, centre


NEXT_SMARTCAL_DOTS = (
    (0.0, 0.0),
    (-0.475, 0.0),
    (-0.35, 0.35),
    (0.0, 0.475),
    (0.35, 0.35),
    (0.475, 0.0),
    (0.35, -0.35),
    (0.0, -0.475),
    (-0.35, -0.35),
    (-0.95, 0.0),
    (0.0, 0.95),
    (0.95, 0.0),
    (0.0, -0.95),
    (-0.4, 0.9),
    (0.4, 0.9),
    (0.4, -0.9),
    (-0.4, -0.9),
    (0.0, 0.0),
)


def next_smartcal_dot_tangents(gaze_range=None, layout=NEXT_SMARTCAL_DOTS):
    yaw, top, bottom, centre = gaze_range or OVERLAY_GAZE_RANGE_DEFAULT
    rx = math.tan(math.radians(yaw))
    cy = math.tan(math.radians(centre))
    ry_up = math.tan(math.radians(top)) - cy
    ry_down = cy - math.tan(math.radians(bottom))
    return [(nx * rx, cy + ny * (ry_up if ny >= 0.0 else ry_down)) for nx, ny in layout]


def _centre_dots(layout) -> list:
    return [dot for dot, (nx, ny) in enumerate(layout) if nx == 0.0 and ny == 0.0]


def _gaze_limit_tan(settings, name, default):
    return math.tan(math.radians(min(89.0, max(1.0, float(getattr(settings, name, default))))))


def smartcal_tangents_to_gaze(tan_x: float, tan_y: float, settings):
    pitch = ("gui_gaze_pitch_up_deg", 15.0) if tan_y >= 0.0 else ("gui_gaze_pitch_down_deg", 40.0)
    return tan_x / _gaze_limit_tan(settings, "gui_gaze_yaw_max_deg", 40.0), tan_y / _gaze_limit_tan(settings, *pitch)


def smartcal_gaze_to_tangents(x: float, y: float, settings):
    pitch = ("gui_gaze_pitch_up_deg", 15.0) if y >= 0.0 else ("gui_gaze_pitch_down_deg", 40.0)
    return x * _gaze_limit_tan(settings, "gui_gaze_yaw_max_deg", 40.0), y * _gaze_limit_tan(settings, *pitch)


def _model_range_tan(settings) -> tuple:
    return tuple(math.tan(math.radians(deg)) for deg in model_gaze_range_deg(settings))


def model_gaze_to_tangents(x: float, y: float, settings):
    yaw, up, down = _model_range_tan(settings)
    return x * yaw, y * (up if y >= 0.0 else down)


NEXT_SMARTCAL_CAPTURE_WINDOW_S = 0.45
_SMARTCAL_MIN_SAMPLES_PER_DOT = 5
_SMARTCAL_MIN_DOTS = 6
_SMARTCAL_CENTER_WEIGHT = 6.0
_SMARTCAL_MAX_GAIN = 3.2
_SMARTCAL_MIN_GAIN = 0.08
_SMARTCAL_ANGLE_REF = math.tan(math.radians(40.0))
_SMARTCAL_MAX_RAW_CENTRE = 0.6
_SMARTCAL_MAX_BIAS = 0.30
_SMARTCAL_CLAMP_FACTOR = 2.0
_SMARTCAL_SATURATIONS = (1.2, 1.0, 0.9, 0.85, 0.8)
_SMARTCAL_CURVE_MARGIN = 0.95
_SMARTCAL_UNDO_MAX_SLOPE = 4.0
_SMARTCAL_UNDO_KNEE = math.sqrt(1.0 - 1.0 / _SMARTCAL_UNDO_MAX_SLOPE)
_SMARTCAL_OUTLIER_MIN_DEG = 5.0
_SMARTCAL_OUTLIER_RATIO = 3.0
_SMARTCAL_MAX_DROPPED = 3
_SMARTCAL_MAX_RESIDUAL_DEG = 12.0
_SMARTCAL_MIN_RAW_SPREAD = 0.10
_SMARTCAL_SANITY_EARLY_R = 0.25
_SMARTCAL_SANITY_EARLY_MAX = 0.85
_SMARTCAL_SANITY_CURVE_RADII = (0.5, 0.75, 1.0)
_SMARTCAL_SANITY_CURVE_SLACK = 0.15

NEXT_SMARTCAL_LID_TARGET = 0.75
NEXT_SMARTCAL_BROW_TARGET = BROW_NEUTRAL
_SMARTCAL_LID_NEUTRAL_MAX = 0.98
# On the model's 0..1 scale, limit variation within a hold and drift between holds.
_NEUTRAL_MAX_MAD = 0.04
_NEUTRAL_MAX_CHANGE = 0.10


def next_smartcal_neutral_apply(value: float, neutral, target: float) -> float:
    if neutral is None:
        return value
    if target == NEXT_SMARTCAL_BROW_TARGET:
        return anchor_brow(value, neutral)
    n = float(neutral)
    if not (0.0 < n < 1.0):
        return value
    v = max(0.0, min(1.0, float(value)))
    if v <= n:
        return target * (v / n)
    return target + (1.0 - target) * ((v - n) / (1.0 - n))


def _centre_neutrals(ep, layout) -> tuple[float | None, float | None]:
    # Compare the first and last centre holds. Looking down, for example,
    # naturally narrows the lids and must not define an open eye.
    centres = _centre_dots(layout)
    skipped = set(getattr(ep, "_next_smartcal_unrested", ()) or ())
    skipped.update(getattr(ep, "_next_smartcal_dropped", ()) or ())
    if len(centres) < 2 or skipped.intersection(centres):
        return None, None
    samples = ep._next_smartcal_samples
    min_lid = open_lid(s[2] for pts in samples.values() for s in pts if len(s) >= 3 and math.isfinite(s[2]))
    holds = []
    for dot in centres:
        rows = samples.get(dot, ())
        steady = [s[2:4] for s in rows if len(s) >= 4 and min_lid <= s[2] <= 1 and math.isfinite(s[3])]
        if len(steady) < _SMARTCAL_MIN_SAMPLES_PER_DOT or len(steady) * 2 <= len(rows):
            return None, None
        holds.append(np.asarray(steady, dtype=np.float64))

    def resting(column, low, high):
        levels = []
        for hold in holds:
            values = hold[:, column]
            level = float(np.median(values))
            if not low <= level <= high or np.median(np.abs(values - level)) > _NEUTRAL_MAX_MAD:
                return None
            levels.append(level)
        if max(levels) - min(levels) > _NEUTRAL_MAX_CHANGE:
            return None
        return float(np.median(levels))

    return resting(0, LID_MIN_SPAN, _SMARTCAL_LID_NEUTRAL_MAX), resting(1, BROW_NEUTRAL_MIN, BROW_NEUTRAL_MAX)


def _fit_next_smartcal_neutrals(ep, layout, settings) -> None:
    eye = getattr(ep, "eye_id", None)
    refinement = getattr(ep, "_next_refinement", None)
    if refinement is not None and refinement.expression_active(0 if eye == EyeId.LEFT else 1):
        # The trace already includes the expression fit. Don't save it a second time.
        return
    lid, brow = _centre_neutrals(ep, layout)
    # Manual thresholds are relative to the user's existing lid scale.
    if next_eyelid_tuning_active(settings, eye):
        lid = None
    if lid is not None:
        ep.config.next_smartcal_lid_neutral = ep._next_smartcal_lid_neutral = lid
    if brow is not None:
        ep.config.next_smartcal_brow_neutral = ep._next_smartcal_brow_neutral = brow
    logger.info(
        "NEXT smart cal (eye %s): resting lid %s, brow %s from centre holds.",
        eye,
        "unchanged" if lid is None else f"{lid:.3f}",
        "unchanged" if brow is None else f"{brow:.3f}",
    )


def _smartcal_warp_scalar(v: float, warp) -> float:
    if warp == "atanh":
        v = max(-_SMARTCAL_WARP_CLAMP, min(_SMARTCAL_WARP_CLAMP, float(v)))
        return math.atanh(v)
    return float(v)


def _saturation(w) -> tuple:
    return (float(w[6]), float(w[7])) if len(w) > 7 else (0.0, 0.0)


def _desaturate(v: float, saturation: float) -> float:
    if saturation <= 0.0:
        return float(v)
    u = float(v) / saturation
    if abs(u) <= _SMARTCAL_UNDO_KNEE:
        return math.atanh(u)
    beyond = (abs(u) - _SMARTCAL_UNDO_KNEE) * _SMARTCAL_UNDO_MAX_SLOPE
    return math.copysign(math.atanh(_SMARTCAL_UNDO_KNEE) + beyond, u)


def _resaturate(v: float, saturation: float) -> float:
    if saturation <= 0.0:
        return float(v)
    knee = math.atanh(_SMARTCAL_UNDO_KNEE)
    if abs(v) <= knee:
        return saturation * math.tanh(v)
    return math.copysign(saturation * (_SMARTCAL_UNDO_KNEE + (abs(v) - knee) / _SMARTCAL_UNDO_MAX_SLOPE), v)


def _raw_centre(w, b):
    det = w[0] * w[3] - w[1] * w[2]
    if not math.isfinite(det) or abs(det) < 1e-12:
        return None
    return float((w[1] * b[1] - w[3] * b[0]) / det), float((w[2] * b[0] - w[0] * b[1]) / det)


def _angle_raw_centre(w, b):
    centre = _raw_centre(w, b)
    if centre is None or not math.isfinite(centre[0] + centre[1]):
        return None
    sx, sy = _saturation(w)
    return _resaturate(centre[0], sx), _resaturate(centre[1], sy)


def next_smartcal_apply(w, b, warp, x_raw, y_raw):
    if warp == SMARTCAL_SPACE_ANGLE:
        sx, sy = _saturation(w)
        x, y = _desaturate(x_raw, sx), _desaturate(y_raw, sy)
        tan_x = w[0] * x + w[1] * y + b[0]
        tan_y = w[2] * x + w[3] * y + b[1] + (w[5] - w[3]) * max(y - w[4], 0.0)
        return tan_x, tan_y
    gx = _smartcal_warp_scalar(x_raw, warp)
    gy = _smartcal_warp_scalar(y_raw, warp)
    x_cal = w[0] * gx + w[1] * gy + b[0]
    y_cal = w[2] * gx + w[3] * gy + b[1]
    return x_cal, y_cal


def next_smartcal_gaze(w, b, warp, x_raw, y_raw, settings):
    x, y = next_smartcal_apply(w, b, warp, x_raw, y_raw)
    if warp == SMARTCAL_SPACE_ANGLE:
        return smartcal_tangents_to_gaze(x, y, settings)
    return x, y


def _angle_pieces(w, b):
    k = 1.0 / _SMARTCAL_ANGLE_REF
    w11, w12, w21, w22, y0, w22_up = (float(v) for v in w[:6])
    b1, b2 = float(b[0]), float(b[1])
    down = ([w11 * k, w12 * k, w21 * k, w22 * k], [b1 * k, b2 * k])
    up = ([w11 * k, w12 * k, w21 * k, w22_up * k], [b1 * k, (b2 - (w22_up - w22) * y0) * k])
    return down, up


def next_smartcal_transform_is_sane(w, b, warp=None) -> bool:
    if warp == SMARTCAL_SPACE_ANGLE:
        try:
            if len(w) not in (6, 8) or any(s != 0.0 and not 0.5 <= s <= 2.0 for s in _saturation(w)):
                return False
            pieces = _angle_pieces(w, b)
        except (TypeError, ValueError, IndexError):
            return False
        if not all(_affine_is_sane(pw, pb, None) for pw, pb in pieces):
            return False
        centre = _angle_raw_centre(w, b)
        if centre is None:
            return False
        for ang in np.linspace(0.0, 2.0 * math.pi, 8, endpoint=False):
            r = _SMARTCAL_SANITY_EARLY_R
            tx, ty = next_smartcal_apply(w, b, warp, centre[0] + math.cos(ang) * r, centre[1] + math.sin(ang) * r)
            gx, gy = (max(-1.0, min(1.0, v / _SMARTCAL_ANGLE_REF)) for v in (tx, ty))
            if not math.isfinite(tx + ty) or math.hypot(gx, gy) > _SMARTCAL_SANITY_EARLY_MAX:
                return False
        return True
    return _affine_is_sane(w, b, warp)


def _curve_stays_in_bounds(w, b) -> bool:
    if not any(_saturation(w)):
        return True
    centre = _angle_raw_centre(w, b)
    if centre is None:
        return False
    for r in _SMARTCAL_SANITY_CURVE_RADII:
        for ang in np.linspace(0.0, 2.0 * math.pi, 8, endpoint=False):
            x = max(-1.0, min(1.0, centre[0] + math.cos(ang) * r))
            y = max(-1.0, min(1.0, centre[1] + math.sin(ang) * r))
            limit = _SMARTCAL_MAX_GAIN * math.hypot(x - centre[0], y - centre[1]) + _SMARTCAL_SANITY_CURVE_SLACK
            tx, ty = next_smartcal_apply(w, b, SMARTCAL_SPACE_ANGLE, x, y)
            if not math.isfinite(tx + ty) or math.hypot(tx, ty) / _SMARTCAL_ANGLE_REF > limit:
                return False
    return True


def _new_fit_is_sane(w, b) -> bool:
    return next_smartcal_transform_is_sane(w, b, SMARTCAL_SPACE_ANGLE) and _curve_stays_in_bounds(w, b)


def _affine_is_sane(w, b, warp) -> bool:
    try:
        W = np.array([[w[0], w[1]], [w[2], w[3]]], dtype=np.float64)
        B = np.asarray(b, dtype=np.float64).reshape(2)
    except (TypeError, ValueError, IndexError):
        return False
    if not (np.all(np.isfinite(W)) and np.all(np.isfinite(B))):
        return False
    if np.linalg.det(W) <= 0.0:
        return False
    svals = np.linalg.svd(W, compute_uv=False)
    if svals[0] > _SMARTCAL_MAX_GAIN * (1.0 + 1e-9) or svals[-1] < _SMARTCAL_MIN_GAIN:
        return False
    centre = _raw_centre([W[0, 0], W[0, 1], W[1, 0], W[1, 1]], B)
    if centre is None:
        return False
    if warp == "atanh":
        centre = (math.tanh(centre[0]), math.tanh(centre[1]))
    if not math.hypot(*centre) <= _SMARTCAL_MAX_RAW_CENTRE:
        return False

    for ang in np.linspace(0.0, 2.0 * math.pi, 8, endpoint=False):
        cx, cy = next_smartcal_apply(
            w,
            b,
            warp,
            centre[0] + math.cos(ang) * _SMARTCAL_SANITY_EARLY_R,
            centre[1] + math.sin(ang) * _SMARTCAL_SANITY_EARLY_R,
        )
        if not (math.isfinite(cx) and math.isfinite(cy)):
            return False
        ocx = max(-1.0, min(1.0, cx))
        ocy = max(-1.0, min(1.0, cy))
        if math.hypot(ocx, ocy) > _SMARTCAL_SANITY_EARLY_MAX:
            return False
    return True


def clamp_next_smartcal_transform(w, b):
    W = np.array([[w[0], w[1]], [w[2], w[3]]], dtype=np.float64)
    B = np.asarray(b, dtype=np.float64).reshape(2)
    if not (np.all(np.isfinite(W)) and np.all(np.isfinite(B))) or np.linalg.det(W) <= 0.0:
        return w, b, False
    U, s, Vt = np.linalg.svd(W)
    if not _SMARTCAL_MAX_GAIN < s[0] <= _SMARTCAL_MAX_GAIN * _SMARTCAL_CLAMP_FACTOR:
        return w, b, False
    centre = _raw_centre(w, B)
    if centre is None:
        return w, b, False
    Wc = U @ np.diag(np.minimum(s, _SMARTCAL_MAX_GAIN)) @ Vt
    Bc = -Wc @ np.asarray(centre, dtype=np.float64)
    return [float(Wc[0, 0]), float(Wc[0, 1]), float(Wc[1, 0]), float(Wc[1, 1])], [float(Bc[0]), float(Bc[1])], True


def _clamp_angle_transform(w, b):
    (down_w, down_b), _ = _angle_pieces(w, b)
    cw, cb, clamped = clamp_next_smartcal_transform(down_w, down_b)
    up = float(w[5]) / _SMARTCAL_ANGLE_REF
    if _SMARTCAL_MAX_GAIN < up <= _SMARTCAL_MAX_GAIN * _SMARTCAL_CLAMP_FACTOR:
        up, clamped = _SMARTCAL_MAX_GAIN, True
    if not clamped:
        return w, b, False
    r = _SMARTCAL_ANGLE_REF
    return [*(float(v) * r for v in cw), float(w[4]), up * r, *w[6:]], [float(v) * r for v in cb], clamped


def reset_next_smartcal(eye_processors: list, baseconfig) -> None:
    for ep in eye_processors:
        ep._next_smartcal_w = None
        ep._next_smartcal_b = None
        ep._next_smartcal_warp = None
        ep._next_smartcal_gaze_space = None
        ep.config.next_smartcal_gaze_space = None
        ep._next_smartcal_lid_neutral = None
        ep._next_smartcal_brow_neutral = None
        ep.config.next_smartcal_w = None
        ep.config.next_smartcal_b = None
        ep.config.next_smartcal_warp = None
        ep.config.next_smartcal_lid_neutral = None
        ep.config.next_smartcal_brow_neutral = None
        ep.config.next_smartcal_model = None
    settings = getattr(baseconfig, "settings", None)
    if settings is not None:
        settings.next_refine_gaze = None
    baseconfig.save()
    logger.info("NEXT smart cal: transforms cleared (raw model gaze, lid and brow restored).")


def _dot_medians(ep, dot_count: int = len(NEXT_SMARTCAL_DOTS)) -> dict:
    samples = getattr(ep, "_next_smartcal_samples", {}) or {}
    min_lid = open_lid(s[2] for pts in samples.values() for s in pts if len(s) >= 3)
    medians = {}
    for dot in range(dot_count):
        pts = [s for s in samples.get(dot, []) if len(s) < 3 or s[2] >= min_lid]
        if len(pts) < _SMARTCAL_MIN_SAMPLES_PER_DOT:
            continue
        arr = np.asarray(pts, dtype=np.float64)
        median = (float(np.median(arr[:, 0])), float(np.median(arr[:, 1])))
        if math.isfinite(median[0]) and math.isfinite(median[1]):
            medians[dot] = median
    return medians


def _fit_errors_deg(w, b, medians: dict, tangents) -> np.ndarray:
    fitted = np.array([next_smartcal_apply(w, b, SMARTCAL_SPACE_ANGLE, *medians[d]) for d in sorted(medians)])
    truth = np.array([tangents[d] for d in sorted(medians)])
    return np.degrees(np.arctan(fitted) - np.arctan(truth))


def _solve_angle_fit(medians: dict, tangents, layout, hinge_y=None, saturation=(0.0, 0.0)):
    dots = sorted(medians)
    R = np.asarray(
        [[_desaturate(medians[d][0], saturation[0]), _desaturate(medians[d][1], saturation[1])] for d in dots],
        dtype=np.float64,
    )
    T = np.asarray([tangents[d] for d in dots], dtype=np.float64)
    gx, gy = R[:, 0], R[:, 1]
    A = np.column_stack([gx, gy, np.ones(len(R))])
    centres = [d for d in _centre_dots(layout) if d in medians]
    above = sum(layout[d][1] > 0.0 for d in dots)
    below = sum(layout[d][1] < 0.0 for d in dots)
    hinge = (bool(centres) or hinge_y is not None) and above >= 2 and below >= 2
    if not hinge:
        y0 = 0.0
    elif centres:
        y0 = float(np.mean([R[dots.index(d), 1] for d in centres]))
    else:
        y0 = _desaturate(hinge_y, saturation[1])
    Ay = np.column_stack([A, np.maximum(gy - y0, 0.0)]) if hinge else A
    centre_weight = _SMARTCAL_CENTER_WEIGHT / max(1, len(centres))
    sw = np.sqrt([centre_weight if d in centres else 1.0 for d in dots])
    try:
        sol_x, *_ = np.linalg.lstsq(A * sw[:, None], T[:, 0] * sw, rcond=None)
        sol_y, *_ = np.linalg.lstsq(Ay * sw[:, None], T[:, 1] * sw, rcond=None)
    except np.linalg.LinAlgError as e:
        logger.warning("NEXT smart cal: solve failed: %s", e)
        return None
    w22 = float(sol_y[1])
    w22_up = w22 + float(sol_y[3]) if hinge else w22
    w = [float(sol_x[0]), float(sol_x[1]), float(sol_y[0]), w22, y0, w22_up]
    if any(s > 0.0 for s in saturation):
        w += [float(saturation[0]), float(saturation[1])]
    return w, [float(sol_x[2]), float(sol_y[2])]


def current_gaze_tangents(ep, raw_x: float, raw_y: float, settings):
    w, b = getattr(ep, "_next_smartcal_w", None), getattr(ep, "_next_smartcal_b", None)
    if w is None or b is None:
        return model_gaze_to_tangents(raw_x, raw_y, settings)
    warp = getattr(ep, "_next_smartcal_warp", None)
    if warp == SMARTCAL_SPACE_ANGLE:
        return next_smartcal_apply(w, b, warp, raw_x, raw_y)
    return smartcal_gaze_to_tangents(*next_smartcal_apply(w, b, warp, raw_x, raw_y), settings)


def _current_mapping_errors_deg(ep, medians: dict, tangents, settings) -> np.ndarray:
    errors = [
        np.degrees(np.arctan(current_gaze_tangents(ep, *medians[dot], settings)) - np.arctan(tangents[dot]))
        for dot in sorted(medians)
    ]
    return np.asarray(errors, dtype=np.float64)


def _heldout_errors_deg(medians: dict, tangents, layout, saturation=(0.0, 0.0)) -> np.ndarray:
    errors = np.full((len(medians), 2), np.nan)
    centres = _centre_dots(layout)
    choose = saturation is None
    for i, dot in enumerate(sorted(medians)):
        others = {d: m for d, m in medians.items() if d != dot}
        if choose:
            saturation = _choose_saturation(others, tangents, layout, quiet=True)
        hinge_y = medians[dot][1] if dot in centres else None
        solved = _solve_angle_fit(others, tangents, layout, hinge_y, saturation)
        if solved is None:
            continue
        w, b, _ = _clamp_angle_transform(*solved)
        errors[i] = _fit_errors_deg(w, b, {dot: medians[dot]}, tangents)[0]
    return errors


SMARTCAL_APPLIED = "applied"
SMARTCAL_APPLIED_BASIC = "applied_basic"
SMARTCAL_REJECTED = "rejected"


@dataclass
class SmartCalEyeResult:
    eye: object
    dots_total: int
    outcome: str = SMARTCAL_REJECTED
    reason: str | None = None
    dots_used: int = 0
    dropped: list = field(default_factory=list)
    unrested: list = field(default_factory=list)
    fit_error: float | None = None
    heldout_mean: float | None = None
    heldout_worst: float | None = None
    current_mean: float | None = None
    full_fit: str | None = None


def _choose_saturation(medians: dict, tangents, layout, quiet: bool = False) -> tuple:
    scores = {}
    ceilings = (0.0, *_SMARTCAL_SATURATIONS)
    for saturation in ((sx, sy) for sx in ceilings for sy in ceilings):
        solved = _solve_angle_fit(medians, tangents, layout, saturation=saturation)
        if solved is None or not _new_fit_is_sane(*_clamp_angle_transform(*solved)[:2]):
            continue
        errors = np.hypot(*_heldout_errors_deg(medians, tangents, layout, saturation).T)
        if np.isfinite(errors).any():
            scores[saturation] = float(np.nanmedian(errors))
    if not scores:
        return (0.0, 0.0)
    straight = (0.0, 0.0)
    best = min(scores, key=scores.get)
    if best != straight and straight in scores and scores[best] > _SMARTCAL_CURVE_MARGIN * scores[straight]:
        best = straight
    if not quiet:
        logger.info(
            "NEXT smart cal: held-out median error %.1f deg with saturation %g sideways, %g vertical (straight fit %s)",
            scores[best],
            *best,
            f"{scores[straight]:.1f} deg" if straight in scores else "rejected",
        )
    return best


def _predicted_error_deg(kept: dict, dot, raw, tangents, layout, saturation) -> float:
    centres = _centre_dots(layout)
    solved = _solve_angle_fit(kept, tangents, layout, raw[1] if dot in centres else None, saturation)
    if solved is None:
        return math.inf
    w, b, _ = _clamp_angle_transform(*solved)
    return float(np.hypot(*_fit_errors_deg(w, b, {dot: raw}, tangents)[0]))


def _drop_inconsistent_dots(medians: dict, tangents, layout, saturation=(0.0, 0.0)):
    kept = dict(medians)
    dropped = []
    centres = set(_centre_dots(layout))
    for _ in range(2 * _SMARTCAL_MAX_DROPPED + 2):
        if len(kept) <= _SMARTCAL_MIN_DOTS or len(dropped) >= _SMARTCAL_MAX_DROPPED:
            break
        dots = sorted(kept)
        errors = np.hypot(*_heldout_errors_deg(kept, tangents, layout, saturation).T)
        spare_centre = sum(d in centres for d in dots) > 1
        candidates = [i for i, d in enumerate(dots) if (spare_centre or d not in centres) and np.isfinite(errors[i])]
        if not candidates:
            break
        worst = max(candidates, key=lambda i: errors[i])
        rest = np.delete(errors, worst)
        rest = rest[np.isfinite(rest)]
        limit = max(_SMARTCAL_OUTLIER_MIN_DEG, _SMARTCAL_OUTLIER_RATIO * float(np.median(rest))) if rest.size else 0.0
        if not rest.size or errors[worst] <= limit:
            break
        dropped.append((dots[worst], float(errors[worst])))
        del kept[dots[worst]]
        for earlier, _ in dropped[:-1]:
            if _predicted_error_deg(kept, earlier, medians[earlier], tangents, layout, saturation) <= limit:
                kept[earlier] = medians[earlier]
                dropped = [(dot, error) for dot, error in dropped if dot != earlier]
    return kept, dropped


_SMARTCAL_BASIC_MIN_DOTS = 4
_SMARTCAL_BASIC_SCALE_MARGIN = 0.9
_SMARTCAL_BASIC_SIGNAL_RATIO = 0.7
_SMARTCAL_BASIC_MAX_HELDOUT_DEG = 15.0
_SMARTCAL_BASIC_MIN_SCALE = 0.25
_SMARTCAL_BASIC_BACKOFF_STEPS = 12
_SMARTCAL_MIN_SIDE_DOTS = 2
# How far the scales for up and down may differ: a larger one also enlarges the jitter on that side
_SMARTCAL_BASIC_MAX_SIDE_RATIO = 2.0
_BASIC_FIXED, _BASIC_SCALED, _BASIC_SPLIT = 0, 1, 2


def _basic_weights(dots, layout) -> np.ndarray:
    centres = set(_centre_dots(layout))
    count = sum(d in centres for d in dots)
    weight = max(_SMARTCAL_CENTER_WEIGHT, len(dots) - count)
    return np.asarray([weight / max(1, count) if d in centres else 1.0 for d in dots])


def _basic_axis(u, t, wts, centre, scaled, scale: bool, max_scale: float, max_bias: float) -> tuple:
    s = 1.0
    if scale and scaled.sum() >= 2:
        f = np.where(scaled, u, 0.0)
        t = t - np.where(scaled, 0.0, u)
        mf, mt = np.average(f, weights=wts), np.average(t, weights=wts)
        var = float(np.sum(wts * (f - mf) ** 2))
        if var > 1e-12:
            s = float(np.sum(wts * (f - mf) * (t - mt)) / var)
        s = min(max_scale, max(_SMARTCAL_BASIC_MIN_SCALE, s))
        b = float(np.average(t - s * f, weights=wts))
    else:
        if centre.any():
            wts = wts * centre
        b = float(np.average(t - u, weights=wts))
    return s, min(max_bias, max(-max_bias, b))


def _basic_split_axis(u, t, wts, max_scale: float, max_bias: float) -> tuple:
    # Up and down each get a scale, on one shared offset
    parts = np.column_stack([np.maximum(u, 0.0), np.minimum(u, 0.0)])
    root = np.sqrt(wts)[:, None]
    scales = np.linalg.lstsq(np.column_stack([parts, np.ones(len(u))]) * root, t * root[:, 0], rcond=None)[0][:2]
    scales = np.clip(scales, _SMARTCAL_BASIC_MIN_SCALE, max_scale)
    scales = np.minimum(scales, _SMARTCAL_BASIC_MAX_SIDE_RATIO * scales.min())
    b = float(np.average(t - parts @ scales, weights=wts))
    return (float(scales[0]), float(scales[1])), min(max_bias, max(-max_bias, b))


def _basic_sides(dots, layout) -> tuple:
    return (
        sum(layout[d][1] > 0.0 for d in dots) >= _SMARTCAL_MIN_SIDE_DOTS,
        sum(layout[d][1] < 0.0 for d in dots) >= _SMARTCAL_MIN_SIDE_DOTS,
    )


def _basic_vertical_scales(params) -> tuple:
    _, _, (s_up, s_down), _, (up, down) = params
    return (s_up if up else 1.0), (s_down if down else 1.0)


def _basic_solve(U, T, dots, layout, mode, limits) -> tuple:
    wts = _basic_weights(dots, layout)
    centre = np.isin(dots, _centre_dots(layout))
    sides = _basic_sides(dots, layout)
    everywhere = np.ones(len(dots), dtype=bool)
    on_side = np.where(U[:, 1] >= 0.0, sides[0], sides[1])
    yaw, up, down = limits
    max_gain = _SMARTCAL_MAX_GAIN * _SMARTCAL_ANGLE_REF
    max_sx, max_sy = max_gain / yaw, max_gain / max(up, down)
    max_bias = _SMARTCAL_MAX_BIAS * _SMARTCAL_ANGLE_REF
    for _ in range(_SMARTCAL_BASIC_BACKOFF_STEPS):
        sx, bx = _basic_axis(U[:, 0], T[:, 0], wts, centre, everywhere, mode[0], max_sx, max_bias)
        if mode[1] == _BASIC_SPLIT and all(sides):
            sy, by = _basic_split_axis(U[:, 1], T[:, 1], wts, max_sy, max_bias)
        else:
            s, by = _basic_axis(U[:, 1], T[:, 1], wts, centre, on_side, mode[1], max_sy, max_bias)
            sy = s, s
        params = sx, bx, sy, by, sides
        if next_smartcal_transform_is_sane(*_basic_transform(params, limits), SMARTCAL_SPACE_ANGLE):
            break
        if max(sx, *sy) > 1.0:
            max_sx, max_sy = min(max_sx, 0.9 * sx), min(max_sy, 0.9 * max(sy))
        else:
            max_bias *= 0.8
    return params


def _basic_errors(params, U, T) -> np.ndarray:
    sx, bx, _, by, _ = params
    up, down = _basic_vertical_scales(params)
    fitted = np.column_stack([sx * U[:, 0] + bx, np.where(U[:, 1] >= 0.0, up, down) * U[:, 1] + by])
    return np.degrees(np.arctan(fitted) - np.arctan(T))


def _basic_loo(U, T, dots, layout, limits, mode=None) -> np.ndarray:
    n = len(dots)
    errors = np.full((n, 2), np.nan)
    for i in range(n):
        keep = np.arange(n) != i
        others = [d for j, d in enumerate(dots) if j != i]
        if len(others) < 2:
            continue
        m = mode if mode is not None else _basic_choose(U[keep], T[keep], others, layout, limits)
        params = _basic_solve(U[keep], T[keep], others, layout, m, limits)
        errors[i] = _basic_errors(params, U[i : i + 1], T[i : i + 1])[0]
    return errors


def _basic_choose(U, T, dots, layout, limits) -> tuple:
    def errors(mode):
        found = np.abs(_basic_loo(U, T, dots, layout, limits, mode))
        return [e[np.isfinite(e)] for e in found.T]

    def score(e, average=np.median):
        return float(average(e)) if e.size else math.inf

    fixed, scaled = errors((_BASIC_FIXED,) * 2), errors((_BASIC_SCALED,) * 2)
    x, y = (int(score(scaled[a]) < _SMARTCAL_BASIC_SCALE_MARGIN * score(fixed[a])) for a in (0, 1))
    if all(_basic_sides(dots, layout)):
        # By the mean: a side that reads short is a minority of the dots, which a median does not see
        single = score((fixed, scaled)[y][1], np.mean)
        if score(errors((x, _BASIC_SPLIT))[1], np.mean) < _SMARTCAL_BASIC_SCALE_MARGIN * single:
            y = _BASIC_SPLIT
    return x, y


def _basic_drop_outliers(U, T, dots, layout, limits) -> tuple:
    keep = list(range(len(dots)))
    dropped = []
    centres = set(_centre_dots(layout))
    max_dropped = max(_SMARTCAL_MAX_DROPPED, len(dots) // 3)
    while len(keep) > _SMARTCAL_BASIC_MIN_DOTS and len(dropped) < max_dropped:
        kept = [dots[i] for i in keep]
        mode = _basic_choose(U[keep], T[keep], kept, layout, limits)
        errors = np.hypot(*_basic_loo(U[keep], T[keep], kept, layout, limits, mode).T)
        spare_centre = sum(d in centres for d in kept) > 1
        candidates = [i for i, d in enumerate(kept) if (spare_centre or d not in centres) and np.isfinite(errors[i])]
        if not candidates:
            break
        worst = max(candidates, key=lambda i: errors[i])
        rest = np.delete(errors, worst)
        rest = rest[np.isfinite(rest)]
        if not rest.size:
            break
        limit = max(_SMARTCAL_OUTLIER_MIN_DEG, _SMARTCAL_OUTLIER_RATIO * float(np.median(rest)))
        if errors[worst] <= limit:
            break
        dropped.append((kept[worst], float(errors[worst])))
        del keep[worst]
    return keep, dropped


def _basic_transform(params, limits) -> tuple:
    sx, bx, _, by, _ = params
    s_up, s_down = _basic_vertical_scales(params)
    yaw, up, down = limits
    return [sx * yaw, 0.0, 0.0, s_down * down, 0.0, s_up * up], [bx, by]


def _null_heldout_deg(T, dots, layout) -> float:
    errors = []
    for i in range(len(dots)):
        keep = np.arange(len(dots)) != i
        others = [d for j, d in enumerate(dots) if j != i]
        guess = np.average(T[keep], axis=0, weights=_basic_weights(others, layout))
        errors.append(np.hypot(*np.degrees(np.arctan(guess) - np.arctan(T[i]))))
    return float(np.mean(errors))


def _fit_basic(medians: dict, tangents, layout, settings, result) -> tuple | None:
    eye = result.eye
    dots = sorted(medians)
    result.dots_used = len(dots)
    if len(dots) < _SMARTCAL_BASIC_MIN_DOTS:
        result.reason = "too_few_dots"
        return None
    limits = _model_range_tan(settings)
    is_tan = getattr(settings, "next_smartcal_gaze_space", None) == "tan"
    if is_tan:
        U = np.asarray([medians[d] for d in dots], dtype=np.float64)
    else:
        U = np.asarray([model_gaze_to_tangents(*medians[d], settings) for d in dots], dtype=np.float64)
    T = np.asarray([tangents[d] for d in dots], dtype=np.float64)
    keep, dropped = _basic_drop_outliers(U, T, dots, layout, limits)
    dots = [dots[i] for i in keep]
    U, T = U[keep], T[keep]
    result.dropped, result.dots_used = dropped, len(dots)
    mode = _basic_choose(U, T, dots, layout, limits)
    params = _basic_solve(U, T, dots, layout, mode, limits)
    heldout = np.hypot(*_basic_loo(U, T, dots, layout, limits).T)
    if not np.isfinite(heldout).any():
        result.reason = "degenerate"
        return None
    result.heldout_mean = float(np.nanmean(heldout))
    result.heldout_worst = float(np.nanmax(heldout))
    result.fit_error = float(np.mean(np.hypot(*_basic_errors(params, U, T).T)))
    null = _null_heldout_deg(T, dots, layout)
    logger.info(
        "NEXT smart cal (eye %s): basic fit from %d dots (scale %.2f sideways%s, %.2f up / %.2f down%s, "
        "offset %+.1f/%+.1f deg): held-out %.1f deg (worst %.1f), no gaze %.1f deg%s",
        eye,
        len(dots),
        params[0],
        "" if mode[0] else " fixed",
        *_basic_vertical_scales(params),
        ("" if mode[1] == _BASIC_SPLIT else " together") if mode[1] else " fixed",
        math.degrees(math.atan(params[1])),
        math.degrees(math.atan(params[3])),
        result.heldout_mean,
        result.heldout_worst,
        null,
        f"; dropped {', '.join(f'{dot} ({error:.1f} deg)' for dot, error in dropped)}" if dropped else "",
    )
    if result.heldout_mean > min(_SMARTCAL_BASIC_MAX_HELDOUT_DEG, _SMARTCAL_BASIC_SIGNAL_RATIO * null):
        logger.warning(
            "NEXT smart cal (eye %s): the basic fit misses by %.1f deg held out, against %.1f deg for no "
            "gaze at all: the captures carry too little gaze to calibrate on.",
            eye,
            result.heldout_mean,
            null,
        )
        result.reason = "inconsistent"
        return None
    w, b = _basic_transform(params, limits)
    if not _new_fit_is_sane(w, b):
        logger.warning("NEXT smart cal (eye %s): rejected basic transform W=%s B=%s.", eye, w, b)
        result.reason = "degenerate"
        return None
    return w, b, {d: medians[d] for d in dots}


def _full_fit(ep, medians: dict, tangents, layout, result) -> tuple | None:
    eye = result.eye
    dots = sorted(medians)
    if len(dots) < _SMARTCAL_MIN_DOTS:
        result.reason = "too_few_dots"
        logger.warning(
            "NEXT smart cal (eye %s): only %d/%d dots captured (<%d); skipping the full fit.",
            eye,
            len(dots),
            len(layout),
            _SMARTCAL_MIN_DOTS,
        )
        return None

    R = np.asarray([medians[d] for d in dots], dtype=np.float64)

    spread = R.max(axis=0) - R.min(axis=0)
    if float(spread.min()) < _SMARTCAL_MIN_RAW_SPREAD:
        logger.warning(
            "NEXT smart cal (eye %s): raw gaze spread %.3f/%.3f (x/y) is too "
            "small for the full fit - was the eye following the dots?",
            eye,
            float(spread[0]),
            float(spread[1]),
        )
        result.reason = "no_spread"
        return None

    saturation = _choose_saturation(medians, tangents, layout)
    kept, dropped = _drop_inconsistent_dots(medians, tangents, layout, saturation)
    if dropped:
        saturation = _choose_saturation(kept, tangents, layout)
        medians, dropped = _drop_inconsistent_dots(medians, tangents, layout, saturation)
    else:
        medians = kept
    result.dropped, result.dots_used = dropped, len(medians)
    result.unrested = [dot for dot in getattr(ep, "_next_smartcal_unrested", None) or () if dot in medians]
    if result.unrested:
        logger.warning(
            "NEXT smart cal (eye %s): the gaze did not rest on %d of the %d dots used (%s); "
            "they are taken from its steadiest moment on each. A noisy camera image does this.",
            eye,
            len(result.unrested),
            len(medians),
            ", ".join(str(dot) for dot in result.unrested),
        )
    if dropped:
        logger.warning(
            "NEXT smart cal (eye %s): dropped %d dot(s) that do not fit with the others: %s",
            eye,
            len(dropped),
            ", ".join(f"{dot} ({error:.1f} deg held out)" for dot, error in dropped),
        )
    dots = sorted(medians)
    R = np.asarray([medians[d] for d in dots], dtype=np.float64)
    T = np.asarray([tangents[d] for d in dots], dtype=np.float64)

    above = sum(layout[d][1] > 0.0 for d in dots)
    below = sum(layout[d][1] < 0.0 for d in dots)
    if min(above, below) < _SMARTCAL_MIN_SIDE_DOTS:
        logger.warning(
            "NEXT smart cal (eye %s): %d dot(s) above and %d below the centre: the full fit needs %d on each side.",
            eye,
            above,
            below,
            _SMARTCAL_MIN_SIDE_DOTS,
        )
        result.reason = "one_sided"
        return None

    solved = _solve_angle_fit(medians, tangents, layout, saturation=saturation)
    if solved is None:
        result.reason = "degenerate"
        return None
    w, b = solved

    errors = _fit_errors_deg(w, b, medians, tangents)
    heldout = _heldout_errors_deg(medians, tangents, layout, None)
    heldout_deg = np.hypot(heldout[:, 0], heldout[:, 1])
    if np.isfinite(heldout_deg).any():
        result.heldout_mean = float(np.nanmean(heldout_deg))
        result.heldout_worst = float(np.nanmax(heldout_deg))
    truth = np.degrees(np.arctan(T))
    logger.info(
        "NEXT smart cal (eye %s) captures: dot raw -> dot angle (yaw, pitch deg), fit error and "
        "held-out error (deg):\n%s",
        eye,
        "\n".join(
            f"  {d:2d} ({R[i, 0]:+.3f}, {R[i, 1]:+.3f}) -> ({truth[i, 0]:+5.1f}, {truth[i, 1]:+5.1f})"
            f"  err ({errors[i, 0]:+.1f}, {errors[i, 1]:+.1f})"
            f"  held-out ({heldout[i, 0]:+.1f}, {heldout[i, 1]:+.1f})"
            for i, d in enumerate(dots)
        ),
    )

    residual = float(np.mean(np.hypot(errors[:, 0], errors[:, 1])))
    result.fit_error = residual
    if residual > _SMARTCAL_MAX_RESIDUAL_DEG:
        logger.warning(
            "NEXT smart cal (eye %s): the full fit misses its own dots by %.1f deg "
            "on average (limit %.0f; attempted W=%s B=%s): captures look inconsistent.",
            eye,
            residual,
            _SMARTCAL_MAX_RESIDUAL_DEG,
            [round(v, 4) for v in w],
            [round(v, 4) for v in b],
        )
        result.reason = "inconsistent"
        return None
    w_fit, b_fit = w, b
    w, b, clamped = _clamp_angle_transform(w, b)
    if clamped:
        logger.info(
            "NEXT smart cal (eye %s): fit W=%s B=%s exceeds gain %.1f; "
            "clamped to W=%s B=%s (model under-reads this user).",
            eye,
            [round(v, 4) for v in w_fit],
            [round(v, 4) for v in b_fit],
            _SMARTCAL_MAX_GAIN,
            [round(v, 4) for v in w],
            [round(v, 4) for v in b],
        )
    if not _new_fit_is_sane(w, b):
        logger.warning(
            "NEXT smart cal (eye %s): rejected degenerate transform W=%s B=%s (gain or centre out of bounds).",
            eye,
            [round(v, 4) for v in w],
            [round(v, 4) for v in b],
        )
        result.reason = "degenerate"
        return None
    new_mean = result.heldout_mean
    if new_mean is None or not math.isfinite(new_mean):
        logger.warning("NEXT smart cal (eye %s): the full fit could not be scored.", eye)
        result.reason = "degenerate"
        return None
    return w, b, medians


def _apply_fit(ep, targets, w, b, medians: dict, tangents, settings, result, outcome) -> None:
    eye = result.eye
    kind = "basic fit" if outcome == SMARTCAL_APPLIED_BASIC else "new fit"
    new_mean = result.heldout_mean
    current_mean = float(np.mean(np.hypot(*_current_mapping_errors_deg(ep, medians, tangents, settings).T)))
    if math.isfinite(current_mean):
        result.current_mean = current_mean
    logger.info(
        "NEXT smart cal (eye %s): %s %.1f deg held out; the mapping it replaces read these dots %.1f deg off.",
        eye,
        kind,
        new_mean,
        current_mean,
    )
    for dst in targets:
        _claim_for_model(dst)
        dst.config.next_smartcal_w = list(w)
        dst.config.next_smartcal_b = list(b)
        dst.config.next_smartcal_warp = SMARTCAL_SPACE_ANGLE
        dst.config.next_smartcal_gaze_space = getattr(dst, "_next_gaze_space", "norm")
        dst._next_smartcal_gaze_space = dst.config.next_smartcal_gaze_space
        dst._next_fit_mismatch_logged = False
        dst._next_smartcal_w = list(w)
        dst._next_smartcal_b = list(b)
        dst._next_smartcal_warp = SMARTCAL_SPACE_ANGLE
    result.outcome = outcome
    errors = np.hypot(*_fit_errors_deg(w, b, medians, tangents).T)
    logger.info(
        "NEXT smart cal (eye %s%s): %s from %d dots: W=%s B=%s, mean error %.1f deg "
        "(worst %.1f), held-out %.1f deg (worst %.1f), vertical gain up/down %.2f",
        eye,
        ", dominant: applied to both eyes" if len(targets) > 1 else "",
        kind,
        len(medians),
        [round(v, 4) for v in w],
        [round(v, 4) for v in b],
        float(np.mean(errors)),
        float(np.max(errors)),
        new_mean,
        result.heldout_worst,
        w[5] / w[3] if w[3] else float("nan"),
    )


def _fit_next_smartcal(
    eye_processors: list, baseconfig, settings, gaze_range=None, layout=NEXT_SMARTCAL_DOTS, results=None
) -> bool:
    tangents = next_smartcal_dot_tangents(gaze_range, layout)
    saved_any = False
    sources = eye_processors
    shared_fit = False
    if gaze_mode_from_settings(settings) != GAZE_MODE_FUSED:
        dominant = dominant_eye_from_settings(settings)
        source = [ep for ep in eye_processors if getattr(ep, "eye_id", None) == dominant]
        if source:
            sources, shared_fit = source, True
    for ep in sources:
        eye = getattr(ep, "eye_id", "?")
        targets = eye_processors if shared_fit else [ep]
        captured = _dot_medians(ep, len(layout))
        result = SmartCalEyeResult(eye=eye, dots_total=len(layout), dots_used=len(captured))
        full = _full_fit(ep, dict(captured), tangents, layout, result)
        applied = full is not None
        if applied:
            _apply_fit(ep, targets, *full, tangents, settings, result, SMARTCAL_APPLIED)
        else:
            basic = SmartCalEyeResult(eye=eye, dots_total=len(layout), full_fit=result.reason)
            basic.unrested = [dot for dot in getattr(ep, "_next_smartcal_unrested", None) or () if dot in captured]
            fit = _fit_basic(captured, tangents, layout, settings, basic)
            if fit is not None:
                _apply_fit(ep, targets, *fit, tangents, settings, basic, SMARTCAL_APPLIED_BASIC)
                basic.unrested = [dot for dot in basic.unrested if dot in fit[2]]
                result, applied = basic, True
        for dst in targets:
            dst._next_smartcal_dropped = {int(d) for d, _ in result.dropped} if applied else set()
        if results is not None:
            results.append(result)
        if not applied:
            continue
        saved_any = True
        if getattr(settings, "gui_NEXT_calib_lids_brows", True):
            for dst in targets:
                _fit_next_smartcal_neutrals(dst, layout, settings)
        w, b = ep._next_smartcal_w, ep._next_smartcal_b
        for other in eye_processors if shared_fit else ():
            other_medians = _dot_medians(other, len(layout))
            if other is ep or len(other_medians) < _SMARTCAL_MIN_DOTS:
                continue
            off = _fit_errors_deg(w, b, other_medians, tangents)
            logger.info(
                "NEXT smart cal (eye %s under the fit of eye %s): mean error %.1f deg, "
                "mean offset (yaw %+.1f, pitch %+.1f)",
                getattr(other, "eye_id", "?"),
                eye,
                float(np.mean(np.hypot(off[:, 0], off[:, 1]))),
                float(np.mean(off[:, 0])),
                float(np.mean(off[:, 1])),
            )

    if saved_any:
        baseconfig.save()
    return saved_any


def _refinement_sources(eye_processors: list, settings):
    calibrated = [ep for ep in eye_processors if getattr(ep, "_next_smartcal_w", None) is not None]
    if gaze_mode_from_settings(settings) == GAZE_MODE_FUSED:
        return calibrated, ("fused", "mono_l", "mono_r"), slice(6, 8)
    dominant = dominant_eye_from_settings(settings)
    sources = [ep for ep in calibrated if getattr(ep, "eye_id", None) == dominant]
    if dominant == EyeId.RIGHT:
        return sources, ("mono_r",), slice(10, 12)
    return sources, ("mono_l",), slice(8, 10)


def fit_session_gaze_refinement(refinement, eye_processors, settings, baseconfig, passes, events, gaze_range, layout):
    if refinement is None:
        return None
    tangents = next_smartcal_dot_tangents(gaze_range, layout)
    sources, slots, cols = _refinement_sources(eye_processors, settings)
    dropped_dots = set()
    for ep in sources:
        dropped_dots.update(getattr(ep, "_next_smartcal_dropped", None) or ())
    eyes = (0, 1) if cols.start == 6 else ((0,) if cols.start == 8 else (1,))
    dot_frames = {
        dot: trim_dot_frames([fr for start, end in spans for fr in frames_between(passes, start, end)], cols, eyes)
        for dot, spans in capture_windows(events).items()
        if isinstance(dot, int) and 0 <= dot < len(tangents) and dot not in dropped_dots
    }
    linear = bool(getattr(refinement, "linear", False))
    inv_limit = LINEAR_GAZE_LIMIT if linear else 0.98
    targets = {}
    for dot, frames in dot_frames.items():
        open_frames = [
            fr.vec[cols]
            for fr in frames
            if fr.vec.shape[0] >= cols.stop and min(fr.lid(e) for e in eyes) >= GAZE_MIN_LID
        ]
        if not open_frames or not sources:
            continue
        start = np.median(np.asarray(open_frames, dtype=np.float64), axis=0)
        found = [
            invert_mapping(
                lambda x, y, ep=ep: current_gaze_tangents(ep, x, y, settings), tangents[dot], start, limit=inv_limit
            )
            for ep in sources
        ]
        found = [p for p in found if p is not None]
        if found:
            targets[dot] = np.mean(found, axis=0)
    state, reports = (None, {})
    if (refinement.feat_dim or getattr(refinement, "tap_shape", None)) and targets:
        started = time.perf_counter()
        state, reports = fit_gaze_refinement(
            dot_frames,
            targets,
            slots,
            refinement.model,
            refinement.feat_dim,
            getattr(refinement, "tap_shape", None),
            linear=linear,
        )
        logger.info("NEXT gaze refinement: fitted in %.2f s.", time.perf_counter() - started)
    for slot, report in reports.items():
        logger.info(
            "NEXT gaze refinement %s: %s (held-out dot error %.3f -> %s -> %s, %d frames on %d dots)",
            slot,
            report.kind,
            report.loto_none,
            "-" if report.loto_l1 is None else f"{report.loto_l1:.3f}",
            "-" if report.cv_l3 is None else f"{report.cv_l3:.3f}",
            report.frames,
            report.targets,
        )
    settings.next_refine_gaze = None if state is None else state.to_payload()
    baseconfig.save()
    if state is None:
        logger.info(
            "NEXT gaze refinement: none kept for this session (%d of %d dots targeted).", len(targets), len(tangents)
        )
    return state


def gaze_fit_applied(results) -> bool:
    return any(result.outcome in (SMARTCAL_APPLIED, SMARTCAL_APPLIED_BASIC) for result in results)


READY_REST_S = 0.8
READY_TIMEOUT_S = 15.0
DOT_DWELL_S = 0.8
DOT_REST_TIMEOUT_S = 0.6
DOT_MIN_CAPTURE_S = 0.2
REACTION_S = 0.3


CALIBRATION_COVERAGE = 0.9


CALIBRATION_RANGE_DEG = (30.0, 20.0, 28.0)


def calibration_range_args() -> list:
    yaw, up, down = CALIBRATION_RANGE_DEG
    return [
        f"--coverage={CALIBRATION_COVERAGE:g}",
        f"--max-deg={yaw:g}",
        f"--max-deg-up={up:g}",
        f"--max-deg-down={down:g}",
    ]


def start_when_ready(overlay, trace, events: list, keep_going) -> None:
    overlay.send(CMD_START_PASS)
    overlay.wait_for(SIG_PASS_RUNNING, keep_going)
    overlay.send(CMD_DOT, 0.0, 0.0)
    overlay.wait_for(SIG_DOT_HELD, keep_going)
    rested = trace.wait_until_resting(READY_TIMEOUT_S, READY_REST_S, keep_going)
    if not keep_going():
        raise OverlayStopped
    if not rested:
        logger.warning("Calibration overlay: the gaze did not rest on the first dot. Starting anyway.")
    overlay.send(CMD_HIDE_TEXT)
    events.append((time.monotonic(), "ready", rested))
    overlay.pause(REACTION_S, keep_going)


def show_dot_and_capture(overlay, trace, events: list, dot, position, keep_going) -> dict:
    if position is not None:
        overlay.send(CMD_DOT, *position)
        events.append((time.monotonic(), "show", dot))
        overlay.wait_for(SIG_DOT_HELD, keep_going)
    held = time.monotonic()
    leave = held + DOT_DWELL_S
    events.append((held, "held", dot))
    rested = trace.wait_until_resting(DOT_REST_TIMEOUT_S, keep_going=keep_going)
    if not keep_going():
        raise OverlayStopped
    if not rested:
        events.append((time.monotonic(), "unrested", dot))
        stretch = trace.steadiest_stretch()
        if stretch is None:
            captured = [(ep, []) for ep in trace.processors]
        else:
            events.append((stretch[0], "capture", dot))
            events.append((stretch[1], "captured", dot))
            captured = trace.frames(*stretch)
    else:
        start = time.monotonic()
        overlay.pause(max(DOT_MIN_CAPTURE_S, min(NEXT_SMARTCAL_CAPTURE_WINDOW_S, leave - start)), keep_going)
        end = time.monotonic()
        events.append((start, "capture", dot))
        events.append((end, "captured", dot))
        captured = trace.frames(start, end)
    overlay.pause(leave - time.monotonic(), keep_going)
    return captured


def _show_dots(overlay, trace, eye_processors: list, layout, events: list) -> None:
    from localization import tr

    overlay.wait_for(SIG_READY, overlay_keep_going)
    overlay.send_text(CMD_TEXT, tr("smartcal.follow"))
    start_when_ready(overlay, trace, events, overlay_keep_going)
    for dot, position in enumerate(layout):
        shown = None if dot == 0 and tuple(position) == (0.0, 0.0) else position
        captured = show_dot_and_capture(overlay, trace, events, dot, shown, overlay_keep_going)
        logger.debug("NEXT smart cal: captured dot %d", dot)
        for ep, frames in captured:
            ep._next_smartcal_samples[dot] = [tuple(values) for _, *values in frames]
    overlay.send(CMD_END_PASS)
    overlay.wait_for(SIG_PASS_ENDED, overlay_keep_going)
    events.append((time.monotonic(), "end", None))
    unrested = unrested_dots(events)
    for ep in eye_processors:
        ep._next_smartcal_unrested = unrested


def unrested_dots(events) -> list:
    return sorted({dot for _, kind, dot in events if kind == "unrested"})


def _announce_result(results, overlay, notify: bool) -> None:
    from smartcal_report import headset_report

    if results and overlay_keep_going():
        applied = gaze_fit_applied(results)
        shown = announce(headset_report(results), applied, overlay_keep_going, overlay)
        if overlay is not None and not shown and notify and overlay_keep_going():
            notify_user("smartcal.applied" if applied else "smartcal.failed")


def _overlay_gaze_range(overlay_log):
    gaze_range = parse_overlay_gaze_range(overlay_log)
    if gaze_range is None:
        logger.warning("NEXT smart cal: the overlay did not report where it drew the dots. Not fitting.")
    else:
        logger.info("NEXT smart cal: overlay dots span +-%.1f deg yaw, %.1f..%.1f deg elevation.", *gaze_range[:3])
    return gaze_range


def _active_refinement():
    try:
        from next_stereo_model import current_coordinator

        return getattr(current_coordinator(), "refinement", None)
    except Exception:
        return None


@Async
def next_smartcal_overlay(
    eye_processors: list, settings, baseconfig, layout=NEXT_SMARTCAL_DOTS, *, notify: bool = False
) -> None:
    if not begin_overlay_run(OVERLAY_RUN_SMARTCAL):
        return
    overlay = None
    results = []
    events = []
    gaze_range = None
    trace = None
    finished = False
    started = time.monotonic()
    refinement = _active_refinement()
    try:
        with ExitStack() as session:
            overlay = session.enter_context(OverlaySession("interactive", *calibration_range_args()))
            session.callback(overlay.quit_interactive)
            for ep in eye_processors:
                ep._next_smartcal_samples = {}
                ep._next_smartcal_unrested = []
            trace = GazeTrace(eye_processors)
            if refinement is not None:
                refinement.suspend_gaze = True
                refinement.start_recording()
            try:
                _show_dots(overlay, trace, eye_processors, layout, events)
                passes = refinement.stop_recording() if refinement is not None else []
                overlay_log = overlay.log_text()
                gaze_range = _overlay_gaze_range(overlay_log)
            except OverlayStopped:
                logger.info("NEXT smart calibration stopped.")
                return
            if passes is None or gaze_range is None or not overlay_keep_going():
                return
            # On SteamVR release the backdrop before fitting, as usual. On
            # other Linux runtimes keep the existing session for the result.
            result_overlay = None
            if can_launch_toast(overlay_log):
                session.close()
            else:
                result_overlay = overlay
                logger.info("NEXT smart cal: reusing the interactive overlay for results; skipping the OpenVR toast.")
            if not overlay_keep_going():
                return
            if _fit_next_smartcal(eye_processors, baseconfig, settings, gaze_range, layout, results):
                try:
                    fit_session_gaze_refinement(
                        refinement, eye_processors, settings, baseconfig, passes, events, gaze_range, layout
                    )
                except Exception:
                    logger.exception("NEXT gaze refinement: fit failed; continuing without it")
                    settings.next_refine_gaze = None
                    try:
                        baseconfig.save()
                    except Exception:
                        logger.exception("NEXT gaze refinement: could not save the cleared refinement")
            finished = True
            if refinement is not None:
                refinement.suspend_gaze = False
            _announce_result(results, result_overlay, notify)
    except TimeoutError as e:
        logger.warning("NEXT smart calibration timed out (%s). See calibration-overlay.log.", e)
    except (OSError, struct.error) as e:
        logger.warning(
            "NEXT smart calibration overlay error (%s). Check the headset runtime and calibration-overlay.log.",
            e,
        )
        report_overlay_failure(e, overlay, notify)
    finally:
        if refinement is not None:
            refinement.suspend_gaze = False
            refinement.stop_recording()
        traces = trace.close() if trace is not None else {}
        if getattr(settings, "gui_NEXT_smartcal_recording", True):
            _save_recording_safely(traces, layout, gaze_range, settings, events, results, started)
        _publish_report(results, finished)
        end_overlay_run()


RECORDING_FORMAT = 2
RECORDINGS_KEPT = 20


def _eye_key(eye) -> str:
    return str(getattr(eye, "name", eye)).lower()


def save_recording(traces: dict, layout, gaze_range, settings, events: list, results: list, started: float):
    from utils.logging_utils import log_directory

    ended = next((at for at, kind, _ in events if kind == "end"), math.inf)
    traces = {_eye_key(eye): [f for f in frames if f[0] <= ended] for eye, frames in traces.items() if frames}
    traces = {eye: frames for eye, frames in traces.items() if frames}
    if not traces:
        return None
    recording = {
        "format": RECORDING_FORMAT,
        "layout": [list(dot) for dot in layout],
        "gaze_range": list(gaze_range) if gaze_range is not None else None,
        "limits": {
            "yaw": float(getattr(settings, "gui_gaze_yaw_max_deg", 40.0)),
            "up": float(getattr(settings, "gui_gaze_pitch_up_deg", 15.0)),
            "down": float(getattr(settings, "gui_gaze_pitch_down_deg", 40.0)),
        },
        "model_range": dict(zip(("yaw", "up", "down"), model_gaze_range_deg(settings))),
        "capture_window_s": NEXT_SMARTCAL_CAPTURE_WINDOW_S,
        "events": [[round(at - started, 4), kind, dot] for at, kind, dot in events],
        "eyes": {
            eye: [[round(at - started, 4), *(round(float(v), 5) for v in values)] for at, *values in frames]
            for eye, frames in traces.items()
        },
        "results": [{**asdict(result), "eye": _eye_key(result.eye)} for result in results],
    }
    folder = log_directory() / "smartcal"
    folder.mkdir(parents=True, exist_ok=True)
    path = folder / time.strftime("%Y%m%d-%H%M%S.json")
    path.write_text(json.dumps(recording, separators=(",", ":")), encoding="utf-8")
    for old in sorted(folder.glob("*.json"))[:-RECORDINGS_KEPT]:
        old.unlink(missing_ok=True)
    return path


def samples_from_recording(recording: dict, window_s: float | None = None) -> dict:
    if recording.get("format", 1) >= 2 and window_s is None:
        windows = []
        starts = {}
        for at, kind, dot in recording["events"]:
            if kind == "capture":
                starts[dot] = at
            elif kind == "captured" and dot in starts:
                windows.append((dot, starts[dot], at))
        return {
            eye: {dot: [tuple(values) for t, *values in frames if start <= t <= end] for dot, start, end in windows}
            for eye, frames in recording["eyes"].items()
        }
    window_s = recording["capture_window_s"] if window_s is None else window_s
    marks = [(at, kind, dot) for at, kind, dot in recording["events"] if kind in ("held", "end")]
    windows = [
        (dot, at, min(at + window_s, marks[i + 1][0] if i + 1 < len(marks) else math.inf))
        for i, (at, kind, dot) in enumerate(marks)
        if kind == "held"
    ]
    samples = {}
    for eye, frames in recording["eyes"].items():
        per_dot = samples.setdefault(eye, {})
        for dot, start, end in windows:
            per_dot[dot] = [tuple(values) for t, *values in frames if start <= t <= end]
    return samples


def _save_recording_safely(*args) -> None:
    try:
        path = save_recording(*args)
        if path is not None:
            logger.info("NEXT smart cal: run recorded to %s", path)
    except Exception:
        logger.exception("NEXT smart cal: could not record the run")


def _publish_report(results, finished: bool) -> None:
    try:
        from smartcal_report import log_report

        logger.info("NEXT smart cal report:\n%s", log_report(results, finished))
    except Exception:
        logger.exception("NEXT smart cal: could not build the calibration report")
