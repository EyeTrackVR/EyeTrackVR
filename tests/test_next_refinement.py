import base64
import dataclasses
import struct
import zlib
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock

import numpy as np
import pytest

import next_refinement as nr
from config import EyeTrackSettingsConfig
from eye import EyeId
from next_processing import NextExpressionTransform
import next_refine_overlay
from next_refine_overlay import reset_next_expression_refinement
from next_smartcal import (
    SMARTCAL_SPACE_ANGLE,
    current_gaze_tangents,
    fit_session_gaze_refinement,
    next_smartcal_dot_tangents,
    reset_next_smartcal,
)
from next_stereo_model import NEXT_Stereo_cls
from tests.next_stubs import next_processor, stereo_runner


@pytest.mark.parametrize("n, d", [(12, 40), (60, 8)])
def test_ridge_matches_the_normal_equations_in_both_forms(n, d):
    rng = np.random.default_rng(0)
    F, R, lam = rng.normal(size=(n, d)), rng.normal(size=(n, 2)), 0.7
    _, U = nr.ridge_solve(None, F, R, lam)
    expected = np.linalg.solve(F.T @ F + lam * np.eye(d), F.T @ R)
    np.testing.assert_allclose(U, expected, atol=1e-9)


def test_ridge_leaves_the_affine_block_unpenalized():
    rng = np.random.default_rng(1)
    X0 = np.c_[rng.normal(size=(30, 2)), np.ones(30)]
    B_true = np.array([[0.4, -0.2], [0.1, 0.3], [0.5, -0.5]])
    F = rng.normal(size=(30, 50))
    B, U = nr.ridge_solve(X0, F, X0 @ B_true, lam=1e6)
    np.testing.assert_allclose(B, B_true, atol=1e-4)
    assert np.abs(U).max() < 1e-4


def _gaze_frames(targets, per_target, rng, d=40, bias=0.35, noise=0.01, mix=None):
    mix = rng.normal(size=(3, d)) if mix is None else mix
    z, zt, f, g = [], [], [], []
    for i, t in enumerate(targets):
        s = rng.normal(size=per_target)
        latent = np.c_[np.repeat(np.asarray(t)[None], per_target, 0), s]
        f.append(latent @ mix + 0.02 * rng.normal(size=(per_target, d)))
        z.append(np.asarray(t) + np.c_[bias * s, -0.6 * bias * s] + noise * rng.normal(size=(per_target, 2)))
        zt.append(np.repeat(np.asarray(t)[None], per_target, 0))
        g.append(np.full(per_target, i))
    return np.concatenate(z), np.concatenate(zt), np.concatenate(f), np.concatenate(g), mix


def _grid(step=0.4):
    return [(x, y) for x in (-step, 0.0, step) for y in (-step, 0.0, step)]


@pytest.mark.parametrize("per_target", [3, 12])
def test_gaze_adapter_corrects_frames_between_the_calibration_dots(per_target):
    rng = np.random.default_rng(2)
    z, zt, f, g, mix = _gaze_frames(_grid(), per_target, rng)
    adapter, report = nr.fit_gaze_adapter(z, zt, g, f)
    assert adapter is not None and report.kind == "l1"
    assert report.loto_l1 < 0.5 * report.loto_none
    between = [(0.2, 0.2), (-0.2, 0.1), (0.1, -0.3)]
    rng2 = np.random.default_rng(3)
    z2, zt2, f2, _, _ = _gaze_frames(between, 20, rng2, mix=mix)
    before = np.abs(z2 - zt2).mean()
    after = np.abs(z2 + adapter.delta(z2, f2) - zt2).mean()
    assert after < 0.5 * before


def test_gaze_adapter_is_not_kept_when_the_features_explain_nothing():
    rng = np.random.default_rng(4)
    targets = _grid()
    z = np.concatenate([np.asarray(t) + 0.05 * rng.normal(size=(10, 2)) for t in targets])
    zt = np.concatenate([np.repeat(np.asarray(t)[None], 10, 0) for t in targets])
    g = np.repeat(np.arange(len(targets)), 10)
    adapter, report = nr.fit_gaze_adapter(z, zt, g, rng.normal(size=(len(z), 40)))
    assert adapter is None and report.kind == "none"


def test_gaze_corrections_are_bounded():
    adapter = nr.ResidualAdapter(b=np.array([5.0, -5.0]), U=np.zeros((3, 2)), mu=np.zeros(3), sd=np.ones(3))
    np.testing.assert_allclose(adapter.delta(np.zeros(2), np.zeros(3)), [nr.MAX_GAZE_DZ, -nr.MAX_GAZE_DZ])


def _noisy_model_frames(targets, per_target, rng, mix=None, d=40, noise=0.25):
    mix = rng.normal(size=(2, d)) if mix is None else mix
    z, zt, f, g = [], [], [], []
    for i, t in enumerate(targets):
        t = np.asarray(t, dtype=np.float64)
        z.append(t + noise * rng.normal(size=(per_target, 2)))
        zt.append(np.repeat(t[None], per_target, 0))
        carried = np.repeat((0.5 * np.tanh(t / 0.5))[None], per_target, 0)
        f.append(carried @ mix + 0.02 * rng.normal(size=(per_target, d)))
        g.append(np.full(per_target, i))
    return np.concatenate(z), np.concatenate(zt), np.concatenate(f), np.concatenate(g), mix


def test_gaze_keeps_moving_past_the_calibration_dots():
    z, zt, f, g, mix = _noisy_model_frames(_grid(), 30, np.random.default_rng(11))
    adapter, report = nr.fit_gaze_adapter(z, zt, g, f)
    assert adapter is not None and report.kind == "l1"
    assert adapter.A[0, 0] < -0.5 and adapter.A[1, 1] < -0.5
    np.testing.assert_allclose(adapter.x_range, [[-0.48, -0.48], [0.48, 0.48]], atol=0.12)
    unheld = dataclasses.replace(adapter, x_range=None, f_range=None)

    def read(a, true_x):
        z2, _, f2, _, _ = _noisy_model_frames([(true_x, 0.0)], 300, np.random.default_rng(99), mix=mix)
        return float((z2 + a.delta(z2, f2))[:, 0].mean())

    assert read(unheld, 1.0) - read(unheld, 0.4) < 0.3
    assert read(adapter, 1.0) - read(adapter, 0.4) == pytest.approx(0.6, abs=0.08)
    assert read(adapter, 2.0) == pytest.approx(2.0, abs=0.1)
    z3, _, f3, _, _ = _noisy_model_frames(
        [(0.2, -0.2), (-0.3, 0.1)], 40, np.random.default_rng(13), mix=mix, noise=0.02
    )
    np.testing.assert_array_equal(adapter.delta(z3, f3), unheld.delta(z3, f3))


def test_held_ranges_survive_the_json_form_and_a_bad_one_is_refused():
    z, zt, f, g, _ = _noisy_model_frames(_grid(), 10, np.random.default_rng(5))
    adapter, _ = nr.fit_gaze_adapter(z, zt, g, f)
    loaded = nr.ResidualAdapter.from_dict(adapter.to_dict())
    np.testing.assert_allclose(loaded.x_range, adapter.x_range)
    np.testing.assert_allclose(loaded.f_range, adapter.f_range)
    stored = adapter.to_dict()
    stored["x_range"] = [[1.0, 0.0], [0.0, float("nan")]]
    with pytest.raises(ValueError):
        nr.ResidualAdapter.from_dict(stored)


def _offset(dx, dy, d):
    return nr.ResidualAdapter(b=np.array([dx, dy]), U=np.zeros((d, 2)), mu=np.zeros(d), sd=np.ones(d))


def test_an_absent_eye_routes_the_fused_gaze_to_the_present_eyes_adapter():
    d = 4
    state = nr.GazeRefinement(
        slots={"fused": _offset(0.3, 0.0, 2 * d), "mono_l": _offset(0.0, 0.2, d), "mono_r": _offset(-0.1, 0.0, d)}
    )
    vec = np.zeros(12)
    feat = np.zeros((2, d))
    both = state.apply(vec, feat, True, True)
    left_only = state.apply(vec, feat, True, False)
    np.testing.assert_allclose(both[6:8], np.tanh([0.3, 0.0]))
    np.testing.assert_allclose(left_only[6:8], np.tanh([0.0, 0.2]))
    np.testing.assert_allclose(left_only[8:10], np.tanh([0.0, 0.2]))
    np.testing.assert_array_equal(left_only[10:12], [0.0, 0.0])


