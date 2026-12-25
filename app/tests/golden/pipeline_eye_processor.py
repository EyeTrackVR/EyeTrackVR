# Golden data for tests/pipeline/test_eye_processor_golden.cpp: whole frame sequences through Python's EyeProcessor.
# Run from the repository with PYTHONPATH=eyetrackapp:. and HOME set to a temporary folder

import json
import math
import pathlib
import queue
import threading
import time

import cv2
import numpy as np

import calibration_state
import eye_processor
import leap
import next_processing
import next_stereo_model
import one_euro_filter
import osc_calibrate_filter
from config import EyeTrackConfig
from eye import EyeId
from eye_processor import EyeProcessor
from osc.osc_message import OSCMessageType
from utils.user_data import user_data_path

FIXTURES = pathlib.Path(__file__).resolve().parent.parent / "fixtures"
L, R = EyeId.LEFT, EyeId.RIGHT
MODEL = "NEXT_ETVR_122126.onnx"
clock = [0.0]
one_euro_filter.perf_counter = lambda: clock[0]
osc_calibrate_filter.PlaySound = lambda *_: None
EyeTrackConfig.save = lambda *_, **__: None
real_coordinator = eye_processor.get_stereo_coordinator


class NoTimer:
    def __init__(self, *_args):
        pass

    def start(self):
        pass


class Once:
    # Holds one frame, and ends the tracking loop when that asks for another
    def __init__(self, cancelled):
        self.cancelled, self.frame = cancelled, None

    def get_nowait(self):
        if self.frame is None:
            raise queue.Empty
        frame, self.frame = self.frame, None
        return frame

    def get(self, block, timeout):
        if self.frame is None:
            self.cancelled.set()
        return self.get_nowait()


