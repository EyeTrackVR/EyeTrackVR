"""Writes app/src/test/resources/golden.json: what the desktop app's Python
gives for fixed inputs, which the Quest app's unit tests (app/src/test) must
reproduce. Run from the repo root after changing next_smartcal.py,
gaze_capture.py, next_refinement.py, next_smooth.py, quest_link.py or
quest_stream.py:

    python native/quest_app/tools/make_golden.py
"""

import base64
import json
import math
import sys
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock

import cv2
import numpy as np

ROOT = Path(__file__).resolve().parents[3]
sys.path[:0] = [str(ROOT), str(ROOT / "eyetrackapp")]

import gaze_capture  # noqa: E402
import next_refinement as nr  # noqa: E402
import tests.test_next_smartcal as real  # noqa: E402  (its recorded captures)
import next_smartcal as sc  # noqa: E402
import quest_link  # noqa: E402
from eye import EyeId  # noqa: E402
from next_smooth import Smoother  # noqa: E402
from pythonosc.osc_message_builder import OscMessageBuilder  # noqa: E402

OUT = ROOT / "native/quest_app/app/src/test/resources/golden.json"
MODEL = "NEXT_ETVR_121026.onnx"
SETTINGS = SimpleNamespace(
    gui_NEXT_gaze_mode="fused",
    gui_NEXT_calib_lids_brows=True,
    gui_gaze_yaw_max_deg=40.0,
    gui_gaze_pitch_up_deg=15.0,
    gui_gaze_pitch_down_deg=40.0,
)
NARROW = (25.0169, 14.0362, -32.3474, 0.0)
GAZE_RANGE_LINE = (
    "[INFO] Gaze range: centre=(0, 0) m (0° elev)  ±1.73205 m (±30°) x +0.803848/-2.5173 m "
    "(15°..-40° elev)  coverage=0.7  cap=30° lat/15° up/40° down  lens-polygons=yes  ellipse-scale=1"
)
NARROW_LINE = (
    "[INFO] Gaze range: centre=(0, 0) m (0° elev)  ±1.4 m (±25.0169°) x +0.75/-1.9 m "
    "(14.0362°..-32.3474° elev)  coverage=0.7  cap=30° lat/15° up/40° down"
)


def num(value):
    """JSON has no NaN or infinity."""
    if value is None:
        return None
    value = float(value)
    return value if math.isfinite(value) else None


# ── Smart Calib fits ─────────────────────────────────────────────────────────


def linear(gain=(1.3, 1.4, 0.8), offset=(0.02, -0.03), roll=0.0):
    def model(tx, ty):
        x, y = gain[0] * tx, (gain[1] if ty >= 0 else gain[2]) * ty
        c, s = math.cos(roll), math.sin(roll)
        return c * x - s * y + offset[0], s * x + c * y + offset[1]

    return model


def saturating(ceiling=0.9, gain=1.6):
    return lambda tx, ty: tuple(ceiling * math.tanh(gain * v / ceiling) for v in (tx, ty))


def camera(gain=(1.0, 1.0), roll=0.0, offset=(0.0, 0.0)):
    def model(tx, ty):
        x, y = sc.smartcal_tangents_to_gaze(tx, ty, SETTINGS)
        x, y = gain[0] * x, gain[1] * y
        c, s = math.cos(roll), math.sin(roll)
        return c * x - s * y + offset[0], s * x + c * y + offset[1]

    return model


def samples_for(model, rng, gaze_range=None, noise=0.004, lost=(), stray=None, lid=0.8, brow=0.45, blinks=True):
    tangents = sc.next_smartcal_dot_tangents(gaze_range)
    samples = {}
    for dot, (tx, ty) in enumerate(tangents):
        if dot in lost:
            samples[dot] = []
            continue
        x, y = model(tx, ty)
        if stray and dot in stray:
            x, y = x + stray[dot][0], y + stray[dot][1]
        rows = []
        for i in range(int(rng.integers(6, 9))):
            rows.append(
                [
                    x + rng.normal(0, noise),
                    y + rng.normal(0, noise),
                    lid + rng.normal(0, 0.01),
                    brow + rng.normal(0, 0.01),
                ]
            )
        if blinks and rng.random() < 0.3:
            rows.append([rng.uniform(-1, 1), rng.uniform(-1, 1), 0.03, brow])
        samples[dot] = [[round(float(v), 5) for v in row] for row in rows]
    return samples


