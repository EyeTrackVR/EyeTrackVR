# Golden data for tests/next/test_next_model.cpp, test_next_stereo_model.cpp and test_next_filters.cpp, made by the Python modules.
# Run from the repository with PYTHONPATH=eyetrackapp:. and HOME set to a temporary folder

import json
import pathlib
import time
from collections import deque

import numpy as np

import next_model
import next_stereo_model
import one_euro_filter
from eye import EyeId
from next_eye_coupling import NextExpressionCoupler, brow_sync_range, lid_sync_range
from next_eye_gaze import PerEyeGaze, SquintYHold
from next_smooth import Smoother
from next_stereo_model import NEXT_Stereo_cls, SharedPass, StereoNextCoordinator

OUT = pathlib.Path(__file__).resolve().parent.parent / "fixtures" / "next"
L, R = EyeId.LEFT, EyeId.RIGHT
clock = [0.0]
time.perf_counter = lambda: clock[0]
one_euro_filter.perf_counter = lambda: clock[0]


def save(name, data):
    (OUT / name).write_text(json.dumps(data, separators=(",", ":")) + "\n")


def nums(values):
    return None if values is None else [None if v is None else round(float(v), 7) for v in values]


def valid_of(left, right):
    return {L: bool(left), R: bool(right)}


# -- the filters alone --