def test_gaze_slots_never_fit_on_absent_or_closed_eyes():
    rng = np.random.default_rng(5)
    d = 6
    frames = {}
    for dot, (x, y) in enumerate(_grid()):
        good = [
            nr.PassRecord(0.0, np.r_[0.5, 0.8, 0, 0.5, 0.8, 0, x, y, x, y, x, y], rng.normal(size=(2, d)), True, True)
            for _ in range(4)
        ]
        absent = nr.PassRecord(
            0.0,
            np.r_[0.5, 0.8, 0, 0, 0, 0, 0.9, -0.9, 0.9, -0.9, 0, 0],
            np.r_[[rng.normal(size=d)], [np.zeros(d)]],
            True,
            False,
        )
        shut = nr.PassRecord(
            0.0, np.r_[0.5, 0.8, 0, 0.5, 0.1, 0, 0.9, -0.9, 0.9, -0.9, 0.9, -0.9], rng.normal(size=(2, d)), True, True
        )
        frames[dot] = good + [absent, shut]
    for slot, expect in (("fused", 4), ("mono_l", 6), ("mono_r", 4)):
        z, f, _, keep = nr._slot_data(frames[0], slot)
        assert int(keep.sum()) == expect and len(z) == expect and f.shape == (expect, 2 * d if slot == "fused" else d)


def test_process_works_in_float64_from_float16_inputs_and_keeps_the_export_y_axis():
    d = 8
    refinement = nr.NextRefinement("m.onnx", d)
    refinement.gaze = nr.GazeRefinement(
        model=nr.model_key("m.onnx"), feat_dim=d, slots={"fused": _offset(0.1, 0.2, 2 * d)}
    )
    raw = np.array([0.5, 0.7, 0.0, 0.5, 0.7, 0.0, 0.25, -0.4, 0.2, -0.3, 0.3, -0.5], dtype=np.float16)
    feat = np.random.default_rng(6).normal(size=(2, d)).astype(np.float16)
    out, _ = refinement.process(raw, -1.0, feat, {EyeId.LEFT: True, EyeId.RIGHT: True}, None, (EyeId.LEFT, EyeId.RIGHT))
    assert out.dtype == np.float32
    up = np.arctanh(-float(raw[7]))
    assert out[6] == pytest.approx(np.tanh(np.arctanh(float(raw[6])) + 0.1), abs=1e-6)
    assert out[7] == pytest.approx(-np.tanh(up + 0.2), abs=1e-6)


@pytest.mark.parametrize("stored_model, applies", [("NEXT_ETVR.onnx", True), ("NEXT_LARGE_ETVR.onnx", False)])
def test_refinement_from_another_model_is_ignored(stored_model, applies):
    d = 8
    refinement = nr.NextRefinement("NEXT_ETVR.onnx", d)
    refinement.gaze = nr.GazeRefinement(
        model=nr.model_key(stored_model), feat_dim=d, slots={"fused": _offset(0.5, 0.5, 2 * d)}
    )
    raw = np.zeros(12, dtype=np.float32)
    valid = {EyeId.LEFT: True, EyeId.RIGHT: True}
    out, _ = refinement.process(raw, -1.0, np.ones((2, d)), valid, None, (EyeId.LEFT, EyeId.RIGHT))
    assert (not np.array_equal(out, raw)) == applies


def test_runner_applies_the_refinement_before_filtering_and_records_the_model_pass(monkeypatch):
    runner = stereo_runner(monkeypatch, clock=[0.0], gaze_y_sign=-1.0)
    d = 4
    runner.refinement = nr.NextRefinement("m.onnx", d)
    runner.refinement.gaze = nr.GazeRefinement(
        model=nr.model_key("m.onnx"), feat_dim=d, slots={"fused": _offset(0.2, 0.0, 2 * d)}
    )
    raw = np.array([0.5, 0.7, 0.0, 0.5, 0.7, 0.0, 0.1, -0.2, 0.1, -0.2, 0.1, -0.2], dtype=np.float32)
    valid = {EyeId.LEFT: True, EyeId.RIGHT: True}

    runner.refinement.start_recording()
    runner.last_raw_feat = np.zeros((2, d), dtype=np.float32)
    runner.postprocess(raw.copy(), valid, 0.0004, 0.9)
    (record,) = runner.refinement.stop_recording()
    assert runner.last_raw_gaze[0] == pytest.approx(np.tanh(np.arctanh(0.1) + 0.2), abs=1e-6)
    assert runner.last_raw_gaze[1] == pytest.approx(0.2, abs=1e-6)
    np.testing.assert_allclose(record.vec[6:8], [0.1, 0.2], atol=1e-6)

    runner.refinement.suspend_gaze = True
    runner.last_raw_feat = np.zeros((2, d), dtype=np.float32)
    runner.postprocess(raw.copy(), valid, 0.0004, 0.9)
    assert runner.last_raw_gaze[0] == pytest.approx(0.1, abs=1e-6)


class _Session:
    def __init__(self, outputs):
        self.outputs = outputs

    def get_outputs(self):
        return [SimpleNamespace(name=name, shape=shape) for name, shape, _ in self.outputs]

    def run(self, _names, _inputs):
        return [np.asarray(value, dtype=np.float32) for _, _, value in self.outputs]


def test_runner_reads_the_feat_output_by_name():
    from next_model import feat_dim, feat_output_index

    feat = np.arange(12, dtype=np.float32).reshape(1, 2, 6)
    session = _Session(
        [("output", ["b", 12], np.zeros((1, 12))), ("pupil", ["b", 2], np.ones((1, 2))), ("feat", ["b", 2, 6], feat)]
    )
    runner = NEXT_Stereo_cls.__new__(NEXT_Stereo_cls)
    runner.ort_session, runner.input_name, runner.input_dtype, runner.uses_directml = (
        session,
        "input",
        np.float32,
        False,
    )
    runner.pupil_index, runner.feat_index = 1, feat_output_index(session)
    runner.forward(np.zeros((1, 6, 4, 4), dtype=np.float32))
    assert feat_dim(session) == 6
    np.testing.assert_array_equal(runner.last_raw_feat, feat[0])


def test_lid_surface_keeps_neutral_at_075_and_the_models_own_range_above_it():
    o = nr.fit_open_lid([0.6, 0.6, 0.6], [[0, 0], [0.3, 0], [-0.3, 0]])
    surface = nr.LidSurface(o=o, closed=0.1)
    assert surface.apply(0.6, [0.0, 0.0]) == pytest.approx(nr.LID_NEUTRAL, abs=1e-3)
    assert surface.apply(0.1, [0.0, 0.0]) == 0.0
    assert surface.apply(0.35, [0.0, 0.0]) == pytest.approx(0.375, abs=1e-3)
    assert surface.apply(0.8, [0.0, 0.0]) == pytest.approx(0.75 + 0.25 * 0.5, abs=1e-3)
    assert surface.apply(1.0, [0.0, 0.0]) == pytest.approx(1.0)


def test_lid_surface_follows_the_users_open_lid_with_gaze():
    gaze = [[0, 0], [0, 0.5], [0, -0.5], [0.4, 0], [-0.4, 0]]
    lids = [0.7, 0.72, 0.5, 0.7, 0.7]
    surface = nr.LidSurface(o=nr.fit_open_lid(lids, gaze, ridge=1e-4), closed=0.05)
    assert surface.apply(0.5, [0, -0.5]) == pytest.approx(0.75, abs=0.02)
    assert surface.apply(0.7, [0, 0]) == pytest.approx(0.75, abs=0.02)


def test_lid_surface_holds_its_edge_beyond_the_gaze_it_was_shown():
    gaze = [[0, 0], [0, 0.5], [0, -0.5], [0.4, 0], [-0.4, 0]]
    lids = [0.7, 0.72, 0.5, 0.7, 0.7]
    o = nr.fit_open_lid(lids, gaze, ridge=1e-4)
    free = nr.LidSurface(o=o)
    boxed = nr.LidSurface(o=o, box=(-0.4, 0.4, -0.5, 0.5))
    assert boxed.apply(0.6, [0.1, -0.2]) == pytest.approx(free.apply(0.6, [0.1, -0.2]))
    edge = float(boxed.open_at([0.0, -0.5])[0])
    assert float(boxed.open_at([0.0, -1.0])[0]) == pytest.approx(edge)
    assert abs(float(free.open_at([0.0, -1.0])[0]) - edge) > 0.05
    assert boxed.apply(0.7, [np.nan, np.nan]) == pytest.approx(boxed.apply(0.7, [0.0, 0.0]))