def run_fit(name, samples, gaze_range=None, current=None, unrested=(), layout=None):
    ep = SimpleNamespace(
        eye_id=EyeId.LEFT,
        _next_smartcal_samples={dot: [tuple(row) for row in rows] for dot, rows in samples.items()},
        _next_smartcal_unrested=list(unrested),
        config=SimpleNamespace(),
        _next_smartcal_w=None if current is None else list(current[0]),
        _next_smartcal_b=None if current is None else list(current[1]),
        _next_smartcal_warp=None if current is None else sc.SMARTCAL_SPACE_ANGLE,
    )
    before = ep._next_smartcal_w
    results = []
    sc._fit_next_smartcal([ep], Mock(), SETTINGS, gaze_range, layout or sc.NEXT_SMARTCAL_DOTS, results)
    r = results[0]
    saved = ep._next_smartcal_w is not before
    fit = (list(map(float, ep._next_smartcal_w)), list(map(float, ep._next_smartcal_b))) if saved else None
    gaze = []
    if fit:
        for x, y in [(0, 0), (0.3, 0.2), (-0.5, -0.4), (0.85, 0.1), (-0.2, 0.7), (0.95, -0.95), (-1, 1)]:
            gaze.append([x, y, *map(float, sc.next_smartcal_gaze(*fit, sc.SMARTCAL_SPACE_ANGLE, x, y, SETTINGS))])
    case = {
        "name": name,
        "range": None if gaze_range is None else list(gaze_range),
        "layout": layout and [list(d) for d in layout],
        "unrested": list(unrested),
        "current": None if current is None else {"w": list(current[0]), "b": list(current[1])},
        "samples": {str(dot): rows for dot, rows in samples.items()},
        "expect": {
            "outcome": r.outcome,
            "reason": r.reason,
            "dots_used": r.dots_used,
            "dropped": [[int(d), num(e)] for d, e in r.dropped],
            "unrested": [int(d) for d in r.unrested],
            "fit_error": num(r.fit_error),
            "heldout_mean": num(r.heldout_mean),
            "heldout_worst": num(r.heldout_worst),
            "current_mean": num(r.current_mean),
            "full_fit": r.full_fit,
            "w": fit and fit[0],
            "b": fit and fit[1],
            "lid": num(getattr(ep.config, "next_smartcal_lid_neutral", None)),
            "brow": num(getattr(ep.config, "next_smartcal_brow_neutral", None)),
            "gaze": gaze,
        },
    }
    return case, fit


