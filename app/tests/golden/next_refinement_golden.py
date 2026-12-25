"""Golden data for tests/next/test_next_refinement.cpp: fits and corrections of eyetrackapp/next_refinement.py.

Run from the repository: PYTHONPATH=eyetrackapp python app/tests/golden/next_refinement_golden.py
The inputs are drawn by rule (Draw here and in the test), so only the results are stored.
"""

import base64
import json
import struct
import zlib
from pathlib import Path

import numpy as np

import next_refinement as nr

OUT = Path(__file__).parents[1] / "fixtures" / "next" / "refinement.json"
DOTS = [(0, 0), (-0.475, 0), (-0.35, 0.35), (0, 0.475), (0.35, 0.35), (0.475, 0), (0.35, -0.35), (0, -0.475)]
DOTS += [
    (-0.35, -0.35),
    (-0.95, 0),
    (0, 0.95),
    (0.95, 0),
    (0, -0.95),
    (-0.4, 0.9),
    (0.4, 0.9),
    (0.4, -0.9),
    (-0.4, -0.9),
]
D, C, H, W = 40, 24, 6, 5
M64 = (1 << 64) - 1


class Draw:
    """SplitMix64: value i depends only on the seed and i."""

    def __init__(self, seed):
        self.state = seed

    def uniform(self, *shape):
        n = int(np.prod(shape))
        with np.errstate(over="ignore"):
            x = np.uint64(self.state) + np.arange(1, n + 1, dtype=np.uint64) * np.uint64(0x9E3779B97F4A7C15)
            self.state = (self.state + n * 0x9E3779B97F4A7C15) & M64
            x = (x ^ (x >> np.uint64(30))) * np.uint64(0xBF58476D1CE4E5B9)
            x = (x ^ (x >> np.uint64(27))) * np.uint64(0x94D049BB133111EB)
            x ^= x >> np.uint64(31)
        return ((x >> np.uint64(11)).astype(np.float64) * 2.0**-53).reshape(shape)

    def noise(self, *shape):
        u = self.uniform(*shape, 4)
        return u[..., 0] + u[..., 1] + u[..., 2] + u[..., 3] - 2.0


def capture(draw, dots, per):
    """Per frame: true z, model z, features, taps. The model's error shows in both the features and the taps."""
    mix = Draw(77)
    proj, chan = mix.noise(3, 2 * D), mix.noise(C, 3)
    yy, xx = np.mgrid[0:H, 0:W]
    out = []
    for dot in dots:
        for _ in range(per):
            t = np.asarray(dot, dtype=np.float64) + 0.03 * draw.noise(2)
            lid, slip = draw.uniform(1)[0], draw.noise(1)[0]
            z = np.array([t[0] * (1 + 0.3 * t[1]) + 0.1 * slip, t[1] + 0.3 * t[0] * t[0] - 0.6 * lid - 0.05 * slip])
            f = t[0] * proj[0] + t[1] * proj[1] + slip * proj[2] + draw.noise(2 * D)
            px, py = (t[0] + 1.1) / 2.2 * (W - 1), (1.1 - t[1]) / 2.2 * (H - 1)
            blob = np.exp(-((xx - px) ** 2 + (yy - py) ** 2) / 1.5)
            band = 1 / (1 + np.exp((yy - lid * (H - 1)) * 2.0))
            tap = chan[:, 0, None, None] * blob + chan[:, 1, None, None] * band + 0.3 * chan[:, 2, None, None]
            tap = tap + 0.1 * draw.noise(2, C, H, W)
            out.append((np.asarray(dot, dtype=np.float64), z, f.astype(np.float32), tap.astype(np.float32)))
    return out


def vec_of(z, lids=(0.8, 0.8)):
    g = np.tanh(z)
    return np.r_[0.5, lids[0], 0.0, 0.5, lids[1], 0.0, g, g, g]


def record(z, f, tap, lids=(0.8, 0.8), valid=(True, True)):
    return nr.PassRecord(0.0, vec_of(z, lids), f.reshape(2, D).astype(np.float64), *valid, None, tap.astype(np.float16))


def report(r):
    names = ("kind", "loto_none", "loto_l1", "alpha", "frames", "targets", "cv_base", "cv_l3")
    return {name: getattr(r, name) for name in names}


def same_sign_eigh(a, _eigh=np.linalg.eigh):
    """LAPACK leaves the sign of a direction open; the C++ app makes its largest part positive."""
    vals, vecs = _eigh(a)
    return vals, vecs * np.sign(vecs[np.abs(vecs).argmax(0), np.arange(vecs.shape[1])])


