"""A pass the Quest ran goes through the PC's own NEXT filtering (quest_next)."""

import numpy as np
import pytest

from eye import EyeId
from next_stereo_model import StereoNextCoordinator, stereo_model_file
from quest_link import QuestPass
from quest_next import RemoteNextCoordinator, remote_coordinator

RAW = np.array([0.5, 0.7, 0.1, 0.4, 0.6, 0.0, 0.2, -0.3, 0.25, -0.35, 0.15, -0.25], dtype=np.float32)
BOTH = {EyeId.LEFT: True, EyeId.RIGHT: True}


class _HalvingFilter:
    """Stands in for the One-Euro filter, whose state depends on the wall clock."""

    def __init__(self, size):
        self.min_cutoff = np.zeros(size, dtype=np.float32)
        self.beta = np.zeros(size, dtype=np.float32)

    def __call__(self, values):
        return np.asarray(values, dtype=np.float32) * 0.5


@pytest.fixture(scope="module")
def base():
    return StereoNextCoordinator(stereo_model_file("ETVR"))


def quest_pass(seq, raw=RAW, valid=BOTH):
    return QuestPass(seq, raw, np.array([0.4, 0.5], dtype=np.float32), valid, 1.0, "NEXT_ETVR_121026.onnx")


def test_the_pc_filters_the_quests_pass_and_never_runs_its_own_model(base, monkeypatch):
    monkeypatch.setattr(base.runner.ort_session, "run", lambda *a, **k: pytest.fail("the PC model ran"), raising=False)
    passes = [quest_pass(1)]
    coord = RemoteNextCoordinator(base, latest=lambda: passes[-1])

    # What a local pass with the same model output gives.
    local = StereoNextCoordinator(stereo_model_file("ETVR")).runner
    local.one_euro_filter = base.runner.one_euro_filter = _HalvingFilter(8)
    local.last_raw_pupil = np.array([0.4, 0.5], dtype=np.float32)
    expected = local.postprocess(RAW.copy(), BOTH, 1.0, 0.0)

    coord.submit(EyeId.LEFT, None, 0.0)
    gaze_x, gaze_y, brow, lid, squeeze = coord.run(EyeId.LEFT, 1.0, 0.0)
    assert (brow, lid, squeeze, gaze_x, gaze_y) == pytest.approx(tuple(expected[[0, 1, 2, 6, 7]]), abs=1e-6)
    assert (brow, lid) == pytest.approx((RAW[0] / 2, RAW[1] / 2), abs=1e-6)
    assert coord.raw_gaze() == pytest.approx((RAW[6], RAW[7] * base.runner.gaze_y_sign), abs=1e-6)
    assert base.runner.last_pupil == pytest.approx(local.last_pupil)
    first = coord.served_pass(EyeId.LEFT)
    assert first.both_eyes and first.raw_eye_gaze is not None

    # The other eye reuses the pass; a new one from the Quest is a new pass.
    assert coord.run(EyeId.RIGHT, 1.0, 0.0)[3] == pytest.approx(expected[4], abs=1e-6)
    assert coord.served_pass(EyeId.RIGHT).pass_id == first.pass_id
    passes.append(quest_pass(2, valid={EyeId.LEFT: True, EyeId.RIGHT: False}))
    coord.run(EyeId.LEFT, 1.0, 0.0)
    second = coord.served_pass(EyeId.LEFT)
    assert second.pass_id == first.pass_id + 1 and not second.both_eyes


def test_calibration_finds_the_same_refinement_as_with_local_cameras(base):
    remote = remote_coordinator(base)
    assert remote is remote_coordinator(base)
    assert remote.refinement is base.refinement
    assert remote_coordinator(None) is None