def smartcal_cases():
    rng = np.random.default_rng(20261206)
    cases = []

    def add(name, samples, **kw):
        case, fit = run_fit(name, samples, **kw)
        cases.append(case)
        return fit

    clean = add("clean", samples_for(linear(), rng))
    add("narrow range", samples_for(linear(), rng, NARROW), gaze_range=NARROW)
    add("saturating", samples_for(saturating(), rng))
    add("saturating one axis", samples_for(lambda tx, ty: (saturating()(tx, ty)[0], linear()(tx, ty)[1]), rng))
    add("stray dot dropped", samples_for(linear(), rng, stray={11: (0.35, -0.3)}))
    add("two stray dots", samples_for(linear(), rng, stray={4: (-0.3, 0.25), 13: (0.3, 0.3)}))
    add("lost outer ring", samples_for(linear(), rng, lost=range(9, 17)))
    add("too few dots", samples_for(linear(), rng, lost=range(4, 18)))
    add("nothing below", samples_for(linear(), rng, lost=(6, 7, 8, 12, 15, 16)))
    add("no spread", samples_for(lambda tx, ty: (0.01 * tx, 0.01 * ty), rng))
    add("inconsistent", samples_for(lambda tx, ty: (math.sin(9 * ty) * 0.5, math.cos(7 * tx) * 0.5), rng))
    add("unrested dots", samples_for(linear(), rng, noise=0.01), unrested=(3, 9, 14))
    add("low resting lid", samples_for(linear(), rng, lid=0.2, blinks=False))
    add("lid out of bounds", samples_for(linear(), rng, lid=0.05, brow=0.99, blinks=False))
    add("poor camera", samples_for(camera((0.45, 0.4), 0.3, (0.15, -0.1)), rng, noise=0.05))
    add(
        "poor camera lost dots",
        samples_for(camera((0.5, 0.35), -0.25, (-0.1, 0.12)), rng, noise=0.06, lost=(9, 12, 15)),
    )
    add("upside down", samples_for(camera((1.0, -1.0)), rng))
    add("huge gain", samples_for(linear((6.0, 6.0, 6.0)), rng))
    add("big offset", samples_for(linear(offset=(0.45, -0.4)), rng))
    # A calibration in use: a noisier run does not replace it, a different face does.
    add("noisier than current", samples_for(linear(), rng, noise=0.05), current=clean)
    replaced = add("replaced", samples_for(linear((0.9, 1.0, 1.1), (-0.05, 0.08)), rng), current=clean)
    add(
        "current reads nothing",
        samples_for(linear(), rng),
        current=([1e-6, 0, 0, 1e-6, 0, 0, 0, 0][: len(clean[0])], [0.0, 0.0]),
    )
    add("already right", samples_for(camera(), rng, noise=0.02))
    add("vertical gain past the clamp", samples_for(camera((1.0, 0.15)), rng, noise=0.0))
    add("compressed rolled noisy", samples_for(camera((0.4, 0.2), 0.3), rng, noise=0.1))
    add("frozen tracking", samples_for(lambda tx, ty: (0.3, -0.3), rng, noise=0.05))
    # Two real runs (Quest 3, one person) on the overlay's old dot table.
    for name, capture in (("real fused", real.FUSED_CAPTURE), ("real monocular", real.MONOCULAR_CAPTURE)):
        held = {dot: [[x, y, 0.75, 0.5]] * 8 for dot, (x, y) in enumerate(capture)}
        add(name, held, layout=real.FINETUNE_DOTS)
        below = [dot for dot, (_, y) in enumerate(real.FINETUNE_DOTS) if y < 0.0]
        add(name + " nothing below", {d: r for d, r in held.items() if d not in below}, layout=real.FINETUNE_DOTS)
    for i in range(14):
        model = (
            camera((rng.uniform(0.3, 1.2), rng.uniform(0.3, 1.2)), rng.uniform(-0.4, 0.4), rng.uniform(-0.2, 0.2, 2))
            if i % 3 == 0
            else saturating(rng.uniform(0.75, 1.3), rng.uniform(0.9, 2.2))
            if i % 3 == 1
            else linear(rng.uniform(0.5, 2.5, 3), rng.uniform(-0.2, 0.2, 2), rng.uniform(-0.3, 0.3))
        )
        lost = [int(d) for d in rng.choice(18, int(rng.integers(0, 6)), replace=False)]
        stray = {
            int(d): tuple(rng.uniform(-0.4, 0.4, 2)) for d in rng.choice(18, int(rng.integers(0, 3)), replace=False)
        }
        gaze_range = NARROW if i % 4 == 0 else None
        add(
            f"random {i}",
            samples_for(model, rng, gaze_range, noise=float(rng.choice([0.003, 0.02, 0.06])), lost=lost, stray=stray),
            gaze_range=gaze_range,
            current=clean if i % 5 == 0 else None,
            unrested=[int(d) for d in rng.choice(18, int(rng.integers(0, 4)), replace=False)],
        )
    return cases, clean, replaced


