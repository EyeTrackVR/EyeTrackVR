from __future__ import annotations

import logging
import os
import threading
from collections import deque

import numpy as np

import quest_link
from eye import EyeId
from next_stereo_model import StereoNextCoordinator

logger = logging.getLogger(__name__)

_NO_PASS = quest_link.QuestPass(
    -1, np.zeros(12, dtype=np.float32), None, {EyeId.LEFT: False, EyeId.RIGHT: False}, 0.0, ""
)


class _RemoteRunner:
    def __init__(self, runner):
        self._runner = runner

    def __getattr__(self, name):
        return getattr(self._runner, name)

    def forward(self, quest_pass) -> np.ndarray:
        runner = self._runner
        runner.last_raw_pupil = None if quest_pass.pupil is None else quest_pass.pupil.copy()
        sq = getattr(quest_pass, "squint", None)
        runner.last_raw_squint = None if sq is None else sq.copy()
        runner.last_raw_feat = None
        runner.last_raw_tap = None
        return quest_pass.raw.copy()


class RemoteNextCoordinator(StereoNextCoordinator):
    def __init__(self, base: StereoNextCoordinator, latest=quest_link.latest_pass):
        self.__dict__.update(base.__dict__)
        self.runner = _RemoteRunner(base.runner)
        self._latest = latest
        self._state_lock = threading.Lock()
        self._submitted = threading.Condition(self._state_lock)
        self._hist = {EyeId.LEFT: deque(maxlen=1), EyeId.RIGHT: deque(maxlen=1)}
        self._ver = {EyeId.LEFT: 0, EyeId.RIGHT: 0}
        self._result = None
        self._raw_gaze = None
        self._dfr_gaze = None
        self._result_ver = None
        self._result_ts = {EyeId.LEFT: None, EyeId.RIGHT: None}
        self._pass = None
        self._served = {EyeId.LEFT: None, EyeId.RIGHT: None}
        self.supports_single_eye = True
        self.paired = False
        self._seq = None
        self._taken = _NO_PASS
        self._model_checked = None

    def submit(self, eye_id, bgr_frame, capture_ts) -> None:
        pass

    def peer_active(self, eye_id) -> bool:
        return True

    def run(self, eye_id, base_cutoff: float, base_beta: float):
        self.paired = False
        newest = self._latest()
        with self._state_lock:
            seq = None if newest is None else newest.seq
            if seq != self._seq:
                self._seq = seq
                self._taken = newest or _NO_PASS
                self._ver[EyeId.LEFT] += 1
        return super().run(eye_id, base_cutoff, base_beta)

    def _policy(self, snapshot: dict, now: float):
        self._check_model(self._taken.model)
        return dict(self._taken.valid), 0.0, "quest"

    def _build_input(self, snapshot: dict, valid: dict):
        return self._taken

    def _check_model(self, model: str) -> None:
        global model_mismatch
        if not model or model == self._model_checked:
            return
        self._model_checked = model
        local = os.path.basename(str(self.runner.model_path))
        model_mismatch = model != local
        if model_mismatch:
            logger.warning(
                "The Quest tracks with %s but this PC has %s selected. "
                "Pick the matching NEXT model here or tracking and Smart Calib will be off.",
                model,
                local,
            )


model_mismatch = False


def remote_coordinator(base):
    if base is None or not getattr(base, "supports_single_eye", False):
        return None
    remote = getattr(base, "_quest_remote", None)
    if remote is None:
        remote = base._quest_remote = RemoteNextCoordinator(base)
    return remote
