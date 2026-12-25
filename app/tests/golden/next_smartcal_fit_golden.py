"""Golden data for tests/next/test_smartcal_fit.cpp: the fits of eyetrackapp/next_smartcal.py.

Run from the repository: PYTHONPATH=eyetrackapp python app/tests/golden/next_smartcal_fit_golden.py
"""

import json
import math
from dataclasses import asdict
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock

import numpy as np

import next_smartcal as sc
from eye import EyeId

OUT = Path(__file__).parents[1] / "fixtures" / "next" / "smartcal_fit.json"
DOTS = sc.NEXT_SMARTCAL_DOTS
STAR = (
    (0.0, 0.8),
    (0.760845, 0.247214),
    (0.470228, -0.647214),
    (-0.470228, -0.647214),
    (-0.760845, 0.247214),
    (0.246870, 0.339787),
    (0.399444, -0.129787),
    (0.0, -0.42),
    (-0.399444, -0.129787),
    (-0.246870, 0.339787),
    (0.0, 0.0),
)
RANGE = (28.0, 17.0, -27.0, -1.0)
# Raw gaze recorded on the STAR dots of the default range
FUSED = [(-0.029, 0.328), (0.606, 0.019), (0.384, -0.492), (-0.443, -0.508), (-0.611, 0.114), (0.183, 0.065)]
FUSED += [(0.367, -0.127), (-0.017, -0.298), (-0.359, -0.149), (-0.244, 0.209), (0.007, -0.003)]
MONOCULAR = [(0.091, 0.099), (0.695, -0.020), (0.530, -0.542), (-0.214, -0.505), (-0.525, -0.025), (0.320, 0.074)]
MONOCULAR += [(0.408, -0.209), (0.009, -0.292), (-0.333, -0.152), (-0.064, 0.027), (0.031, 0.014)]


def linear(tan_x, tan_y, x=1.3, up=1.4, down=0.8, offset=(0.02, -0.03)):
    return x * tan_x + offset[0], (up if tan_y >= 0.0 else down) * tan_y + offset[1]


def saturating(tan_x, tan_y, x=0.9, y=0.9, gain=1.6):
    return x * math.tanh(gain * tan_x / x), y * math.tanh(gain * tan_y / y)


def turned(tan_x, tan_y, gain, roll=0.0, offset=(0.0, 0.0)):
    x, y = gain[0] * tan_x, gain[1] * tan_y
    c, s = math.cos(roll), math.sin(roll)
    return c * x - s * y + offset[0], s * x + c * y + offset[1]