def smartcal_functions(clean):
    rng = np.random.default_rng(7)
    sane = []
    for _ in range(40):
        w = [float(v * rng.choice([0.05, 0.5, 1, 1, 1, 2, 6])) for v in clean[0]]
        b = [float(v + rng.choice([0, 0, 0.2, 2.0])) for v in clean[1]]
        sane.append({"w": w, "b": b, "sane": bool(sc.next_smartcal_transform_is_sane(w, b, sc.SMARTCAL_SPACE_ANGLE))})
    logs = [
        GAZE_RANGE_LINE,
        NARROW_LINE,
        GAZE_RANGE_LINE + "\n" + NARROW_LINE,
        GAZE_RANGE_LINE.replace("°", "�"),
        GAZE_RANGE_LINE.replace("°", ""),
        "",
        "[INFO] Gaze range: none",
        "[INFO] Done",
    ]
    return {
        "dots": [list(d) for d in sc.NEXT_SMARTCAL_DOTS],
        "parse": [
            {"log": log, "range": (lambda r: None if r is None else list(r))(sc.parse_overlay_gaze_range(log))}
            for log in logs
        ],
        "tangents": [
            {"range": r and list(r), "tangents": [list(map(float, t)) for t in sc.next_smartcal_dot_tangents(r)]}
            for r in (None, NARROW)
        ],
        "sane": sane,
        "neutral": [
            [v, n, t, float(sc.next_smartcal_neutral_apply(v, n, t))]
            for t in (0.75, 0.5)
            for n in (None, 0.2, 0.5, 0.8, 0.95)
            for v in (0.0, 0.1, 0.3, 0.5, 0.75, 0.9, 1.0)
        ],
        "range_args": [
            {"args": sc.calibration_range_args()},
        ],
        "tangents_to_gaze": [
            [
                tx,
                ty,
                *map(float, sc.smartcal_tangents_to_gaze(tx, ty, SETTINGS)),
                *map(float, sc.smartcal_gaze_to_tangents(tx, ty, SETTINGS)),
            ]
            for tx, ty in [(0.0, 0.0), (0.3, 0.2), (-0.5, -0.6), (1.0, -1.0)]
        ],
    }


# ── Gaze refinement ────────────────────────────────────────────────────────────


def refine_passes(rng, fits, d, per_dot=(5, 8), already_right=False, blind=False, right_eye=True, dots=None):
    """A Smart Calib run's passes of a model whose gaze is pulled about by
    something its features carry: ({dot: [PassRecord]}, events, probe passes)."""
    tangents = sc.next_smartcal_dot_tangents(None)
    mix = [rng.normal(size=(5, d)) for _ in (0, 1)]  # true gaze, the pull and a constant, as features
    bend = rng.normal(0, 0.35, (2, 2))

    def one(t, z_true, hidden, blink=False, absent=None):
        pull = hidden + rng.normal(0, 0.1, 2)
        off = np.zeros(2) if already_right else pull @ bend + 0.25 * z_true
        vec = np.zeros(12)
        vec[[0, 3]] = 0.5
        vec[[1, 4]] = 0.05 if blink else 0.8 + rng.normal(0, 0.01, 2)
        vec[[2, 5]] = 0.05
        vec[6:8] = np.tanh(z_true + off + rng.normal(0, 0.01, 2))
        vec[8:10] = np.tanh(z_true + off + (0.05, -0.04) + rng.normal(0, 0.015, 2))
        vec[10:12] = np.tanh(z_true + 1.2 * off + (-0.04, 0.05) + rng.normal(0, 0.015, 2))
        feat = np.stack([np.r_[z_true, pull, 1.0] @ mix[eye] + rng.normal(0, 0.05, d) for eye in (0, 1)])
        if blind:  # features that say nothing about the gaze
            feat = rng.normal(0, 1, (2, d))
        valid = [absent != 0, absent != 1 and right_eye]
        for eye in (0, 1):
            if not valid[eye]:  # what a black picture reads
                vec[3 * eye : 3 * eye + 3] = 0.0
                feat[eye] = rng.normal(0, 0.02, d)
        feat = np.round(feat, 4).astype(np.float32).astype(np.float64)
        return nr.PassRecord(t, np.round(vec, 5), feat, valid[0], valid[1])

    frames, events, t = {}, [], 100.0
    for dot, tangent in enumerate(tangents):
        if dots is not None and dot not in dots:
            continue
        wanted = [
            nr.invert_mapping(
                lambda x, y, f=fit: sc.next_smartcal_apply(f[0], f[1], sc.SMARTCAL_SPACE_ANGLE, x, y), tangent, (0, 0)
            )
            for fit in fits
            if fit
        ]
        z_true = nr.pre_tanh(np.mean(wanted, axis=0))
        hidden = rng.normal(0, 1, 2)
        events.append((round(t - 0.001, 4), "capture", dot))
        rows = []
        for _ in range(int(rng.integers(*per_dot))):
            t = round(t + 0.011, 4)
            r = rng.random()
            rows.append(
                one(t, z_true, hidden, blink=r < 0.06, absent=int(rng.integers(0, 2)) if 0.06 <= r < 0.12 else None)
            )
        events.append((round(t + 0.001, 4), "captured", dot))
        frames[dot] = rows
        t = round(t + 0.4, 4)
    probes = []
    for i in range(16):
        # Some well past the dots, where the correction is held to what the run covered.
        z_true = rng.uniform(-0.5, 0.5, 2) * (4.0 if i % 4 == 3 else 1.0)
        probe = one(
            0.0, z_true, rng.normal(0, 3.0 if i % 5 == 4 else 1.0, 2), absent=(None, 0, 1)[i % 3] if i % 2 else None
        )
        if i == 7:
            probe.vec[6:8] = (0.99995, -1.0)  # a saturated model gaze
        probes.append(probe)
    return frames, events, probes


