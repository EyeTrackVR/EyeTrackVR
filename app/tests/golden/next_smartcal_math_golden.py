"""Golden data for tests/next/test_smartcal_math.cpp: the mapping functions of eyetrackapp/next_smartcal.py.

Run from the repository: PYTHONPATH=eyetrackapp python app/tests/golden/next_smartcal_math_golden.py
"""

import json
from pathlib import Path
from types import SimpleNamespace

import numpy as np

import next_smartcal as sc

OUT = Path(__file__).parents[1] / "fixtures" / "next" / "smartcal_math.json"
SETTINGS = {"gui_gaze_yaw_max_deg": 35.0, "gui_gaze_pitch_up_deg": 18.0, "gui_gaze_pitch_down_deg": 95.0}
RAW = [(0.0, 0.0), (0.31, -0.42), (-0.93, 0.88), (1.2, -1.1)]


def case(w, b, warp, settings):
    angle = warp == sc.SMARTCAL_SPACE_ANGLE
    eye = SimpleNamespace(_next_smartcal_w=w, _next_smartcal_b=b, _next_smartcal_warp=warp)
    cw, cb, clamped = (sc._clamp_angle_transform if angle else sc.clamp_next_smartcal_transform)(w, b)
    return {
        "w": w,
        "b": b,
        "warp": warp,
        "tangents": [sc.current_gaze_tangents(eye, *raw, settings) for raw in RAW],
        "gaze": [sc.next_smartcal_gaze(w, b, warp, *raw, settings) for raw in RAW],
        "sane": sc.next_smartcal_transform_is_sane(w, b, warp),
        "in_bounds": sc._curve_stays_in_bounds(w, b) if angle else None,
        "clamped": [cw, cb] if clamped else None,
    }


def main():
    rng = np.random.default_rng(0)
    settings = SimpleNamespace(gui_model_variant="BSB LARGE", **SETTINGS)
    cases = []
    for i in range(60):
        gain = rng.choice([0.05, 0.5, 1.0, 2.0, 5.0], p=[0.05, 0.3, 0.35, 0.2, 0.1])
        x, y, up = gain * rng.uniform(0.6, 1.4, 3)
        turn = 0.3 * gain * rng.normal(size=2)
        b = (0.4 * gain * rng.normal(size=2)).tolist()
        if i % 3 == 0:
            cases.append(case([x, turn[0], turn[1], y], b, "atanh" if i % 2 else None, settings))
            continue
        w = [x, turn[0], turn[1], y, 0.2 * rng.normal(), up]
        if i % 3 == 2:
            w += [float(v) for v in rng.choice([0.0, 0.8, 0.9, 1.2], 2)]
        cases.append(case([float(v) for v in w], b, sc.SMARTCAL_SPACE_ANGLE, settings))
    golden = {
        "settings": {**SETTINGS, "gui_model_variant": "BSB LARGE"},
        "raw": RAW,
        "uncalibrated": [sc.model_gaze_to_tangents(*raw, settings) for raw in RAW],
        "cases": cases,
        "saturation": [
            [v, s, sc._desaturate(v, s), sc._resaturate(v, s)]
            for s in (0.0, 0.8, 1.2)
            for v in (-3.0, -0.7, 0.1, 0.75, 1.0)
        ],
        "dots": sc.next_smartcal_dot_tangents((25.0, 12.0, -33.0, -2.0)),
    }
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(golden, separators=(",", ":")) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