def gaze_golden():
    frames = {}
    for i, (_, z, f, tap) in enumerate(capture(Draw(57), DOTS, 12)):
        # Some frames that must not count: an eye closed or absent
        lids = (0.8, 0.1) if i % 12 == 3 else (0.8, 0.8)
        valid = (i % 12 != 6, True)
        frames.setdefault(i // 12, []).append(record(z, f, tap, lids, valid))
    targets = {dot: np.tanh(np.asarray(DOTS[dot], dtype=np.float64)) for dot in frames if dot != 7}
    # A second visit to the centre
    frames[20], targets[20] = [record(z, f, tap) for _, z, f, tap in capture(Draw(2), DOTS[:1], 8)], targets[0]
    state, reports = nr.fit_gaze_refinement(frames, targets, nr.GAZE_SLOTS, "NEXT_TEST.onnx", D, (C, H, W))
    refined = []
    for i, (_, z, f, tap) in enumerate(capture(Draw(3), [(0.2, 0.2), (-0.6, -0.2), (0.6, 0.5), (1.6, -1.4)], 3)):
        for valid in ((True, True), (True, False), (False, True)):
            refined.append(state.apply(vec_of(z), f.reshape(2, D), *valid, tap)[6:].tolist())
        refined.append(state.apply(vec_of(z), f.reshape(2, D), True, True)[6:].tolist())
    return {
        "reports": {k: report(v) for k, v in reports.items()},
        "payload": state.to_payload(),
        "refined": refined,
    }


def old_payload():
    """Version 2, from before the held ranges."""
    parts = [
        nr._HEADER.pack(nr._MAGIC, 2, bytes.fromhex(nr.model_key("NEXT_TEST.onnx")), 4, 0, 0, 0, 1),
        nr._SLOT.pack(0, 1, 0),
    ]
    for a in (
        [[-0.5, 0.0], [0.0, -0.5]],
        [0.1, -0.2],
        np.full((8, 2), 0.01),
        np.zeros(8),
        np.ones(8),
        [nr.MAX_GAZE_DZ],
    ):
        nr._put(parts, a)
    body = b"".join(parts)
    return base64.b64encode(body + struct.pack("<I", zlib.crc32(body))).decode("ascii")


def l1_golden(per, dim, signal):
    rows = capture(Draw(10 + per), DOTS, per)
    target = np.array([r[0] for r in rows])
    z = np.array([r[1] for r in rows])
    f = np.array([r[2] for r in rows], dtype=np.float64)[:, :dim]
    if not signal:
        z = target + 0.03 * Draw(5).noise(len(rows), 2)
        f = Draw(6).noise(len(rows), dim)
    adapter, _, rep = nr.fit_gaze_slot(z, target, np.repeat(np.arange(len(DOTS)), per), f)
    points = [0, len(rows) // 2, len(rows) - 1]
    deltas = None if adapter is None else [adapter.delta(1.5 * z[i], 2.0 * f[i]).tolist() for i in points]
    return {"per": per, "dim": dim, "signal": signal, "report": report(rep), "deltas": deltas}


def expression_golden():
    draw = Draw(4)
    steps = {}
    for step in (nr.STEP_NEUTRAL, nr.STEP_CLOSED, nr.STEP_PUPIL_BRIGHT, nr.STEP_PUPIL_DIM):
        for i in range(24):
            n = draw.noise(8)
            gaze = 0.3 * n[:2] if step == nr.STEP_NEUTRAL else np.zeros(2)
            closed = step == nr.STEP_CLOSED or i % 6 == 5
            lids = (0.06, 0.5) if closed else (0.62 + 0.1 * min(gaze[1], 0.0), 0.7 - 0.05 * gaze[0])
            vec = np.r_[
                0.42 + 0.02 * n[2], lids[0] + 0.02 * n[3], 0.1, 0.58 + 0.02 * n[4], lids[1] + 0.02 * n[5], 0.2, gaze
            ]
            pupil = {nr.STEP_PUPIL_BRIGHT: 0.3, nr.STEP_PUPIL_DIM: 0.62}.get(step, 0.5) + 0.02 * n[6:8]
            steps.setdefault(step, []).append(nr.PassRecord(0.0, vec, None, i != 7, True, pupil))
    state = nr.fit_expression_refinement(steps, "NEXT_TEST.onnx", D)
    applied = []
    for name in ("l", "r"):
        for brow, lid, x, y in [
            (0.42, 0.62, 0, 0),
            (0.0, 0.05, 0.1, -0.3),
            (0.9, 0.95, -2.0, 1.0),
            (0.6, 0.4, 0.2, 0.2),
        ]:
            eye = state.eyes[name]
            pupils = [eye.apply_pupil(p, True, lid) for p in (0.2, 0.45, 0.7)]
            applied.append([*eye.apply(brow, lid, 0.1, (x, y)), *pupils])
    return {"state": state.to_dict(), "applied": applied}


if __name__ == "__main__":
    np.linalg.eigh = same_sign_eigh
    golden = {
        "gaze": gaze_golden(),
        "old_payload": old_payload(),
        "l1": [l1_golden(3, 2 * D, True), l1_golden(12, 30, True), l1_golden(6, 2 * D, False)],
        "expression": expression_golden(),
    }
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(golden, separators=(",", ":")) + "\n", encoding="utf-8")