def main():
    rng = np.random.default_rng(11)
    cases = []

    def case(
        name, raw, layout="dots", gaze_range=RANGE, noise=0.0, moved=None, scatter=0.0, current=None, variant="ETVR"
    ):
        dots = DOTS if layout == "dots" else STAR
        samples = {}
        for dot, (x, y) in raw.items():
            dx, dy = (moved or {}).get(dot, (0.0, 0.0))
            x, y = x + dx + rng.normal(0.0, noise), y + dy + rng.normal(0.0, noise)
            count = int(rng.integers(5, 9)) if scatter else 5
            samples[dot] = [
                [round(float(v), 6) for v in (x + sx, y + sy, 0.7 + lid, 0.45 + lid)]
                for sx, sy, lid in rng.normal(0.0, scatter, (count, 3))
            ]
            if scatter:
                samples[dot].append([round(x + 0.5, 6), round(y - 0.5, 6), 0.05, 0.5])  # a blink
        settings = SimpleNamespace(
            gui_NEXT_gaze_mode="fused", gui_NEXT_calib_lids_brows=True, gui_model_variant=variant
        )
        w, b = current or (None, None)
        eye = SimpleNamespace(
            eye_id=EyeId.LEFT,
            config=SimpleNamespace(),
            _next_smartcal_samples=samples,
            _next_smartcal_unrested=[1, 3],
            _next_smartcal_w=w,
            _next_smartcal_b=b,
            _next_smartcal_warp="angle" if current else None,
            _next_smartcal_lid_neutral=None,
            _next_smartcal_brow_neutral=None,
        )
        results = []
        medians = sc._dot_medians(eye, len(dots))
        tangents = sc.next_smartcal_dot_tangents(gaze_range, dots)
        steps = None
        if len(medians) >= 6:
            saturation = sc._choose_saturation(medians, tangents, dots, True)
            kept, dropped = sc._drop_inconsistent_dots(medians, tangents, dots, saturation)
            steps = {
                "saturation": saturation,
                "heldout": sc._heldout_errors_deg(medians, tangents, dots, saturation).tolist(),
                "kept": sorted(kept),
                "dropped": dropped,
            }
        sc._fit_next_smartcal([eye], Mock(), settings, gaze_range, dots, results)
        applied = sc.gaze_fit_applied(results)
        (result,) = results
        cases.append(
            {
                "name": name,
                "layout": layout,
                "range": gaze_range,
                "variant": variant,
                "current": current,
                "samples": samples,
                "steps": steps,
                "w": eye._next_smartcal_w if applied else None,
                "b": eye._next_smartcal_b if applied else None,
                "lid": eye._next_smartcal_lid_neutral,
                "brow": eye._next_smartcal_brow_neutral,
                "result": {**asdict(result), "eye": "left"},
            }
        )
        print(f"{name}: {result.outcome} {result.reason or ''} {result.full_fit or ''} dropped {result.dropped}")

    tangents = sc.next_smartcal_dot_tangents(RANGE, DOTS)
    star = sc.next_smartcal_dot_tangents(None, STAR)

    def all_dots(model, **kwargs):
        return {dot: model(*t, **kwargs) for dot, t in enumerate(tangents)}

    old = ([0.7, 0.05, -0.03, 0.9, 0.02, 0.8], [0.05, -0.08])
    case("exact", all_dots(linear))
    case("noisy", all_dots(linear), noise=0.02, scatter=0.01, current=old)
    case("very noisy", all_dots(linear), noise=0.06, scatter=0.02)
    case("saturating", all_dots(saturating))
    case("saturating per axis", all_dots(saturating, x=0.8, y=1.2), noise=0.004, scatter=0.003)
    case("recorded, fused", dict(enumerate(FUSED)), "star", sc.OVERLAY_GAZE_RANGE_DEFAULT)
    case("recorded, one eye", dict(enumerate(MONOCULAR)), "star", sc.OVERLAY_GAZE_RANGE_DEFAULT)
    case(
        "no centre dots", {d: r for d, r in all_dots(linear, up=0.9, down=0.9).items() if d not in (0, 17)}, noise=0.01
    )
    case("one bad dot", all_dots(linear), noise=0.01, moved={6: (0.4, 0.3)})
    case("three bad dots", all_dots(linear), noise=0.01, moved={2: (0.5, 0.1), 9: (0.3, -0.5), 14: (-0.4, 0.4)})
    case("a bad centre visit", all_dots(linear), noise=0.005, moved={0: (0.0, -0.35)})
    case("off centre", all_dots(linear, up=1.2, down=0.4, offset=(0.0, 0.2)))
    case("gain clamped", all_dots(linear, x=0.32, up=1.0, down=0.9), noise=0.002)
    case("few dots", {d: r for d, r in all_dots(linear).items() if d in (0, 2, 5, 7, 12, 17)}, noise=0.01)
    case("five dots", {d: r for d, r in all_dots(linear).items() if d in (0, 1, 3, 5, 7)}, noise=0.01)
    case("three dots", {d: r for d, r in all_dots(linear).items() if d in (0, 3, 11)})
    case("flat", all_dots(turned, gain=(1.1, 0.12)))
    case("turned and noisy", all_dots(turned, gain=(0.5, 0.75), roll=0.3), noise=0.15)
    case("weak and noisy", all_dots(turned, gain=(0.45, 0.25), roll=0.3), noise=0.13)
    case(
        "nothing below", {d: r for d, r in enumerate(FUSED) if STAR[d][1] >= 0.0}, "star", sc.OVERLAY_GAZE_RANGE_DEFAULT
    )
    case("mirrored", all_dots(turned, gain=(-0.8, 0.8)))
    case("another headset", all_dots(turned, gain=(1.0, 0.1), offset=(0.3, -0.3)), noise=0.03, variant="BSB")
    case("no gaze", {d: (0.3, -0.3) for d in range(len(DOTS))}, noise=0.05)
    case(
        "random", {d: tuple(rng.uniform(-0.6, 0.6, 2)) for d in range(len(STAR))}, "star", sc.OVERLAY_GAZE_RANGE_DEFAULT
    )

    chosen = {dot: linear(*t) for dot, t in enumerate(star)}
    noisy = {dot: tuple(np.add(raw, rng.normal(0.0, 0.03, 2)).tolist()) for dot, raw in chosen.items()}
    golden = {
        "star": STAR,
        "cases": cases,
        # Held-out errors where each fit chooses its own saturation
        "chosen": {
            "medians": noisy,
            "heldout": sc._heldout_errors_deg(noisy, star, STAR, None).tolist(),
        },
    }
    OUT.write_text(json.dumps(golden, separators=(",", ":")) + "\n", encoding="utf-8")
    print(OUT.stat().st_size, "bytes")


if __name__ == "__main__":
    main()
