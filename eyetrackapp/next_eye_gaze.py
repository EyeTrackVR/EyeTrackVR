# Copyright (c) 2026 EyeTrackVR <3
# LICENSE: Babble Software Distribution License 1.0

import math

import numpy as np

from eye import EyeId

GAZE_MODE_FUSED = "fused"
GAZE_MODE_INDEPENDENT = "independent"
GAZE_MODE_DOMINANT = "dominant"
GAZE_MODES = (GAZE_MODE_FUSED, GAZE_MODE_INDEPENDENT, GAZE_MODE_DOMINANT)
DOMINANT_EYES = ("left", "right")

LID_CLOSED = 0.15
LID_OPEN = 0.40
OFFSET_TAU_S = 0.3
SQUINT_HOLD_BELOW = 0.20
SQUINT_TRUST_ABOVE = 0.50
SQUINT_RELEASE_TAU_S = 1.5


def gaze_mode_from_settings(settings) -> str:
    mode = str(getattr(settings, "gui_NEXT_gaze_mode", GAZE_MODE_FUSED) or GAZE_MODE_FUSED).lower()
    return mode if mode in GAZE_MODES else GAZE_MODE_FUSED


def dominant_eye_from_settings(settings):
    side = str(getattr(settings, "gui_NEXT_dominant_eye", "left") or "left").lower()
    return EyeId.RIGHT if side == "right" else EyeId.LEFT


def select_eye_gaze(eye_gaze, eye_id, mode: str, dominant):
    source = dominant if mode == GAZE_MODE_DOMINANT else eye_id
    base = 2 if source == EyeId.RIGHT else 0
    return float(eye_gaze[base]), float(eye_gaze[base + 1])


def _smoothstep(edge0: float, edge1: float, x: float) -> float:
    t = min(1.0, max(0.0, (x - edge0) / (edge1 - edge0)))
    return t * t * (3.0 - 2.0 * t)


class SquintYHold:
    def __init__(self):
        self._held = None
        self._last_t = None

    def apply(self, y: float, openness: float, now: float) -> float:
        trust = _smoothstep(SQUINT_HOLD_BELOW, SQUINT_TRUST_ABOVE, openness)
        dt = 0.0 if self._last_t is None else max(0.0, now - self._last_t)
        self._last_t = now
        if self._held is None or trust >= 1.0:
            self._held = y
            return y
        self._held += (y - self._held) * (1.0 - math.exp(-dt / SQUINT_RELEASE_TAU_S))
        return self._held + trust * (y - self._held)


class PerEyeGaze:
    def __init__(self):
        self.offset = None
        self.last = None
        self._last_ts = None

    def reset(self) -> None:
        self.offset = None
        self.last = None
        self._last_ts = None

    def update(self, eye_gaze, valid_l: bool, valid_r: bool, lid_l: float, lid_r: float, now: float) -> np.ndarray:
        g = np.asarray(eye_gaze, dtype=np.float64)
        left, right = g[0:2].copy(), g[2:4].copy()
        dt = 0.0 if self._last_ts is None else min(1.0, max(0.0, now - self._last_ts))
        self._last_ts = now

        if not (valid_l or valid_r):
            if self.last is None:
                self.last = np.zeros(4, dtype=np.float32)
            return self.last.copy()

        rel_l = _smoothstep(LID_CLOSED, LID_OPEN, float(lid_l)) if valid_l else 0.0
        rel_r = _smoothstep(LID_CLOSED, LID_OPEN, float(lid_r)) if valid_r else 0.0
        if valid_l and valid_r and rel_l >= 1.0 and rel_r >= 1.0:
            diff = left - right
            if self.offset is None:
                self.offset = diff
            else:
                self.offset = self.offset + (diff - self.offset) * (1.0 - math.exp(-dt / OFFSET_TAU_S))

        top = max(rel_l, rel_r)
        if top > 0.0:
            rel_l, rel_r = rel_l / top, rel_r / top
        else:
            rel_l, rel_r = float(valid_l), float(valid_r)
        offset = self.offset if self.offset is not None else np.zeros(2)
        out_l = rel_l * left + (1.0 - rel_l) * (right + offset)
        out_r = rel_r * right + (1.0 - rel_r) * (left - offset)
        self.last = np.clip(np.concatenate((out_l, out_r)), -2.5, 2.5).astype(np.float32)
        return self.last.copy()