def _expression_capture(rng, d=24, neutral=(0.62, 0.7), closed=(0.06, 0.09), brow=(0.42, 0.58), n=40):
    out = {nr.STEP_NEUTRAL: [], nr.STEP_CLOSED: []}
    for step, frames in out.items():
        for _ in range(n):
            gaze = rng.uniform(-0.4, 0.4, 2) if step == nr.STEP_NEUTRAL else np.zeros(2)
            eyes = []
            for e in range(2):
                lid = neutral[e] + 0.1 * min(gaze[1], 0.0) if step == nr.STEP_NEUTRAL else closed[e]
                eyes += [brow[e] + 0.01 * rng.normal(), lid + 0.01 * rng.normal(), 0.0]
            vec = np.r_[eyes, gaze, gaze, gaze]
            frames.append(nr.PassRecord(0.0, vec, rng.normal(size=(2, d)), True, True, np.array([0.5, 0.5])))
    return out


def test_expression_refinement_anchors_the_relaxed_and_the_closed_face_and_nothing_else():
    state = nr.fit_expression_refinement(_expression_capture(np.random.default_rng(7)), "m.onnx", 24)
    test = _expression_capture(np.random.default_rng(8))
    for key, e in (("l", 0), ("r", 1)):
        eye = state.eyes[key]

        def out(step):
            return np.asarray([eye.apply(*fr.vec[3 * e : 3 * e + 3], fr.vec[6:8]) for fr in test[step]])

        relaxed, shut = out(nr.STEP_NEUTRAL), out(nr.STEP_CLOSED)
        assert relaxed[:, 1].mean() == pytest.approx(nr.LID_NEUTRAL, abs=0.02)
        assert np.abs(relaxed[:, 1] - nr.LID_NEUTRAL).max() < 0.08
        assert relaxed[:, 0].mean() == pytest.approx(nr.BROW_NEUTRAL, abs=0.02)
        assert shut[:, 1].max() < 0.03
    eye = state.eyes["l"]
    brows = np.asarray([eye.apply(b, 0.62, 0.0, [0.0, 0.0])[0] for b in np.linspace(0.0, 1.0, 21)])
    assert brows[0] == 0.0 and brows[-1] == pytest.approx(1.0)
    assert np.diff(brows).min() > 0.03 and np.diff(brows).max() < 0.07
    lids = np.asarray([eye.apply(0.42, lid, 0.0, [0.0, 0.0])[1] for lid in np.linspace(0.64, 1.0, 19)])
    assert lids[-1] == pytest.approx(1.0) and np.diff(lids).min() > 0.0 and np.diff(lids).max() < 0.02
    assert eye.apply(0.42, 0.62, 0.3, [0.0, 0.0])[2] == 0.3


def test_a_blink_or_a_closed_capture_that_was_not_closed_does_not_bend_the_fit():
    capture = _expression_capture(np.random.default_rng(11), closed=(0.06, 0.5))
    for fr in capture[nr.STEP_NEUTRAL][::4]:
        fr.vec[[1, 4]] = 0.05
    state = nr.fit_expression_refinement(capture, "m.onnx", 24)
    left, right = state.eyes["l"].surface, state.eyes["r"].surface
    assert float(left.open_at([0.0, 0.0])[0]) == pytest.approx(0.62, abs=0.03)
    assert left.closed == pytest.approx(0.06 + nr.CLOSED_MARGIN, abs=0.01)
    assert right.closed == 0.0
    assert nr.closed_end(0.3, 0.5) is None and nr.closed_end(None, 0.8) is None
    assert nr.closed_end(0.3, 0.8) == pytest.approx(0.3 + nr.CLOSED_MARGIN)


def test_nearly_closed_resting_capture_cannot_turn_squints_into_blinks():
    capture = _expression_capture(np.random.default_rng(13))
    for fr in capture[nr.STEP_NEUTRAL]:
        fr.vec[1] = 0.03
    state = nr.fit_expression_refinement(capture)
    assert set(state.eyes) == {"r"}
    for fr in capture[nr.STEP_NEUTRAL]:
        fr.vec[4] = 0.03
    assert nr.fit_expression_refinement(capture) is None


def test_bad_stored_resting_pose_is_ignored_only_for_the_affected_eye():
    state = nr.fit_expression_refinement(_expression_capture(np.random.default_rng(13)), "m.onnx")
    stored = state.to_dict()
    stored["eyes"]["l"]["surface"].update(o=[0.03, 0, 0, 0, 0, 0], closed=0.0)
    live = nr.NextRefinement("m.onnx")
    live.sync(SimpleNamespace(next_refine_expression=stored))
    assert not live.expression_active(0) and live.expression_active(1)
    for lid in np.linspace(0.0, 0.75, 16):
        raw = np.r_[0.4, lid, 0.0, 0.4, 0.5, 0.0, np.zeros(6)].astype(np.float32)
        out, _ = live.process(raw, 1.0, None, {}, None)
        assert out[1] == pytest.approx(lid)
        assert out[4] != pytest.approx(raw[4])


def test_downward_gaze_keeps_room_to_squint_near_the_closed_end():
    surface = nr.LidSurface(np.r_[0.6, 0, 0, 0.55, 0, 0], closed=0.04)
    assert surface.usable()
    assert surface.apply(0.6, (0, 0)) == pytest.approx(nr.LID_NEUTRAL)
    assert surface.apply(0.04 + nr.LID_MIN_SPAN / 2, (0, -1)) == pytest.approx(nr.LID_NEUTRAL / 2)


def test_the_expression_refinement_needs_no_features_and_an_old_one_is_ignored():
    live = nr.NextRefinement("m.onnx", None)
    live.expression = nr.ExpressionRefinement(
        model="m.onnx",
        eyes={"l": nr.EyeExpressionRefinement(surface=nr.LidSurface(np.r_[0.6, 0, 0, 0, 0, 0]), brow_neutral=0.4)},
    )
    raw = np.r_[0.4, 0.6, 0.0, 0.4, 0.6, 0.0, np.zeros(6)].astype(np.float32)
    out, _ = live.process(raw, 1.0, None, {}, None)
    assert out[:2] == pytest.approx([0.5, 0.75]) and out[3:5] == pytest.approx([0.4, 0.6])
    assert live.expression_active(0) and not live.expression_active(1)

    old = {
        "format": 1,
        "model": "m.onnx",
        "eyes": {"l": {"surface": {"o": [0.6] + [0] * 5, "closed": 0.4, "wide": 0.65}}},
    }
    live.sync(SimpleNamespace(next_refine_gaze=None, next_refine_expression=old))
    assert live.expression is None and not live.expression_active(0)
    np.testing.assert_array_equal(live.process(raw, 1.0, None, {}, None)[0], raw)


def test_pupil_range_maps_bright_and_dim_and_never_reads_an_absent_eye():
    eye = nr.EyeExpressionRefinement(pupil_range=(0.3, 0.6))
    assert eye.apply_pupil(0.3, True, 0.8) == pytest.approx(nr.PUPIL_BRIGHT_TARGET)
    assert eye.apply_pupil(0.6, True, 0.8) == pytest.approx(nr.PUPIL_DIM_TARGET)
    assert eye.apply_pupil(0.0, False, 0.0) == 0.0
    assert eye.apply_pupil(0.45, True, 0.1) == 0.45


def test_pupil_range_is_fitted_from_present_open_eyes_only():
    rng = np.random.default_rng(9)
    capture = _expression_capture(rng)
    vec = capture[nr.STEP_NEUTRAL][0].vec
    feat = capture[nr.STEP_NEUTRAL][0].feat
    closed = vec.copy()
    closed[[1, 4]] = 0.05
    capture[nr.STEP_PUPIL_BRIGHT] = [nr.PassRecord(0, vec, feat, True, True, np.array([0.3, 0.3]))] * 6 + [
        nr.PassRecord(0, closed, feat, True, True, np.array([0.0, 0.0]))
    ] * 20
    capture[nr.STEP_PUPIL_DIM] = [nr.PassRecord(0, vec, feat, True, True, np.array([0.7, 0.7]))] * 6
    state = nr.fit_expression_refinement(capture, "m.onnx", 24)
    assert state.eyes["l"].pupil_range == pytest.approx((0.3, 0.7))


def test_both_refinements_survive_the_settings_file_and_apply_identically():
    rng = np.random.default_rng(10)
    z, zt, f, g, _ = _gaze_frames(_grid(), 6, rng)
    adapter, _ = nr.fit_gaze_adapter(z, zt, g, f)
    gaze = nr.GazeRefinement(model=nr.model_key("m.onnx"), feat_dim=20, slots={"fused": adapter})
    capture = _expression_capture(rng, d=20)
    expression = nr.fit_expression_refinement(capture, "m.onnx", 20)
    settings = EyeTrackSettingsConfig(next_refine_gaze=gaze.to_payload(), next_refine_expression=expression.to_dict())
    loaded = EyeTrackSettingsConfig.model_validate_json(settings.model_dump_json())

    live = nr.NextRefinement("m.onnx", 20)
    live.sync(loaded)
    assert live.gaze is not None and live.expression is not None
    vec = np.tanh(np.r_[0.5, 0.7, 0.0, 0.5, 0.7, 0.0, z[0], z[0], z[0]])
    feat = np.stack((f[0, :20], f[0, 20:]))
    refined = gaze.apply(vec, feat, True, True)
    assert not np.allclose(refined[6:8], vec[6:8], atol=1e-3)
    np.testing.assert_allclose(live.gaze.apply(vec, feat, True, True), refined, atol=1e-6)
    frame = capture[nr.STEP_NEUTRAL][0]
    args = (*frame.vec[0:3], frame.vec[6:8])
    original = expression.eyes["l"].apply(*args)
    assert not np.allclose(original, frame.vec[0:3], atol=1e-3)
    np.testing.assert_allclose(live.expression.eyes["l"].apply(*args), original, atol=1e-6)


