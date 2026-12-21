# The model's own gaze scale, and what the basic calibration does with it

import math
from types import SimpleNamespace

import numpy as np
import pytest

from eye import EyeId
from next_model import HMD_TYPES, MODEL_GAZE_RANGE_DEG
from next_processing import NextProcessingMixin
from next_smartcal import (
    NEXT_SMARTCAL_DOTS,
    SmartCalEyeResult,
    _fit_basic,
    current_gaze_tangents,
    next_smartcal_dot_tangents,
    smartcal_gaze_to_tangents,
)


def _settings(variant="ETVR"):
    return SimpleNamespace(
        gui_model_variant=variant,
        gui_NEXT_gaze_mode="fused",
        gui_NEXT_calib_lids_brows=False,
        gui_gaze_yaw_max_deg=40.0,
        gui_gaze_pitch_up_deg=15.0,
        gui_gaze_pitch_down_deg=40.0,
    )


def _eye(raw=None):
    return SimpleNamespace(
        eye_id=EyeId.LEFT,
        _next_smartcal_samples={dot: [(x, y, 0.8, 0.5)] * 8 for dot, (x, y) in (raw or {}).items()},
        config=SimpleNamespace(),
        _next_smartcal_w=None,
        _next_smartcal_b=None,
        _next_smartcal_warp=None,
    )


def _angles(tangents):
    return tuple(math.degrees(math.atan(t)) for t in tangents)


@pytest.mark.parametrize("variant", [*HMD_TYPES, "BSB XL", "TOBII"])
def test_uncalibrated_gaze_reads_as_the_angle_the_model_was_trained_to_say(variant):
    yaw, up, down = {"BSB XL": (30.5, 20.0, 40.0), "TOBII": (35.6, 20.0, 40.0)}.get(variant) or MODEL_GAZE_RANGE_DEG[
        variant
    ]
    settings = _settings(variant)
    assert _angles(current_gaze_tangents(_eye(), 1.0, 1.0, settings)) == pytest.approx((yaw, up))
    assert _angles(current_gaze_tangents(_eye(), -1.0, -1.0, settings)) == pytest.approx((-yaw, -down))


class _Out(NextProcessingMixin):
    def __init__(self, settings):
        self.settings = settings
        self._next_gaze_space = "norm"
        self._next_smartcal_w = self._next_smartcal_b = None


def test_the_output_keeps_its_own_scale():
    settings = _settings()
    raw = math.tan(math.radians(9.0)) / math.tan(math.radians(20.0))
    x, y, scaled = _Out(settings)._next_gaze_out(0.5, raw)
    assert scaled
    assert _angles(smartcal_gaze_to_tangents(x, y, settings))[1] == pytest.approx(9.0)
    assert _angles(smartcal_gaze_to_tangents(x, y, settings))[0] == pytest.approx(
        math.degrees(math.atan(0.5 * math.tan(math.radians(36.0))))
    )


def _camera(tangent, up=1.0, down=1.0):
    yaw, top, bottom = (math.tan(math.radians(v)) for v in MODEL_GAZE_RANGE_DEG["ETVR"])
    x, y = tangent
    return 0.9 * x / yaw + 0.04, (up * y / top if y >= 0.0 else down * y / bottom) - 0.03


def _basic(up=1.0, down=1.0, noise=0.0, seed=0):
    tangents = next_smartcal_dot_tangents((30.0, 20.0, -28.0, 0.0))
    rng = np.random.default_rng(seed)
    medians = {dot: tuple(np.add(_camera(t, up, down), rng.normal(0.0, noise, 2))) for dot, t in enumerate(tangents)}
    result = SmartCalEyeResult(eye=EyeId.LEFT, dots_total=len(tangents))
    fit = _fit_basic(medians, tangents, NEXT_SMARTCAL_DOTS, _settings(), result)
    assert fit is not None, result.reason
    top, bottom = (math.tan(math.radians(v)) for v in MODEL_GAZE_RANGE_DEG["ETVR"][1:])
    return fit[0][5] / top, fit[0][3] / bottom, fit


def test_the_basic_calibration_corrects_up_without_stretching_down():
    s_up, s_down, (w, b, _) = _basic(up=0.6, down=0.95, noise=0.01)
    assert s_up == pytest.approx(1 / 0.6, rel=0.12)
    assert s_down == pytest.approx(1 / 0.95, rel=0.12)
    ep = _eye()
    ep._next_smartcal_w, ep._next_smartcal_b, ep._next_smartcal_warp = w, b, "angle"
    raw = _camera((0.0, math.tan(math.radians(18.0))), 0.6, 0.95)
    assert _angles(current_gaze_tangents(ep, *raw, _settings()))[1] == pytest.approx(18.0, abs=1.5)


def test_the_basic_calibration_stretches_both_alike_where_up_and_down_agree():
    s_up, s_down, _ = _basic(up=0.7, down=0.7, noise=0.01)
    assert s_up == pytest.approx(s_down, rel=0.1)


@pytest.mark.parametrize("up, down", [(0.2, 1.0), (1.0, 0.2)])
def test_one_direction_is_never_stretched_more_than_twice_the_other(up, down):
    s_up, s_down, _ = _basic(up=up, down=down)
    assert max(s_up, s_down) / min(s_up, s_down) <= 2.0 + 1e-9