def pass_json(fr):
    # The features were rounded before they became float32, so 4 places name them exactly.
    return [
        fr.t,
        bool(fr.valid_l),
        bool(fr.valid_r),
        [float(v) for v in fr.vec],
        [round(float(v), 4) for v in fr.feat.ravel()],
    ]


def refine_case(name, rng, fits, d, **kw):
    frames, events, probes = refine_passes(rng, fits, d, **kw)
    eyes = [
        SimpleNamespace(
            eye_id=eye_id,
            _next_smartcal_w=list(fit[0]),
            _next_smartcal_b=list(fit[1]),
            _next_smartcal_warp=sc.SMARTCAL_SPACE_ANGLE,
        )
        for eye_id, fit in zip((EyeId.LEFT, EyeId.RIGHT), fits)
        if fit
    ]
    settings = SimpleNamespace(**vars(SETTINGS), next_refine_gaze="an older one")
    seen = {"targets": {}, "reports": {}}
    real_fit = sc.fit_gaze_refinement

    def spy(dot_frames, targets, *rest):
        seen["targets"] = targets
        state, seen["reports"] = real_fit(dot_frames, targets, *rest)
        return state, seen["reports"]

    sc.fit_gaze_refinement = spy
    try:
        state = sc.fit_session_gaze_refinement(
            SimpleNamespace(model=MODEL, feat_dim=d, tap_shape=None),
            eyes,
            settings,
            Mock(),
            [fr for rows in frames.values() for fr in rows],
            events,
            None,
            sc.NEXT_SMARTCAL_DOTS,
        )
    finally:
        sc.fit_gaze_refinement = real_fit
    assert settings.next_refine_gaze == (None if state is None else state.to_payload())
    reports = []
    for slot in nr.GAZE_SLOTS:
        r = seen["reports"].get(slot)
        l1 = None if state is None else state.slots.get(slot)
        reports.append(
            r
            and {
                "kind": r.kind,
                "heldout_none": num(r.loto_none),
                "heldout": num(r.loto_l1),
                "alpha": num(r.alpha),
                "frames": r.frames,
                "dots": r.targets,
                "a": l1 and [float(v) for v in l1.A.ravel()],
                "b": l1 and [float(v) for v in l1.b],
                "x_range": l1 and [float(v) for v in l1.x_range.ravel()],
                "f_range": l1 and [float(v) for v in l1.f_range.ravel()],
            }
        )
    return {
        "name": name,
        "feat_dim": d,
        "fits": [fit and {"w": list(fit[0]), "b": list(fit[1])} for fit in fits],
        "frames": {str(dot): [pass_json(fr) for fr in rows] for dot, rows in frames.items()},
        "expect": {
            "targets": {str(dot): [float(v) for v in target] for dot, target in seen["targets"].items()},
            "reports": reports,
            "payload": settings.next_refine_gaze,
            "probes": [
                pass_json(fr) + [[float(v) for v in state.apply(fr.vec, fr.feat, fr.valid_l, fr.valid_r)]]
                for fr in (probes if state is not None else [])
            ],
        },
    }


def refine_cases(clean, other):
    rng = np.random.default_rng(20261210)
    return [
        # 128 features for the pair, more than there are passes; 64 for one eye, fewer.
        refine_case("both eyes", rng, (clean, other), 64),
        refine_case("one calibrated eye", rng, (clean, None), 20, per_dot=(9, 14)),
        refine_case("already right", rng, (clean, other), 20, already_right=True),
        refine_case("nothing to learn", rng, (clean, other), 20, already_right=True, blind=True),
        refine_case("one camera", rng, (clean, None), 20, right_eye=False),
        refine_case("few dots", rng, (clean, other), 20, dots=(0, 3, 9, 11)),
    ]