def picture(size, cx, cy, opening):
    # next/next_helpers.hpp draws the same, in whole numbers
    y, x = np.mgrid[0:size, 0:size]
    d = (x - cx) ** 2 + (y - cy) ** 2
    v = 150 + (x * 3 + y * 5) % 23
    v = np.where(d < (size // 5) ** 2, 95 + (x + y) % 7, v)
    v = np.where(d < (size // 11) ** 2, 18, v)
    v = np.where(np.abs(y - size // 2) > opening, 120 + (x + 2 * y) % 31, v)
    return np.stack((v, v + 8, v + 16), axis=-1).astype(np.uint8)


def pasted(name, x, y):
    # A picture of golden/trackers_dnn.py somewhere on a 320x240 frame
    frame = np.full((240, 320), 140, np.uint8)
    eye = cv2.imread(str(FIXTURES / "trackers" / name), cv2.IMREAD_GRAYSCALE)
    height, width = min(eye.shape[0], 240 - y), min(eye.shape[1], 320 - x)
    frame[y : y + height, x : x + width] = eye[:height, :width]
    return cv2.cvtColor(frame, cv2.COLOR_GRAY2BGR)


def draw(what):
    return picture(240, *what) if len(what) == 3 and not isinstance(what[0], str) else pasted(*what)


def number(value):
    return None if value is None or math.isnan(value) else round(float(value), 7)


def run(case):
    # case: settings and camera fields to start with, and [time, eye, picture, changes] per frame
    for eye in ("LEFT", "RIGHT"):
        pathlib.Path(user_data_path(f"EBPD_{eye}.png")).unlink(missing_ok=True)
    next_stereo_model._coordinator_key = None  # a fresh one, on the case's clock
    config = EyeTrackConfig()
    config.eye_display_id = EyeId[case["display"]]
    settings = config.settings
    settings.gui_use_gpu = False
    settings.gui_max_tracking_speed = 0
    settings.gui_use_overlay_cal = False
    for name, value in case["settings"].items():
        setattr(settings, name, value)
    clock[0] = case["frames"][0][0] - 1.0
    eyes = {}
    for side, camera in case["cameras"].items():
        eye_config = config.left_eye if side == "left" else config.right_eye
        for name, value in camera.items():
            setattr(eye_config, name, value)
        cancelled = threading.Event()
        frames, sent = Once(cancelled), queue.Queue()
        eye = EyeProcessor(
            eye_config, settings, config, cancelled, threading.Event(), frames, queue.Queue(2), L if side == "left" else R, sent
        )
        eye._algorithm_slots_cache_key, eye._last_frame_error_log = None, -1e9
        eyes[side] = eye
    for i, (t, side, what, changes) in enumerate(case["frames"]):
        for name, value in changes.items():
            if name == "recenter":
                calibration_state.request_recenter(settings)
            else:
                setattr(settings, name, value)
        clock[0] = t
        eye = eyes[side]
        eye.capture_queue_incoming.frame = (draw(what), i, 90.0, t - 0.004)
        eye.cancellation_event.clear()
        eye._run_loop()
        if eye.leap_runner is not None:  # its result is for the next frame
            result = eye.leap_runner.algo.output_queue.get(timeout=20)
            eye.leap_runner.algo.output_queue.put(result)
        infos, brows = [], []
        while eye.osc_queue.qsize():
            message = eye.osc_queue.get()
            (infos if message.type == OSCMessageType.EYE_INFO else brows).append(message.data[1])
        (info,) = infos
        case["frames"][i].append(
            [
                info.info_type.value,
                *map(number, (info.x, info.y, info.pupil_dilation, info.blink, info.avg_velocity, info.eyebrow, info.squeeze)),
                number(info.dfr_x),
                number(info.dfr_y),
                [number(brow) for brow in brows],
            ]
        )
    for eye in eyes.values():
        if eye.leap_runner is not None:
            eye.leap_runner.shutdown()
    return case


def next_poses(count, seed=0):
    # Gaze that drifts and jumps, with blinks
    return [[95 + (i * 11 + seed) % 50, 100 + (i * 7 + seed) % 30, 0 if i % 13 in (7, 8) else 60] for i in range(count)]


FIT = {
    "next_smartcal_w": [0.676, -0.037, 0.021, 1.164, -0.003, 0.497],
    "next_smartcal_b": [0.004, 0.003],
    "next_smartcal_warp": "angle",
    "next_smartcal_lid_neutral": 0.6,
    "next_smartcal_brow_neutral": 0.4,
    "next_smartcal_model": MODEL,
}
CLASSIC = {"calib_evecs": [[1.0, 0.0], [0.0, 1.0]], "calib_axes": [45.0, 35.0]}


def mono():
    frames = [[round(200 + i * 0.011, 4), "left", pose, {}] for i, pose in enumerate(next_poses(60))]
    frames[20][3] = {"gui_flip_x_axis_left": True, "gui_flip_y_axis": True, "gui_gaze_scale_x": 1.4, "gui_gaze_scale_y": 0.7}
    frames[30][3] = {"recenter": True}
    frames[55][3] = {"leap_lid_close_threshold_left": 0.3, "leap_lid_widen_threshold_left": 0.7}
    return run({"display": "LEFT", "settings": {"gui_NEXT": True}, "cameras": {"left": {"rotation_angle": 90}}, "frames": frames})


def stereo():
    gaze_space = real_coordinator("ETVR", False).runner.gaze_space
    fit = {**FIT, "next_smartcal_gaze_space": gaze_space}
    frames = []
    for i, (left, right) in enumerate(zip(next_poses(80), next_poses(80, 6))):
        t = round(300 + i * 0.0111, 4)
        frames += [[t, "left", left, {}], [round(t + 0.003, 4), "right", right, {}]]
    frames[40][3] = {"recenter": True}
    frames[90][3] = {"gui_NEXT_gaze_mode": "independent", "gui_NEXT_squint_y_hold": True}
    frames[110][3] = {"gui_NEXT_gaze_mode": "dominant", "gui_NEXT_dominant_eye": "right", "gui_NEXT_lid_sync": 0, "recenter": True}
    frames[150][3] = {"gui_NEXT_calib_lids_brows": False, "gui_gaze_yaw_max_deg": 30.0, "gui_NEXT_lid_sync": 100}
    # The right eye has no calibration
    return run({"display": "BOTH", "settings": {"gui_NEXT": True}, "cameras": {"left": fit, "right": {}}, "frames": frames})


def pupil_poses(count):
    # The eye moves over the frame; every so often another one, half closed
    out = []
    for i in range(count):
        name = "eye_squint.png" if i % 12 in (9, 10) else "eye_open.png"
        out.append([name, 50 + (i * 5) % 23, 20 + (i * 3) % 17])
    return out


def leap_case():
    camera = {
        **CLASSIC, "calib_XOFF": 95.0, "calib_YOFF": 85.0, "roi_window_x": 50, "roi_window_y": 25, "roi_window_w": 190,
        "roi_window_h": 185, "leap_calibrated": True, "leap_calibration_percentile_90": 0.4, "leap_calibration_percentile_2": -0.35,
    }  # fmt: skip
    # The long pause makes the randomly started lid filter forget its start
    frames = [[round((400 if i == 0 else 9e6) + i * 0.011, 4), "right", pose, {}] for i, pose in enumerate(pupil_poses(40))]
    settings = {"gui_NEXT": False, "gui_LEAP": True, "gui_flip_x_axis_right": True, "leap_lid_close_threshold_right": 0.2}
    return run({"display": "RIGHT", "settings": settings, "cameras": {"right": camera}, "frames": frames})


def daddy_case():
    camera = {
        **CLASSIC, "calib_XOFF": 95.0, "calib_YOFF": 85.0, "rotation_angle": 350, "roi_window_x": 45, "roi_window_y": 10,
        "roi_window_w": 200, "roi_window_h": 200,
    }  # fmt: skip
    frames = [[round(500 + i * 0.011, 4), "left", pose, {}] for i, pose in enumerate(pupil_poses(50))]
    frames[25][3] = {"gui_NEXT_lid": True}
    settings = {"gui_NEXT": False, "gui_DADDY": True, "gui_pupil_dilation": True}
    return run({"display": "LEFT", "settings": settings, "cameras": {"left": camera}, "frames": frames})


def ahrac_case():
    camera = {
        **CLASSIC, "calib_XOFF": 95.0, "calib_YOFF": 85.0, "roi_window_x": 50, "roi_window_y": 25, "roi_window_w": 190,
        "roi_window_h": 185,
    }  # fmt: skip
    frames = [[round(600 + i * 0.011, 4), "left", pose, {}] for i, pose in enumerate(pupil_poses(40))]
    frames[20][3] = {"recenter": True}
    settings = {"gui_NEXT": False, "gui_AHRAC": True, "gui_flip_y_axis": True}
    return run({"display": "LEFT", "settings": settings, "cameras": {"left": camera}, "frames": frames})


def ransac_case():
    camera = {
        **CLASSIC, "calib_XOFF": 95.0, "calib_YOFF": 85.0, "roi_window_x": 50, "roi_window_y": 25, "roi_window_w": 190,
        "roi_window_h": 185,
    }  # fmt: skip
    frames = [[round(700 + i * 0.011, 4), "left", pose, {}] for i, pose in enumerate(pupil_poses(40))]
    frames[20][3] = {"recenter": True}
    settings = {"gui_NEXT": False, "gui_RANSAC3D": True}
    return run({"display": "LEFT", "settings": settings, "cameras": {"left": camera}, "frames": frames})


def switch_case():
    # What one tracker leaves for the next
    camera = {**CLASSIC, "calib_XOFF": 95.0, "calib_YOFF": 85.0, "roi_window_x": 50, "roi_window_y": 25, "roi_window_w": 190,
              "roi_window_h": 185}  # fmt: skip
    frames = [[round(800 + i * 0.011, 4), "left", pose, {}] for i, pose in enumerate(pupil_poses(60))]
    frames[12][3] = {"gui_NEXT": False, "gui_DADDY": True}
    frames[24][3] = {"gui_NEXT": True}
    frames[36][3] = {"gui_DADDY": False}
    frames[48][3] = {"gui_NEXT": False, "gui_DADDY": True, "gui_NEXT_lid": True}
    settings = {"gui_NEXT": True, "gui_pupil_dilation": True}
    return run({"display": "LEFT", "settings": settings, "cameras": {"left": camera}, "frames": frames})


if __name__ == "__main__":
    np.random.seed(1)
    calibration_state.threading.Timer = NoTimer
    time.perf_counter = time.monotonic = time.time = lambda: clock[0]
    cases = {"stereo": stereo(), "leap": leap_case(), "daddy": daddy_case(), "ahrac": ahrac_case()}
    cases |= {"ransac": ransac_case(), "switch": switch_case()}
    eye_processor.get_stereo_coordinator = next_processing.get_stereo_coordinator = lambda *_: None
    cases["mono"] = mono()
    text = json.dumps(cases, separators=(",", ":"))
    (FIXTURES / "pipeline" / "eye_processor.json").write_text(text + "\n")
    for name, case in cases.items():
        print(name)
        for frame in case["frames"][::9]:
            print("  ", frame[1:3], frame[4])