def signal(count, seed):
    # Gaze that rests, jumps and drifts, blinks, a wink, frames without one or both eyes, uneven frame times
    rng = np.random.default_rng(seed)
    t, gaze, frames = 10.0, np.zeros(2), []
    for i in range(count):
        t += (0.004, 0.0083, 0.0167, 0.0111)[i // 7 % 4]
        if i % 41 == 40:
            t += 0.3
        if i % 31 == 12:
            gaze = rng.uniform(-0.7, 0.7, 2)
        gaze = gaze + np.array((0.006, -0.003)) * (i // 25 % 2)
        lids = [0.85, 0.8]
        if i % 47 in (20, 21, 22, 23):
            lids = [0.05, 0.08]
        if 100 <= i < 135:
            lids[0] = 0.1
        if i % 47 in (24, 25):
            lids = [0.45, 0.5]
        values = np.concatenate(
            (
                [0.5 + 0.2 * (i // 30 % 2), lids[0], 0.1, 0.45, lids[1], 0.3 * (i // 50 % 2)],
                gaze,
                gaze + (0.06, 0.01),
                gaze - (0.05, 0.02),
            )
        ) + rng.normal(0, 0.012, 12)
        valid = (not (60 <= i < 72 or 150 <= i < 154), not (90 <= i < 95 or 150 <= i < 154))
        pupil = [round(float(v), 4) for v in (0.4 + rng.normal(0, 0.05), 1.02 - rng.uniform(0, 0.5))]
        frames.append((round(t, 5), [round(float(v), 4) for v in values], valid, pupil))
    return frames


class Runner(NEXT_Stereo_cls):
    def __init__(self, gaze_space):
        self.gaze_space, self.gaze_y_sign = gaze_space, -1.0
        self.one_euro_filter = one_euro_filter.OneEuroFilter(np.zeros(8, dtype=np.float32), step_s=1 / 120)
        self._brow_l_window, self._brow_r_window = next_model.TimedMedian(5), next_model.TimedMedian(5)
        self._gaze_x_window, self._gaze_y_window = next_model.TimedMedian(3), next_model.TimedMedian(3)
        self._last_expr = {L: None, R: None}
        self.init_eye_gaze_state()


def stereo(gaze_space, size, pupils, seed):
    clock[0] = 10.0
    runner, passes = Runner(gaze_space), []
    for i, (t, values, valid, pupil) in enumerate(signal(180, seed)):
        clock[0] = t
        cutoff, beta = ((0.003162, 1.525), (0.0004, 0.9), (0.05, 0.2))[i // 60]
        pupil = pupil if pupils and i % 29 else None
        runner.last_raw_pupil = None if pupil is None else np.array(pupil, dtype=np.float32)
        out = runner.postprocess(np.array(values[:size], dtype=np.float32), valid_of(*valid), cutoff, beta)
        want = [nums(out), nums(runner.last_eye_gaze), nums(runner.last_raw_eye_gaze), nums(runner.last_dfr_eye_gaze)]
        passes.append(
            [t, values[:size], valid, pupil, cutoff, beta, *want, nums(runner.last_pupil), nums(runner.last_dfr_gaze)]
        )
    return {"tangents": gaze_space == "tan", "passes": passes}


def smoother():
    smooth, rows = Smoother(), []
    for t, values, valid, _ in signal(180, 5):
        rows.append([t, values, valid, nums(smooth(t, values, *valid))])
    return rows


class Transform:
    def __init__(self, gain):
        self.gain = gain

    def openness(self, lid, squeeze):
        open_ = lid * (1.0 - squeeze)
        return open_, open_ * self.gain

    def brow(self, brow):
        return brow * self.gain


def coupling():
    coupler, rows = NextExpressionCoupler(), []
    coupler.publish(L, Transform(1.0))
    coupler.publish(R, Transform(0.9))
    lid, brow = lid_sync_range(55), brow_sync_range(80)
    passes = [
        SharedPass(i, np.array(values[:8], dtype=np.float32), valid[0] and valid[1], t)
        for i, (t, values, valid, _) in enumerate(signal(180, 6))
    ]
    # The left eye always asks one pass late
    for i, shared in enumerate(passes):
        right = coupler.couple(R, shared, lid, brow)
        left = coupler.couple(L, passes[i - 1], lid, brow) if i else None
        rows.append([shared.ts, nums(shared.result), shared.both_eyes, nums(right), nums(left)])
    return rows


def squint():
    hold = SquintYHold()
    return [round(hold.apply(values[7], values[1], t), 7) for t, values, _, _ in signal(180, 5)]


def per_eye():
    tracker, rows = PerEyeGaze(), []
    for t, values, valid, _ in signal(180, 7):
        gaze = np.array(values[8:12], dtype=np.float32)
        out = tracker.update(gaze, *valid, values[1], values[4], t)
        rows.append([t, values[8:12], valid, values[1], values[4], nums(out)])
    return rows


# -- whole models on synthetic pictures --


def picture(size, cx, cy, opening):
    # next_helpers.hpp draws the same, in whole numbers
    y, x = np.mgrid[0:size, 0:size]
    d = (x - cx) ** 2 + (y - cy) ** 2
    v = 150 + (x * 3 + y * 5) % 23
    v = np.where(d < (size // 5) ** 2, 95 + (x + y) % 7, v)
    v = np.where(d < (size // 11) ** 2, 18, v)
    v = np.where(np.abs(y - size // 2) > opening, 120 + (x + 2 * y) % 31, v)
    return np.stack((v, v + 8, v + 16), axis=-1).astype(np.uint8)


def events():
    # [time, "submit", eye, capture time, picture] and [time, "run", eye]
    out, t = [], 100.0

    def where(i):
        return [120 + (i * 11) % 50 - 25, 115 + (i * 7) % 30 - 15, 0 if i % 13 in (7, 8) else 60]

    def frame(eye, i, late=0.0, pose=None):
        nonlocal t
        t = round(t + 0.004, 4)
        out.append([t, "submit", eye, round(t - 0.003 - late, 4), pose or where(i)])
        out.append([round(t + 0.0005, 4), "run", eye])

    for i in range(3):  # one camera
        frame("left", i)
    for i in range(3, 14):  # both
        frame("left", i)
        frame("right", i + 5)
        if i % 4 == 0:
            out.append([round(t + 0.001, 4), "run", "left"])
    for _ in range(3):  # late, but both rest
        frame("left", 1, 0.0, [120, 120, 60])
        frame("right", 1, 0.06, [124, 118, 60])
    for i in range(20, 24):  # late and moving
        frame("right", i)
        frame("left", i, 0.07)
    t += 0.4
    out.append([round(t, 4), "run", "left"])
    frame("left", 24, 0.3)  # too old to use
    for i in range(30, 33):
        frame("right", i)
    for i in range(33, 37):
        frame("left", i)
        frame("right", i)
    return out


def shared_model(path, script):
    clock[0] = 100.0
    coord, rows = StereoNextCoordinator(str(path)), []
    for event in script:
        clock[0] = event[0]
        eye = L if event[2] == "left" else R
        if event[1] == "submit":
            coord.submit(eye, picture(240, *event[4]), event[3])
            continue
        out = coord.run(eye, 0.003162, 1.525)
        p = coord.served_pass(eye)
        raw = [*p.raw_gaze, *p.raw_eye_gaze]
        rows.append(
            [
                p.pass_id,
                coord.last_mode,
                p.both_eyes,
                nums(raw),
                nums(out),
                nums(p.eye_gaze),
                nums(p.dfr_eye_gaze),
                nums(p.pupil),
            ]
        )
    return rows


def one_eye_model(eye, script):
    clock[0] = 100.0
    runner, rows = next_model.NEXT_cls("ETVR", eye_id=eye), []
    for event in script:
        clock[0] = event[0]
        if event[1] == "submit" and event[2] == ("left" if eye == L else "right"):
            out = runner.run(picture(240, *event[4]), 0.003162, 1.525)
            rows.append(
                [
                    nums(out),
                    nums(runner.last_raw_gaze),
                    None if runner.last_pupil is None else round(runner.last_pupil, 7),
                ]
            )
    return rows


# -- the input of a model that takes several frames and normalized pictures --


class RecordingSession:
    def run(self, _outputs, inputs):
        self.input = inputs["input"]
        return [np.zeros((1, 5), dtype=np.float32)]


def input_tensors():
    poses = [[4 + 3 * i, 10 + i, 9] for i in range(6)]
    runner = NEXT_Stereo_cls.__new__(NEXT_Stereo_cls)
    runner.input_size, runner.raw_input, runner.input_dtype = 8, False, np.float32
    runner.temporal_frames, runner.frame_stride = 3, 2
    runner.black = ((np.zeros((3, 8, 8), dtype=np.float32) - next_stereo_model._MEAN) / next_stereo_model._STD).astype(
        np.float32
    )
    coord = StereoNextCoordinator.__new__(StereoNextCoordinator)
    coord.runner = runner
    history = [next_stereo_model._Frame(i, picture(24, *pose)) for i, pose in enumerate(poses)]
    shared = coord._build_input({L: history, R: []}, valid_of(True, False))

    mono = next_model.NEXT_cls.__new__(next_model.NEXT_cls)
    mono.input_size, mono.raw_input, mono.input_dtype, mono.uses_directml = 8, False, np.float32, False
    mono.temporal_frames, mono.frame_stride, mono.input_name = 3, 2, "input"
    mono._frame_history, mono.ort_session = deque(maxlen=5), RecordingSession()
    mono.one_euro_filter = one_euro_filter.OneEuroFilter(np.zeros(5, dtype=np.float32))
    mono._brow_window = mono._gaze_x_window = mono._gaze_y_window = lambda value, now: value
    for pose in poses:
        mono.run(picture(24, *pose))
    return {"poses": poses, "shared": nums(shared.ravel()), "one_eye": nums(mono.ort_session.input.ravel())}


if __name__ == "__main__":
    save(
        "filters.json",
        {
            "stereo": [stereo("norm", 12, True, 1), stereo("tan", 12, False, 2)],
            "stereo_8": stereo("norm", 8, False, 3),
            "smoother": smoother(),
            "coupling": coupling(),
            "per_eye": per_eye(),
            "squint": squint(),
        },
    )
    script = events()
    fixtures = pathlib.Path(__file__).resolve().parents[3] / "tests" / "fixtures"
    save(
        "models.json",
        {
            "events": script,
            "tap": shared_model(fixtures / "NEXT_TAP_FIXTURE.onnx", script),
            "tap_fp16": shared_model(fixtures / "NEXT_TAP_FIXTURE.fp16.onnx", script),
            "etvr": shared_model("assets/models/NEXT_ETVR_122126.onnx", script),
            "etvr_left": one_eye_model(L, script),
            "etvr_right": one_eye_model(R, script),
            "input": input_tensors(),
        },
    )