# ── Gaze capture ─────────────────────────────────────────────────────────────


class FakeTime:
    def __init__(self):
        self.t = 100.0

    def monotonic(self):
        return self.t

    def sleep(self, seconds):
        self.t += seconds


def capture_cases():
    rng = np.random.default_rng(11)
    lids = [
        [round(float(v), 4) for v in rng.uniform(lo, hi, n)]
        for lo, hi, n in [(0.6, 0.9, 40), (0.1, 0.3, 25), (0, 0.05, 9), (0.5, 1, 0)]
    ]
    scatters = []
    for n, sigma, min_lid in [(2, 0.01, 0.3), (3, 0.01, 0.3), (40, 0.01, 0.3), (41, 0.05, 0.1), (60, 0.2, 0.3)]:
        frames = [
            [
                i / 100,
                *np.round(rng.normal(0, sigma, 2), 5).tolist(),
                round(float(rng.choice([0.8, 0.8, 0.8, 0.05])), 2),
                0.5,
            ]
            for i in range(n)
        ]
        scatters.append(
            {
                "frames": frames,
                "min_lid": min_lid,
                "scatter": num(gaze_capture._scatter([tuple(f) for f in frames], min_lid)),
            }
        )

    def gaze(kind):
        def at(t):
            if kind == "rest":
                return 0.2, -0.1
            if kind == "saccade":
                return (0.0, 0.0) if t < 0.6 else (0.4, 0.3)
            if kind == "pursuit":
                return 0.5 * t, 0.3 * t
            return 0.2, -0.1  # "noisy"

        return at

    traces = []
    real_time = gaze_capture.time
    try:
        for kind, sigma, sides, waits in [
            ("rest", 0.002, (0, 1), [(1.5, None), (15.0, 0.8)]),
            ("saccade", 0.003, (0, 1), [(1.5, None), (1.5, None)]),
            ("pursuit", 0.002, (0,), [(1.5, None), (0.5, 0.8)]),
            ("noisy", 0.04, (1,), [(1.5, None), (1.5, None)]),
            ("rest", 0.002, (), [(0.5, None)]),
        ]:
            fake = gaze_capture.time = FakeTime()
            eyes = [SimpleNamespace(eye_id=side) for side in sides]
            trace = gaze_capture.GazeTrace(eyes)
            frames = {}
            for eye in eyes:
                rows = []
                for i in range(400):
                    t = i / 90
                    x, y = gaze(kind)(t)
                    blink = 1.0 < t < 1.12
                    rows.append(
                        [
                            100.0 + t,
                            round(x + rng.normal(0, sigma), 5),
                            round(y + rng.normal(0, sigma), 5),
                            0.04 if blink else 0.8,
                            0.5,
                        ]
                    )
                eye._next_smartcal_trace.extend(tuple(r) for r in rows)
                frames[str(eye.eye_id)] = rows
            results = []
            for timeout, rest in waits:
                ok = trace.wait_until_resting(timeout, rest)
                stretch = trace.steadiest_stretch()
                results.append(
                    {"timeout": timeout, "rest": rest, "ok": ok, "stretch": stretch and list(stretch), "now": fake.t}
                )
            traces.append({"name": kind, "frames": frames, "waits": results})
    finally:
        gaze_capture.time = real_time
    return {
        "open_lid": [{"lids": run, "level": gaze_capture.open_lid(run)} for run in lids],
        "scatter": scatters,
        "traces": traces,
    }


# ── Gaze smoothing ───────────────────────────────────────────────────────────