def _calibration(eye_ids=(EyeId.LEFT, EyeId.RIGHT)):
    settings = SimpleNamespace(
        gui_NEXT_gaze_mode="fused",
        gui_NEXT_dominant_eye="left",
        next_refine_gaze="stale",
        next_refine_expression={"kept": True},
    )
    baseconfig = SimpleNamespace(settings=settings, save=Mock())
    eps = []
    for eye in eye_ids:
        ep = SimpleNamespace(eye_id=eye, config=SimpleNamespace())
        ep._next_smartcal_w, ep._next_smartcal_b = [0.8, 0.0, 0.0, 0.5, 0.0, 0.5], [0.02, -0.01]
        ep._next_smartcal_warp = SMARTCAL_SPACE_ANGLE
        eps.append(ep)
    return settings, baseconfig, eps


_LAYOUT = [(0, 0), (-0.5, 0), (0.5, 0), (0, 0.5), (0, -0.5), (0.5, 0.5), (-0.5, -0.5), (0.5, -0.5), (-0.5, 0.5)]
_SESSION_D = 16


def _session_frames(eps, settings, raw_target, n, t0, rng, mix):
    out = []
    for k in range(n):
        s = rng.normal()
        gaze = np.tanh(np.arctanh(raw_target) + np.array([0.3 * s, -0.2 * s]))
        f = np.r_[raw_target, s] @ mix
        vec = np.r_[0.5, 0.8, 0.0, 0.5, 0.8, 0.0, gaze, gaze, gaze]
        out.append(
            nr.PassRecord(t0 + 0.01 * k, vec, np.stack((f[: _SESSION_D // 2], f[_SESSION_D // 2 :])), True, True)
        )
    return out


def _raw_for(ep, settings, tangent):
    return nr.invert_mapping(lambda x, y: current_gaze_tangents(ep, x, y, settings), tangent, (0, 0))


def _session_capture(eps, settings, rng=None, mix=None):
    rng = np.random.default_rng(11) if rng is None else rng
    mix = np.random.default_rng(12).normal(size=(3, _SESSION_D)) if mix is None else mix
    passes, events = [], []
    for dot, tangent in enumerate(next_smartcal_dot_tangents(None, _LAYOUT)):
        t0 = 10.0 * dot
        passes += _session_frames(eps, settings, _raw_for(eps[0], settings, tangent), 8, t0, rng, mix)
        events += [(t0 - 0.001, "capture", dot), (t0 + 1.0, "captured", dot)]
    return passes, events, _LAYOUT


def test_smart_calib_refits_the_session_gaze_against_its_own_mapping():
    settings, baseconfig, eps = _calibration()
    rng, mix = np.random.default_rng(11), np.random.default_rng(12).normal(size=(3, _SESSION_D))
    passes, events, layout = _session_capture(eps, settings, rng, mix)
    refinement = nr.NextRefinement("m.onnx", _SESSION_D // 2)

    state = fit_session_gaze_refinement(refinement, eps, settings, baseconfig, passes, events, None, layout)
    assert state is not None and "fused" in state.slots
    assert settings.next_refine_gaze == state.to_payload()
    assert settings.next_refine_expression == {"kept": True}

    target = (0.15, -0.12)
    test = _session_frames(eps, settings, _raw_for(eps[0], settings, target), 30, 0.0, rng, mix)
    err_raw = np.mean(
        [np.abs(np.subtract(current_gaze_tangents(eps[0], *fr.vec[6:8], settings), target)) for fr in test]
    )
    err_ref = np.mean(
        [
            np.abs(
                np.subtract(
                    current_gaze_tangents(eps[0], *state.apply(fr.vec, fr.feat, True, True)[6:8], settings), target
                )
            )
            for fr in test
        ]
    )
    assert err_ref < 0.5 * err_raw


def test_smart_calib_reset_clears_the_gaze_refinement_but_not_the_expressions():
    settings, baseconfig, eps = _calibration()
    eps[0].config.next_smartcal_model = "NEXT_ETVR_122926.onnx"
    reset_next_smartcal(eps, baseconfig)
    assert settings.next_refine_gaze is None and settings.next_refine_expression == {"kept": True}
    assert [ep.config.next_smartcal_model for ep in eps] == [None, None]


def test_expression_reset_keeps_the_session_gaze_refinement():
    settings, baseconfig, _ = _calibration()
    reset_next_expression_refinement(baseconfig)
    assert settings.next_refine_expression is None and settings.next_refine_gaze == "stale"
    baseconfig.save.assert_called_once()


@pytest.mark.parametrize("mapped", [True, False])
def test_without_a_smart_calib_mapping_there_is_nothing_to_refine_against(mapped):
    settings, baseconfig, eps = _calibration()
    passes, events, layout = _session_capture(eps, settings)
    if not mapped:
        for ep in eps:
            ep._next_smartcal_w = None
    state = fit_session_gaze_refinement(
        nr.NextRefinement("m.onnx", 8), eps, settings, baseconfig, passes, events, None, layout
    )
    assert (state is not None) == mapped
    assert (settings.next_refine_gaze is not None) == mapped


_SMARTCAL_DOTS = np.array(
    [
        (0, 0),
        (-0.475, 0),
        (-0.35, 0.35),
        (0, 0.475),
        (0.35, 0.35),
        (0.475, 0),
        (0.35, -0.35),
        (0, -0.475),
        (-0.35, -0.35),
    ]
    + [(-0.95, 0), (0, 0.95), (0.95, 0), (0, -0.95), (-0.4, 0.9), (0.4, 0.9), (0.4, -0.9), (-0.4, -0.9)]
)


def _spatial_capture(rng, dots, per, mix, d=64, C=96, H=6, W=6, tap_signal=True, feat_signal=True):
    proj, chan = mix
    n = len(dots) * per
    t = np.repeat(np.asarray(dots, dtype=np.float64), per, 0) + rng.normal(0, 0.02, (n, 2))
    lid = rng.random(n)
    z = np.c_[t[:, 0] * (1 + 0.3 * t[:, 1]), t[:, 1] + 0.3 * t[:, 0] ** 2 - 0.3 * lid] + rng.normal(0, 0.01, (n, 2))
    f = (t @ proj if feat_signal else 0.0) + rng.normal(0, 1, (n, d))
    yy, xx = np.mgrid[0:H, 0:W]
    px, py = (t[:, 0] + 1.1) / 2.2 * (W - 1), (1.1 - t[:, 1]) / 2.2 * (H - 1)
    blob = np.exp(-((xx - px[:, None, None]) ** 2 + (yy - py[:, None, None]) ** 2) / 1.5)
    band = 1 / (1 + np.exp((yy - lid[:, None, None] * (H - 1)) * 2.0))
    signal = chan[:, 0, None, None] * blob[:, None] + chan[:, 1, None, None] * band[:, None]
    taps = (signal[:, None] if tap_signal else 0.0) + chan[:, 2, None, None] * 0.3 + rng.normal(0, 0.3, (n, 2, C, H, W))
    return (
        z,
        np.repeat(np.asarray(dots, dtype=np.float64), per, 0),
        np.repeat(np.arange(len(dots)), per),
        f,
        taps.astype(np.float32),
    )


def _mix(seed, d=64, C=96):
    rng = np.random.default_rng(seed)
    return rng.normal(size=(2, d)) * 0.3, rng.normal(size=(C, 3))


def _refined(l1, l3, z, f, taps):
    out = []
    for i in range(len(z)):
        r = z[i] + (0 if l1 is None else l1.delta(z[i], f[i]))
        r = r + (0 if l3 is None else l3.delta(taps[i], r))
        out.append(z[i] + np.clip(r - z[i], -nr.MAX_GAZE_DZ, nr.MAX_GAZE_DZ))
    return np.asarray(out)


def test_l3_gradients_match_finite_differences():
    rng = np.random.default_rng(20)
    n, e, k, models = 10, 2, 5, 2
    X = rng.normal(size=(n, e, 9, k))
    P = nr.pool_matrix(3, 3, 2)
    theta0 = nr.l3_init(k, e * P.shape[0] * nr.L3_WIDTH + 2, rng, np.float64)
    theta = {name: np.stack([v + rng.normal(0, 0.5, v.shape) for _ in range(models)]) for name, v in theta0.items()}
    anchor = {name: v[None] + rng.normal(0, 0.3, (1,) + v.shape) for name, v in theta0.items()}
    z_in, target = rng.normal(0, 0.5, (models, n, 2)), rng.normal(0, 0.5, (n, 2))
    w = rng.random((models, n))
    w /= w.sum(1, keepdims=True)
    delta, _ = nr.l3_forward(theta, X, P, z_in)
    err = np.abs(z_in + delta - target)
    decay, huber = 0.01, float(np.median(err))
    A1 = np.matmul(X.reshape(1, -1, k), theta["V"]) + theta["c"][:, None]
    assert ((np.abs(A1) < 3).mean() > 0.5) and np.abs(np.abs(A1) - 3).min() > 1e-4 and np.abs(err - huber).min() > 1e-4
    _, grads = nr.l3_loss_grad(theta, anchor, X, P, z_in, target, w, decay, huber)
    h = 1e-6
    for name in theta:
        numeric = np.zeros_like(theta[name])
        for index in np.ndindex(*theta[name].shape):
            plus = {key: v.copy() for key, v in theta.items()}
            minus = {key: v.copy() for key, v in theta.items()}
            plus[name][index] += h
            minus[name][index] -= h
            lp = nr.l3_loss_grad(plus, anchor, X, P, z_in, target, w, decay, huber)[0].sum()
            lm = nr.l3_loss_grad(minus, anchor, X, P, z_in, target, w, decay, huber)[0].sum()
            numeric[index] = (lp - lm) / (2 * h)
        rel = np.abs(numeric - grads[name]).max() / np.abs(numeric).max()
        assert rel < 1e-5, (name, rel)


@pytest.mark.parametrize("seed", [0, 1, 2])
def test_l3_beats_l1_between_the_dots_on_a_spatial_gaze_effect(seed):
    rng, mix = np.random.default_rng(seed), _mix(100 + seed)
    z, zt, g, f, taps = _spatial_capture(rng, _SMARTCAL_DOTS, 15, mix)
    l1, l3, report = nr.fit_gaze_slot(z, zt, g, f, taps)
    assert report.kind == "l3" and l3 is not None
    assert report.cv_l3 < 0.8 * report.cv_base
    between = [(0.2, 0.2), (-0.2, 0.15), (0.15, -0.25), (-0.6, -0.2), (0.6, 0.5)]
    z2, zt2, _, f2, taps2 = _spatial_capture(np.random.default_rng(50 + seed), between, 20, mix)
    base = np.abs(_refined(l1, None, z2, f2, taps2) - zt2).mean()
    both = np.abs(_refined(l1, l3, z2, f2, taps2) - zt2).mean()
    assert both < 0.8 * base and both < 0.8 * np.abs(z2 - zt2).mean()


def test_l3_is_not_kept_when_the_tap_shows_nothing_and_l1_stays():
    rng = np.random.default_rng(3)
    z, zt, g, f, taps = _spatial_capture(rng, _SMARTCAL_DOTS, 12, _mix(103), tap_signal=False)
    slip = rng.normal(size=len(z))
    z, f = z + np.c_[0.3 * slip, -0.2 * slip], f + np.outer(slip, rng.normal(size=f.shape[1]))
    l1, l3, report = nr.fit_gaze_slot(z, zt, g, f, taps)
    assert l1 is not None and l3 is None and report.kind == "l1"
    assert report.cv_l3 > nr.L3_KEEP_IF_BELOW * report.cv_base


def test_nothing_is_kept_when_neither_refinement_helps():
    rng = np.random.default_rng(4)
    dots = _SMARTCAL_DOTS
    zt = np.repeat(dots, 12, 0)
    z = zt + rng.normal(0, 0.03, zt.shape)
    g = np.repeat(np.arange(len(dots)), 12)
    taps = rng.normal(size=(len(z), 2, 24, 4, 4)).astype(np.float32)
    l1, l3, report = nr.fit_gaze_slot(z, zt, g, rng.normal(size=(len(z), 48)), taps)
    assert l1 is None and l3 is None and report.kind == "none"


def _spatial_state(d=4, C=6, H=3, W=3, shift=0.2):
    def l3(eyes):
        cells = nr.pool_matrix(H, W, nr.L3_GRID).shape[0]
        d_in = eyes * cells * nr.L3_WIDTH + 2
        return nr.SpatialAdapter(
            mu=np.zeros(C, np.float32),
            sd=np.ones(C, np.float32),
            W1=np.zeros((C, nr.L3_WIDTH), np.float32),
            c=np.zeros(nr.L3_WIDTH, np.float32),
            W2=np.zeros((d_in, 2), np.float32),
            b2=np.full(2, 6.0, np.float32),
            W3=np.array([[shift / 6, 0], [0, 0]], np.float32),
            b3=np.zeros(2, np.float32),
        )

    return nr.GazeRefinement(
        model=nr.model_key("m.onnx"),
        feat_dim=d,
        tap_shape=(C, H, W),
        slots={"fused": _offset(0.1, 0.0, 2 * d)},
        spatial={"fused": l3(2), "mono_l": l3(1)},
    )


def test_l3_applies_on_top_of_l1_routes_absent_eyes_and_is_clipped_with_it():
    d, C, H, W = 4, 6, 3, 3
    state = _spatial_state(d, C, H, W)
    vec, feat, tap = np.zeros(12), np.zeros((2, d)), np.ones((2, C, H, W), np.float32)
    both = state.apply(vec, feat, True, True, tap)
    np.testing.assert_allclose(both[6:8], np.tanh([0.3, 0.0]), atol=1e-6)
    left = state.apply(vec, feat, True, False, tap * np.array([1, 0], np.float32)[:, None, None, None])
    np.testing.assert_allclose(left[6:8], np.tanh([0.2, 0.0]), atol=1e-6)
    np.testing.assert_array_equal(left[10:12], [0.0, 0.0])
    np.testing.assert_allclose(state.apply(vec, feat, True, True)[6:8], np.tanh([0.1, 0.0]), atol=1e-6)
    big = _spatial_state(d, C, H, W, shift=5.0)
    np.testing.assert_allclose(big.apply(vec, feat, True, True, tap)[6:8], np.tanh([nr.MAX_GAZE_DZ, 0.0]), atol=1e-6)


def test_spatial_slots_drop_absent_or_closed_eyes_and_their_taps():
    rng = np.random.default_rng(5)
    d, tap = 3, rng.normal(size=(2, 4, 2, 2)).astype(np.float16)
    vec = np.r_[0.5, 0.8, 0, 0.5, 0.8, 0, 0.1, 0.1, 0.1, 0.1, 0.1, 0.1]
    shut = vec.copy()
    shut[4] = 0.1
    frames = [nr.PassRecord(0.0, vec, rng.normal(size=(2, d)), True, True, None, tap)] * 3
    frames += [nr.PassRecord(0.0, vec, rng.normal(size=(2, d)), True, False, None, tap)]
    frames += [nr.PassRecord(0.0, shut, rng.normal(size=(2, d)), True, True, None, tap)]
    for slot, kept, eyes in (("fused", 3, 2), ("mono_l", 5, 1), ("mono_r", 3, 1)):
        _, _, taps, keep = nr._slot_data(frames, slot)
        assert int(keep.sum()) == kept and taps.shape == (kept, eyes, 4, 2, 2) and taps.dtype == np.float32
    np.testing.assert_array_equal(nr._slot_data(frames, "mono_r")[2][0, 0], tap[1].astype(np.float32))
    frames.append(nr.PassRecord(0.0, vec, rng.normal(size=(2, d)), True, True))
    assert nr._slot_data(frames, "fused")[2] is None


def test_process_reads_float16_taps_and_records_them_compactly():
    d, C, H, W = 4, 6, 3, 3
    refinement = nr.NextRefinement("m.onnx", d, (C, H, W))
    refinement.gaze = _spatial_state(d, C, H, W)
    raw = np.array([0.5, 0.7, 0.0, 0.5, 0.7, 0.0, 0.25, -0.4, 0.2, -0.3, 0.3, -0.5], dtype=np.float16)
    feat = np.zeros((2, d), np.float16)
    tap = np.random.default_rng(6).normal(size=(2, C, H, W))
    valid = {EyeId.LEFT: True, EyeId.RIGHT: True}
    refinement.start_recording()
    out16, _ = refinement.process(raw, -1.0, feat, valid, None, (EyeId.LEFT, EyeId.RIGHT), tap.astype(np.float16))
    (record,) = refinement.stop_recording()
    out32, _ = refinement.process(
        raw.astype(np.float32), -1.0, feat.astype(np.float32), valid, None, (EyeId.LEFT, EyeId.RIGHT), tap
    )
    assert out16.dtype == np.float32 and record.tap.dtype == np.float16 and record.tap.shape == (2, C, H, W)
    np.testing.assert_allclose(out16, out32, atol=1e-6)
    assert out16[6] == pytest.approx(np.tanh(np.arctanh(float(raw[6])) + 0.3), abs=1e-6)
    other = nr.NextRefinement("m.onnx", d, (C, H + 1, W))
    other.gaze = refinement.gaze
    out, _ = other.process(raw, -1.0, feat, valid, None, (EyeId.LEFT, EyeId.RIGHT), tap)
    np.testing.assert_array_equal(out, raw.astype(np.float32))


def _realistic_session(rng, frames=250, d=576, C=96, H=6, W=6):
    mix = _mix(7, d=d, C=C)
    per = -(-frames // len(_SMARTCAL_DOTS))
    z, zt, g, f, taps = _spatial_capture(rng, _SMARTCAL_DOTS, per, mix, d=d, C=C, H=H, W=W)
    z, zt, g, f, taps = z[:frames], zt[:frames], g[:frames], f[:frames], taps[:frames]
    dot_frames, targets = {}, {}
    for i in range(frames):
        vec = np.r_[0.5, 0.8, 0.0, 0.5, 0.8, 0.0, np.tanh(z[i]), np.tanh(z[i]), np.tanh(z[i])]
        record = nr.PassRecord(
            0.0, vec, np.stack((f[i], f[i])).astype(np.float32), True, True, None, taps[i].astype(np.float16)
        )
        dot_frames.setdefault(int(g[i]), []).append(record)
        targets[int(g[i])] = np.tanh(zt[i])
    return dot_frames, targets


def test_smart_calib_fit_of_every_slot_takes_under_three_seconds():
    import time

    dot_frames, targets = _realistic_session(np.random.default_rng(8))
    started = time.perf_counter()
    state, reports = nr.fit_gaze_refinement(dot_frames, targets, nr.GAZE_SLOTS, "m.onnx", 576, (96, 6, 6))
    elapsed = time.perf_counter() - started
    assert elapsed < 3.0, elapsed
    assert state is not None and set(state.spatial) == set(nr.GAZE_SLOTS)
    assert all(r.kind == "l3" and r.frames == 250 for r in reports.values())


def test_the_gaze_payload_is_compact_opaque_and_round_trips_exactly():
    dot_frames, targets = _realistic_session(np.random.default_rng(9), frames=120, d=40, C=24, H=4, W=4)
    state, _ = nr.fit_gaze_refinement(dot_frames, targets, ("fused",), "m.onnx", 40, (24, 4, 4))
    assert state is not None and "fused" in state.spatial
    payload = state.to_payload()
    assert isinstance(payload, str) and payload.isascii() and "{" not in payload
    raw = base64.b64decode(payload)
    assert b"alpha" not in raw and b"m.onnx" not in raw and raw[:3] == b"NXR"
    loaded = nr.GazeRefinement.from_payload(payload)
    assert loaded.model == nr.model_key("m.onnx") and loaded.tap_shape == (24, 4, 4) and loaded.feat_dim == 40
    np.testing.assert_allclose(loaded.spatial["fused"].d_range, state.spatial["fused"].d_range)
    assert loaded.spatial["fused"].d_range.shape == (2, 2)
    for name, adapter in state.slots.items():
        np.testing.assert_allclose(loaded.slots[name].x_range, adapter.x_range)
        np.testing.assert_allclose(loaded.slots[name].f_range, adapter.f_range)
    frame = dot_frames[3][0]
    np.testing.assert_array_equal(
        loaded.apply(frame.vec, frame.feat, True, True, frame.tap.astype(np.float32)),
        state.apply(frame.vec, frame.feat, True, True, frame.tap.astype(np.float32)),
    )
    settings = EyeTrackSettingsConfig(next_refine_gaze=payload)
    live = nr.NextRefinement("m.onnx", 40, (24, 4, 4))
    live.sync(EyeTrackSettingsConfig.model_validate_json(settings.model_dump_json()))
    assert live.gaze is not None and live.matches(live.gaze)
    broken = base64.b64encode(raw[:-5] + bytes([raw[-5] ^ 1]) + raw[-4:]).decode()
    live.sync(SimpleNamespace(next_refine_gaze=broken, next_refine_expression=None))
    assert live.gaze is None
    with pytest.raises(ValueError):
        nr.GazeRefinement.from_payload(broken)


def test_a_gaze_payload_saved_before_the_held_ranges_still_loads():
    l1 = nr.ResidualAdapter(
        b=np.array([0.1, -0.2]),
        U=np.full((4, 2), 0.01),
        mu=np.zeros(4),
        sd=np.ones(4),
        A=np.array([[-0.5, 0.0], [0.0, -0.5]]),
    )
    parts = [
        nr._HEADER.pack(nr._MAGIC, 2, bytes.fromhex(nr.model_key("m.onnx")), 4, 0, 0, 0, 1),
        nr._SLOT.pack(0, 1, 0),
    ]
    for a in (l1.A, l1.b, l1.U, l1.mu, l1.sd, [l1.max_delta]):
        nr._put(parts, a)
    body = b"".join(parts)
    old = base64.b64encode(body + struct.pack("<I", zlib.crc32(body))).decode("ascii")
    loaded = nr.GazeRefinement.from_payload(old)
    adapter = loaded.slots["fused"]
    assert adapter.x_range is None and adapter.f_range is None
    np.testing.assert_allclose(adapter.delta(np.array([1.0, 0.0]), np.zeros(4)), [-0.4, -0.2], atol=1e-6)
    again = nr.GazeRefinement.from_payload(loaded.to_payload())
    assert again.slots["fused"].x_range is None and again.slots["fused"].f_range is None


_FIXTURES = Path(__file__).parent / "fixtures"


@pytest.fixture(scope="module")
def export_ref():
    data = np.load(_FIXTURES / "NEXT_TAP_FIXTURE_ref.npz")
    return {k: data[k] for k in data.files}


@pytest.mark.parametrize(
    "name, tol, rel", [("NEXT_TAP_FIXTURE.onnx", 1e-4, 1e-4), ("NEXT_TAP_FIXTURE.fp16.onnx", 2e-2, 5e-2)]
)
def test_a_sanitized_export_loads_with_its_feat_and_tap(name, tol, rel, export_ref):
    from next_model import feat_dim, tap_output_index, tap_shape

    path = _FIXTURES / name
    assert path.is_file(), f"missing fixture {path}"
    runner = NEXT_Stereo_cls(str(path))
    session = runner.ort_session
    assert [o.name for o in session.get_outputs()] == ["output", "pupil", "feat", "tap"]
    assert runner.feat_dim == feat_dim(session) == 216 and runner.tap_shape == tap_shape(session) == (48, 3, 3)
    assert tap_output_index(session) == 3
    meta = session.get_modelmeta().custom_metadata_map
    assert meta["preprocess"] == "rgb-raw-0-255" and "training_recipe" not in meta and "run" not in meta
    x = export_ref["input"].astype(np.float32)
    for row in range(len(x)):
        out = runner.forward(x[row : row + 1])
        np.testing.assert_allclose(out, export_ref["output"][row], atol=tol)
        np.testing.assert_allclose(runner.last_raw_pupil, export_ref["pupil"][row], atol=tol)
        for key, got in (("feat", runner.last_raw_feat), ("tap", runner.last_raw_tap)):
            want = export_ref[key][row]
            assert got.dtype == np.float32 and got.shape == want.shape
            assert np.abs(got - want).max() <= rel * np.abs(want).max()
    assert not np.any(runner.last_raw_feat[1]) and not np.any(runner.last_raw_tap[1])
    assert np.any(runner.last_raw_tap[0])


def test_the_mono_runner_reads_the_tap_of_a_sanitized_export(monkeypatch):
    import next_model

    monkeypatch.setattr(next_model, "model_file_for_variant", lambda variant: str(_FIXTURES / "NEXT_TAP_FIXTURE.onnx"))
    algo = next_model.NEXT_cls("ETVR", eye_id=EyeId.LEFT)
    frame = np.full((120, 120, 3), 128, np.uint8)
    frame[40:80, 50:90] = 30
    algo.run(frame)
    assert algo.last_tap.shape == (2, 48, 3, 3) and algo.last_feat.shape == (2, 216)
    assert np.any(algo.last_tap[0]) and not np.any(algo.last_tap[1])


def test_smart_calib_refinement_fits_and_applies_on_a_real_export(export_ref):
    runner = NEXT_Stereo_cls(str(_FIXTURES / "NEXT_TAP_FIXTURE.onnx"))
    refinement = nr.NextRefinement("NEXT_TAP_FIXTURE.onnx", runner.feat_dim, runner.tap_shape)
    runner.refinement = refinement
    rng = np.random.default_rng(12)
    base = export_ref["input"][0].astype(np.float32)
    valid = {EyeId.LEFT: True, EyeId.RIGHT: True}
    targets, dot_frames, offset = {}, {}, np.array([0.2, -0.1])
    refinement.start_recording()
    for dot, (tx, ty) in enumerate(_SMARTCAL_DOTS[:9]):
        start = len(refinement._recording)
        for _ in range(8):
            shifted = np.roll(base, (round(-ty * 20), round(tx * 20)), axis=(1, 2))
            raw = runner.forward((shifted + rng.normal(0, 4, shifted.shape)).clip(0, 255)[None].astype(np.float32))
            raw[[1, 4]] = 0.8
            runner.postprocess(raw, valid, 0.0004, 0.9)
        dot_frames[dot] = refinement._recording[start:]
        seen = np.median([nr.pre_tanh(p.vec[6:8]) for p in dot_frames[dot]], axis=0)
        targets[dot] = np.tanh(seen + offset + 0.02 * np.array([tx, ty]))
    passes = refinement.stop_recording()
    assert len(passes) == 72 and all(p.tap is not None and p.tap.shape == (2, 48, 3, 3) for p in passes)
    state, reports = nr.fit_gaze_refinement(
        dot_frames, targets, ("fused",), refinement.model, runner.feat_dim, runner.tap_shape
    )
    assert state is not None and reports["fused"].kind in ("l1", "l3") and reports["fused"].frames == 72
    refinement.sync(SimpleNamespace(next_refine_gaze=state.to_payload(), next_refine_expression=None))
    assert refinement.gaze is not None and refinement.matches(refinement.gaze)
    raw = runner.forward(base[None])
    refined, _ = refinement.process(
        raw.copy(),
        runner.gaze_y_sign,
        runner.last_raw_feat,
        valid,
        None,
        (EyeId.LEFT, EyeId.RIGHT),
        runner.last_raw_tap,
    )
    flip = np.array([1.0, runner.gaze_y_sign])
    shift = nr.pre_tanh(refined[6:8] * flip) - nr.pre_tanh(raw[6:8] * flip)
    np.testing.assert_allclose(shift, offset, atol=0.05)
    assert np.all(np.abs(shift) <= nr.MAX_GAZE_DZ + 1e-5)


def test_an_active_expression_refinement_replaces_the_smart_calib_anchors():
    processor = next_processor(EyeId.LEFT)
    processor._next_smartcal_lid_neutral = 0.5
    processor._next_smartcal_brow_neutral = 0.25
    assert processor._next_expression_transform().lid_neutral == 0.5
    refinement = nr.NextRefinement("m.onnx", 4)
    refinement.expression = nr.ExpressionRefinement(
        model="m.onnx",
        feat_dim=4,
        eyes={"l": nr.EyeExpressionRefinement(surface=nr.LidSurface(np.r_[0.6, 0, 0, 0, 0, 0]))},
    )
    processor._next_refinement = refinement
    assert processor._next_expression_transform() == NextExpressionTransform()
    right = next_processor(EyeId.RIGHT)
    right._next_smartcal_lid_neutral = 0.5
    right._next_refinement = refinement
    assert right._next_expression_transform().lid_neutral == 0.5


def test_capture_controller_prompts_settles_and_captures_each_step_in_order():
    steps = nr.expression_steps(pupil=False)
    assert [step.name for step in steps] == [nr.STEP_NEUTRAL] * len(nr.NEUTRAL_DOTS) + [nr.STEP_CLOSED]
    controller = nr.ExpressionCaptureController(steps)
    actions, now = [], 0.0
    while not controller.done:
        actions += controller.tick(now)
        now += 0.1
    names = [value for kind, value in actions if kind == "captured"]
    assert names == [step.name for step in steps]
    assert actions[-1] == ("done", None)
    for step in steps:
        for start, end in controller.windows[step.name]:
            assert end - start == pytest.approx(step.capture_s, abs=0.11)
    first = steps[0]
    assert actions[:2] == [("text", first.text_key), ("dot", first.dot)]
    frames = [nr.PassRecord(t, np.zeros(12), None, True, True) for t in np.arange(0.0, now, 0.05)]
    by_step = controller.step_frames(frames)
    assert all(
        start <= fr.t <= end for fr in by_step[nr.STEP_CLOSED] for start, end in controller.windows[nr.STEP_CLOSED]
    )
    assert len(by_step[nr.STEP_NEUTRAL]) > len(by_step[nr.STEP_CLOSED])


def test_a_steps_settle_starts_once_its_prompt_was_shown_and_spoken():
    step = nr.CaptureStep("closed", "refine.closed", settle_s=1.0, capture_s=1.0)
    controller = nr.ExpressionCaptureController([step])
    assert controller.tick(0.0) == [("text", "refine.closed"), ("dot", (0.0, 0.0))]
    assert controller.tick(5.0) == [] and controller.tick(5.9) == []
    assert controller.tick(6.0) == [("capture", "closed")]
    assert controller.tick(6.9) == []
    assert controller.tick(7.0) == [("captured", "closed"), ("done", None)]
    assert controller.windows == {"closed": [(6.0, 7.0)]}


class _ScriptedOverlay:
    DOT_S = 0.65

    def __init__(self):
        self.now = 0.0
        self.sent = []

    def wait_for(self, signal, keep_going=None):
        if signal == next_refine_overlay.SIG_DOT_HELD:
            self.now += self.DOT_S

    def send(self, code, *values):
        self.sent.append((self.now, code, *values))

    def send_text(self, code, text):
        self.sent.append((self.now, code, text))

    def pause(self, seconds, keep_going=None):
        self.now += max(0.0, seconds)


def test_the_capture_run_speaks_every_prompt_once_and_keeps_one_beat(monkeypatch):
    import localization

    localization.init_localization("en")
    overlay, spoken, chimes = _ScriptedOverlay(), [], []
    monkeypatch.setattr(next_refine_overlay, "PlaySound", lambda path, _flags: chimes.append((overlay.now, path)))

    def speak(key):
        spoken.append((overlay.now, key))
        done = SimpleNamespace(is_set=lambda started=overlay.now: overlay.now - started >= 3.0)
        return done, 3.0

    controller = nr.ExpressionCaptureController(nr.expression_steps())
    next_refine_overlay.run_capture(overlay, controller, lambda: True, lambda: overlay.now, speak)

    assert [key for _, key in spoken] == ["refine.intro", "refine.neutral", "refine.closed"]
    texts = [entry[2] for entry in overlay.sent if entry[1] == next_refine_overlay.CMD_TEXT]
    assert texts == [localization.tr(key) for _, key in spoken]
    dots = [entry for entry in overlay.sent if entry[1] == next_refine_overlay.CMD_DOT]
    assert [entry[2:] for entry in dots] == [*nr.NEUTRAL_DOTS, (0.0, 0.0)]
    gap = next_refine_overlay.PROMPT_GAP_S
    (closed_window,) = controller.windows[nr.STEP_CLOSED]
    said_closed = spoken[-1][0]
    assert closed_window[0] == pytest.approx(said_closed + 3.0 + gap + 1.5, abs=0.15)
    starts = [start for start, _ in controller.windows[nr.STEP_NEUTRAL]]
    assert np.diff(starts) == pytest.approx(np.diff(starts)[0], abs=0.11)
    assert all(
        end - start == pytest.approx(1.5, abs=0.11) for windows in controller.windows.values() for start, end in windows
    )
    assert len(chimes) == 1 and chimes[0][0] == pytest.approx(closed_window[1], abs=0.11)
    codes = [entry[1] for entry in overlay.sent]
    assert codes.index(next_refine_overlay.CMD_START_PASS) < codes.index(next_refine_overlay.CMD_DOT)
    assert codes[-1] == next_refine_overlay.CMD_END_PASS


@pytest.mark.parametrize("applied", [True, False])
def test_xrizer_refinement_result_uses_the_capture_session(monkeypatch, tmp_path, applied):
    from calibration_state import var
    from tests import interactive_overlay
    from utils import overlay_launch

    run = interactive_overlay.install(monkeypatch, tmp_path, "xrizer")
    commands = run()
    refinement = Mock()
    monkeypatch.setattr(next_refine_overlay, "active_refinement", lambda: refinement)
    monkeypatch.setattr(next_refine_overlay, "fit_and_store", lambda *_: object() if applied else None)
    monkeypatch.setattr(overlay_launch, "sys", SimpleNamespace(platform="linux"))
    monkeypatch.setattr(overlay_launch, "RESULT_HOLD_S", 0.05)
    monkeypatch.setattr(overlay_launch, "PlaySound", Mock())
    monkeypatch.setattr(overlay_launch, "show_toast", lambda *a, **kw: pytest.fail("second OpenVR session"))

    def capture(overlay, controller):
        overlay.wait_for(overlay_launch.SIG_READY)
        overlay.send(overlay_launch.CMD_START_PASS)
        overlay.wait_for(overlay_launch.SIG_PASS_RUNNING)
        overlay.send(overlay_launch.CMD_END_PASS)
        overlay.wait_for(overlay_launch.SIG_PASS_ENDED)

    monkeypatch.setattr(next_refine_overlay, "run_capture", capture)
    next_refine_overlay.next_expression_refine_overlay(SimpleNamespace(), Mock()).wait(timeout=5)
    expected = "Refinement Applied!" if applied else "Refinement not applied"
    assert commands.read_text().splitlines() == ["110", "119", f"50 {expected}", "200"]
    assert run.launched == [("interactive",)]
    assert not var.overlay_active and not refinement.suspend_expression


def test_a_prompt_that_could_not_be_spoken_stays_up_for_as_long_as_it_takes_to_read():
    overlay = _ScriptedOverlay()
    unspoken = SimpleNamespace(is_set=lambda: True)
    next_refine_overlay.wait_spoken(overlay, (unspoken, 4.0), lambda: True, lambda: overlay.now)
    assert overlay.now == pytest.approx(4.0 + next_refine_overlay.PROMPT_GAP_S, abs=0.05)
    assert next_refine_overlay._sentences("Close your eyes gently\nOpen them at the chime.") == (
        "Close your eyes gently. Open them at the chime."
    )


def test_every_prompt_key_exists_in_english():
    import os

    from localization import _lang_dir, _load_toml, _lookup

    english = _load_toml(os.path.join(_lang_dir(), "en.toml"))
    for step in nr.expression_steps(pupil=True):
        assert _lookup(english, step.text_key)
    for key in ("refine.intro", "refine.applied", "refine.not_applied", "refine.failed", "refine.no_model"):
        assert _lookup(english, key)


def test_linear_tap_ridge_handles_out_of_unit_gaze_and_round_trips_v4():
    rng = np.random.default_rng(31)
    C, H, W = 12, 3, 3
    d_tap = 2 * C * H * W
    dots = _SMARTCAL_DOTS * 1.25
    mix_tap = rng.normal(size=(3, d_tap))
    dot_frames, targets = {}, {}
    for idx, (tx, ty) in enumerate(dots):
        frames = []
        for _ in range(8):
            s = rng.normal()
            g = np.array([tx + 0.25 * s, ty - 0.2 * s], dtype=np.float64)
            tap_flat = np.r_[tx, ty, s] @ mix_tap + 0.02 * rng.normal(size=d_tap)
            tap = tap_flat.reshape(2, C, H, W).astype(np.float16)
            vec = np.r_[0.5, 0.8, 0.0, 0.5, 0.8, 0.0, g, g, g]
            frames.append(nr.PassRecord(0.0, vec, rng.normal(size=(2, 8)), True, True, None, tap))
        dot_frames[idx] = frames
        targets[idx] = np.array([tx, ty], dtype=np.float64)

    state, reports = nr.fit_gaze_refinement(dot_frames, targets, ("fused",), "m_lin.onnx", 8, (C, H, W), linear=True)
    assert state is not None and state.linear is True
    assert reports["fused"].kind == "tap_l1" and "fused" in state.tap_slots and "fused" not in state.slots
    payload = state.to_payload()
    loaded = nr.GazeRefinement.from_payload(payload)
    assert loaded.linear is True and "fused" in loaded.tap_slots

    # Must evaluate cleanly on |g| > 1.0 even with feat=None
    test_t = np.array([1.2, -1.15])
    s = 1.1
    g_raw = test_t + np.array([0.25 * s, -0.2 * s])
    tap_test = (np.r_[test_t, s] @ mix_tap).reshape(2, C, H, W).astype(np.float32)
    vec = np.r_[0.5, 0.8, 0.0, 0.5, 0.8, 0.0, g_raw, g_raw, g_raw]
    out = loaded.apply(vec, None, True, True, tap_test)
    assert np.linalg.norm(out[6:8] - test_t) < 0.25 * np.linalg.norm(g_raw - test_t)
    assert out[6] > 1.05 and out[7] < -1.05


def test_invert_mapping_with_linear_limit_solves_beyond_unit_range():
    p_clipped = nr.invert_mapping(lambda x, y: (0.5 * x, 0.5 * y), (0.65, -0.6), (1.0, -1.0))
    assert p_clipped is None
    p_linear = nr.invert_mapping(lambda x, y: (0.5 * x, 0.5 * y), (0.65, -0.6), (1.0, -1.0), limit=nr.LINEAR_GAZE_LIMIT)
    assert p_linear is not None
    np.testing.assert_allclose(p_linear, [1.3, -1.2], atol=1e-4)


def test_fit_session_gaze_refinement_skips_dropped_dots_and_trims_mad_outliers():
    settings, baseconfig, eps = _calibration()
    rng, mix = np.random.default_rng(41), np.random.default_rng(42).normal(size=(3, _SESSION_D))
    passes, events, layout = _session_capture(eps, settings, rng, mix)
    # Inject wild outlier frame into dot 1 and mark dot 8 as dropped by SmartCal
    bad_frame = dataclasses.replace(passes[10], vec=passes[10].vec.copy())
    bad_frame.vec[6:12] = [0.95, -0.95, 0.95, -0.95, 0.95, -0.95]
    passes.append(bad_frame)
    eps[0]._next_smartcal_dropped = {8}
    refinement = nr.NextRefinement("m.onnx", _SESSION_D // 2, linear=True)
    state = fit_session_gaze_refinement(refinement, eps, settings, baseconfig, passes, events, None, layout)
    assert state is not None and state.linear is True


def test_runner_skips_feat_and_tap_fetches_when_refinement_is_idle():
    fetched = []

    class _TrackingSession:
        def __init__(self, outputs):
            self.outputs = outputs
            self.by_name = {name: np.asarray(value, dtype=np.float32) for name, _, value in outputs}

        def get_outputs(self):
            return [SimpleNamespace(name=name, shape=shape) for name, shape, _ in self.outputs]

        def run(self, names, _inputs):
            fetched.append(names)
            if names is None:
                return [self.by_name[n] for n, _, _ in self.outputs]
            return [self.by_name[n] for n in names]

    session = _TrackingSession(
        [
            ("output", ["b", 12], np.zeros((1, 12))),
            ("pupil", ["b", 2], np.ones((1, 2))),
            ("feat", ["b", 2, 6], np.ones((1, 2, 6))),
            ("tap", ["b", 2, 4, 2, 2], np.ones((1, 2, 4, 2, 2))),
        ]
    )
    runner = NEXT_Stereo_cls.__new__(NEXT_Stereo_cls)
    runner.ort_session = session
    runner.input_name = "input"
    runner.input_dtype = np.float32
    runner.uses_directml = False
    runner.pupil_index, runner.feat_index, runner.tap_index = 1, 2, 3
    runner._output_names = ["output", "pupil", "feat", "tap"]
    runner.refinement = nr.NextRefinement("m.onnx", 6, (4, 2, 2), linear=True)

    x = np.zeros((1, 6, 4, 4), dtype=np.float32)
    # Idle: neither feat nor tap fetched
    runner.forward(x)
    assert fetched[-1] == ["output", "pupil"]
    assert runner.last_raw_feat is None and runner.last_raw_tap is None

    # Active tap_slots only: tap fetched, feat skipped
    tap_adapter = nr.ResidualAdapter(
        b=np.zeros(2), U=np.zeros((2 * 4 * 2 * 2, 2)), mu=np.zeros(2 * 4 * 2 * 2), sd=np.ones(2 * 4 * 2 * 2)
    )
    runner.refinement.gaze = nr.GazeRefinement(
        model=nr.model_key("m.onnx"), feat_dim=6, tap_shape=(4, 2, 2), tap_slots={"fused": tap_adapter}, linear=True
    )
    runner.forward(x)
    assert fetched[-1] == ["output", "pupil", "tap"]
    assert runner.last_raw_feat is None and runner.last_raw_tap is not None

    # Recording: both feat and tap fetched
    runner.refinement.start_recording()
    runner.forward(x)
    assert fetched[-1] == ["output", "pupil", "feat", "tap"]
    assert runner.last_raw_feat is not None and runner.last_raw_tap is not None
    runner.refinement.stop_recording()