def smooth_case():
    rng = np.random.default_rng(3)
    smoother = Smoother()
    t = 50.0
    gaze = np.zeros(2)
    steps = []
    for i in range(760):
        t += float(rng.choice([1 / 90, 1 / 90, 1 / 60, 1 / 45, 0.3 if i == 500 else 1 / 90]))
        if rng.random() < 0.02:
            gaze = rng.uniform(-0.7, 0.7, 2)  # a saccade
        gaze = gaze + (0.002 if 300 < i < 380 else 0.0)  # a pursuit
        lid = [0.85, 0.85]
        if 100 <= i < 108 or 600 <= i < 606:
            lid = [0.05, 0.05]  # blinks
        if 200 <= i < 260:
            lid[1] = 0.05  # a wink
        if 700 <= i < 720:
            lid = [0.4, 0.4]  # a squint
        valid = [not 400 <= i < 440, not (450 <= i < 470 or i % 97 == 0)]
        if 480 <= i < 490:
            valid = [False, False]
        raw = np.zeros(12)
        raw[[0, 3]] = 0.5
        raw[[1, 4]] = np.array(lid) + rng.normal(0, 0.01, 2)
        raw[6:8] = gaze + rng.normal(0, 0.006, 2)
        raw[8:10] = gaze + (0.03, -0.02) + rng.normal(0, 0.01, 2)
        raw[10:12] = gaze + (-0.02, 0.03) + rng.normal(0, 0.01, 2)
        raw = np.round(raw, 5)
        out = smoother(t, raw, valid[0], valid[1], gaze_only=True)[6:8]
        steps.append([round(t, 6), raw.tolist(), valid, [float(out[0]), float(out[1])]])
    # round(t, 6) is what the test feeds, so replay it for the expected values.
    smoother = Smoother()
    for step in steps:
        out = smoother(step[0], np.array(step[1]), step[2][0], step[2][1], gaze_only=True)[6:8]
        step[3] = [round(float(out[0]), 9), round(float(out[1]), 9)]
    return steps


# ── The whole chain after the model ───────────────────────────────────────────


def post_case():
    """NEXT_Stereo_cls.postprocess at the default smoothing, on the clock the test replays."""
    from _pytest.monkeypatch import MonkeyPatch

    from tests.next_stubs import stereo_runner

    rng = np.random.default_rng(5)
    patch = MonkeyPatch()
    clock = [10.0]
    try:
        model = stereo_runner(patch, clock, gaze_y_sign=-1.0)
        t = 10.0
        gaze = np.zeros(2)
        steps = []
        for i in range(500):
            t = round(t + float(rng.uniform(0.009, 0.019)) + (0.5 if i == 300 else 0.0), 6)
            clock[0] = t
            if rng.random() < 0.03:
                gaze = rng.uniform(-0.7, 0.7, 2)
            lid = np.array([0.85, 0.8]) + rng.normal(0, 0.01, 2)
            if 60 <= i < 68 or 350 <= i < 356:
                lid = np.array([0.05, 0.04])  # blinks
            if 120 <= i < 170:
                lid[1] = 0.05  # a wink
            valid = [not 200 <= i < 230, not (240 <= i < 255 or i % 53 == 0)]
            if 270 <= i < 276:
                valid = [False, False]
            raw = np.zeros(12)
            raw[[0, 3]] = 0.5 + rng.normal(0, 0.01, 2) + (0.4 if i % 41 == 0 else 0.0)  # brow spikes
            raw[[1, 4]] = lid
            raw[[2, 5]] = np.abs(rng.normal(0.05, 0.02, 2)) + (0.5 if 400 <= i < 430 else 0.0)  # a squeeze
            raw[6:8] = gaze + rng.normal(0, 0.006, 2)
            raw[8:10] = gaze + (0.03, -0.02) + rng.normal(0, 0.01, 2)
            raw[10:12] = gaze + (-0.02, 0.03) + rng.normal(0, 0.01, 2)
            for side in (0, 1):
                if not valid[side]:
                    raw[3 * side : 3 * side + 3] = 0.0  # what a black picture reads
            raw = np.round(raw, 5).astype(np.float32)
            pupil = np.round(np.clip(0.4 + 0.1 * math.sin(i / 30) + rng.normal(0, 0.02, 2), -0.1, 1.1), 5).astype(
                np.float32
            )
            model.last_raw_pupil = pupil.copy()
            valid_by_eye = {EyeId.LEFT: valid[0], EyeId.RIGHT: valid[1]}
            out = model.postprocess(raw.copy(), valid_by_eye, 0.003162, 1.525)
            steps.append(
                {
                    # The inputs were rounded before they became float32, so 5 places name them exactly.
                    "t": t,
                    "raw": [round(float(v), 5) for v in raw],
                    "pupil": [round(float(v), 5) for v in pupil],
                    "valid": valid,
                    "out": [round(float(v), 8) for v in out[:8]],
                    "raw_gaze": [round(float(v), 8) for v in model.last_raw_gaze],
                    "pupil_out": [None if v is None else round(float(v), 8) for v in model.last_pupil],
                }
            )
    finally:
        patch.undo()
    return steps


# ── Model input ──────────────────────────────────────────────────────────────


def pattern(width, height):
    """The same picture AreaResizerTest draws."""
    y, x = np.mgrid[0:height, 0:width].astype(np.int64)
    return ((x * x * 3 + y * 7 + ((x * y) % 97) * 5) & 255).astype(np.uint8)


def resize_cases():
    cases = []
    for width, height, size, rotation in [
        (80, 60, 48, 0),
        (80, 60, 48, 90),
        (60, 60, 48, 180),
        (100, 100, 48, 270),
        (96, 96, 48, 0),
        (50, 50, 48, 0),
        (64, 48, 48, 270),
        (144, 144, 48, 90),
        (192, 144, 48, 0),
        (96, 144, 48, 180),
        (240, 240, 192, 0),
        (320, 240, 192, 90),
    ]:
        # The desktop turns the camera picture (quarter turns counter-clockwise), then the model input is an area resize.
        turned = np.ascontiguousarray(np.rot90(pattern(width, height), rotation // 90))
        expected = cv2.resize(turned, (size, size), interpolation=cv2.INTER_AREA)
        cases.append(
            {
                "width": width,
                "height": height,
                "size": size,
                "rotation": rotation,
                "expected": base64.b64encode(expected.tobytes()).decode(),
            }
        )
    return cases


# ── The pass message ─────────────────────────────────────────────────────────


def pass_case():
    raw = [round(0.05 * i - 0.2, 4) for i in range(12)]
    builder = OscMessageBuilder(quest_link.PASS_ADDRESS)
    for value, kind in [(4242, "i"), (1, "i"), (37, "i"), ("NEXT_ETVR_121026.onnx", "s")]:
        builder.add_arg(value, kind)
    for value in raw + [0.31, 0.42]:
        builder.add_arg(value, "f")
    data = builder.build().dgram
    parsed = quest_link.parse_pass(data)
    assert parsed is not None and parsed.seq == 4242 and parsed.valid[EyeId.LEFT] and not parsed.valid[EyeId.RIGHT]
    return {
        "seq": 4242,
        "valid": [True, False],
        "age_ms": 37,
        "raw": raw,
        "pupil": [0.31, 0.42],
        "bytes": base64.b64encode(data).decode(),
    }


def stream_case():
    import quest_stream

    picture = bytes(range(40))
    capture_ns, send_ns = 123_456_789_012_345, 123_456_792_000_999
    data = (
        quest_stream.FRAME.pack(
            1, 1, quest_stream.CODEC_JPEG, 0, 0x89ABCDEF, capture_ns // 1000, send_ns // 1000, len(picture)
        )
        + picture
    )
    return {
        "side": 1,
        "seq": 0x89ABCDEF - (1 << 32),
        "capture_ns": capture_ns,
        "send_ns": send_ns,
        "picture": base64.b64encode(picture).decode(),
        "bytes": base64.b64encode(data).decode(),
        "header": quest_stream.FRAME.size,
    }


def main():
    cases, clean, replaced = smartcal_cases()
    assert replaced is not None
    golden = {
        "smartcal": cases,
        "functions": smartcal_functions(clean),
        "capture": capture_cases(),
        "refine": refine_cases(clean, replaced),
        "smooth": smooth_case(),
        "post": post_case(),
        "resize": resize_cases(),
        "pass": pass_case(),
        "stream": stream_case(),
    }
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(golden, separators=(",", ":")), encoding="utf-8")
    outcomes = {}
    for case in cases:
        key = f"{case['expect']['outcome']}/{case['expect']['reason'] or case['expect']['full_fit'] or ''}"
        outcomes[key] = outcomes.get(key, 0) + 1
    print(f"{OUT} ({OUT.stat().st_size // 1024} KB)")
    for key, count in sorted(outcomes.items()):
        print(f"  {count:2d} x {key}")
    for case in golden["refine"]:
        kinds = [r["kind"] if r else "-" for r in case["expect"]["reports"]]
        print(f"  refine {case['name']}: {', '.join(kinds)} ({len(case['expect']['targets'])} dots targeted)")


if __name__ == "__main__":
    main()
