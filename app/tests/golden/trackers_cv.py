# Golden data for tests/trackers/test_osc_calibrate_filter.cpp, made by Python's LEAP calibration.
# Run from the repository with PYTHONPATH=eyetrackapp and HOME set to a temporary folder

import json
import pathlib
import types

import numpy as np

import calibration_state
import one_euro_filter
import osc_calibrate_filter
from calibration_state import var
from eye import EyeId
from utils.calibration_elipse import CalibrationEllipse

OUT = pathlib.Path(__file__).resolve().parent.parent / "fixtures" / "trackers"
clock = [0.0]
one_euro_filter.perf_counter = lambda: clock[0]
TIME = types.SimpleNamespace(time=lambda: clock[0], perf_counter=lambda: clock[0], monotonic=lambda: clock[0])


def save(name, data):
    (OUT / name).write_text(json.dumps(data, separators=(",", ":")) + "\n")


def reset_shared_state():
    for store in (var.past_xy, var.last_t, var.velocity_rolling, var.kp_past, var.kp_rolling):
        store.clear()
    var.l_eye_x = var.r_eye_x = var.left_y = var.right_y = 0.0
    var.l_eye_velocity = var.r_eye_velocity = var.l_keypoint_noise = var.r_keypoint_noise = 0.0
    var.l_eye_openness = var.r_eye_openness = 1.0
    calibration_state.recenter_armed.clear()
    calibration_state.recenter_done.clear()


def make_classic():
    # Both eyes with LEAP through cal_osc, with a calibration run, a recenter and divergent gaze
    osc_calibrate_filter.time = TIME
    osc_calibrate_filter.PlaySound = lambda *_: None
    osc_calibrate_filter.TrackingLogger.get = classmethod(lambda cls: None)
    reset_shared_state()
    clock[0] = 100.0
    settings = types.SimpleNamespace(
        gui_flip_x_axis_left=False,
        gui_flip_x_axis_right=True,
        gui_flip_y_axis=False,
        calibration_duration=2,
        gui_recenter_eyes=False,
        gui_use_overlay_cal=False,
        gui_outer_side_falloff=False,
        gui_left_eye_dominant=False,
        gui_right_eye_dominant=False,
        gui_eye_dominant_diff_thresh=0.3,
        gui_min_cutoff="0.5",
        gui_speed_coefficient="0.9",
    )
    base = types.SimpleNamespace(eye_display_id=EyeId.BOTH, save=lambda: None)
    eyes = []
    for eye_id in (EyeId.RIGHT, EyeId.LEFT):
        config = types.SimpleNamespace(calib_evecs=None, calib_axes=None, calib_XOFF=None, calib_YOFF=None)
        config.roi_window_w, config.roi_window_h = 200, 150
        eye = types.SimpleNamespace(
            eye_id=eye_id, settings=settings, config=config, baseconfig=base, cal=CalibrationEllipse()
        )
        eye.calibration_start_time = None
        eye.should_print_calibration_warning = True
        eye._recenter_armed_at, eye._recenter_delay_s, eye._recenter_id = None, 0.2, 0
        eye.one_euro_filter = one_euro_filter.OneEuroFilter(np.array([1, 1]), min_cutoff=0.5, beta=0.9)
        eye.dfr_x = eye.dfr_y = None
        eyes.append(eye)

    rng = np.random.default_rng(8)
    rows = []
    for i in range(1500):
        clock[0] += 1 / 100
        if i == 20:
            for eye in eyes:
                eye.calibration_start_time = clock[0]
        if i == 300:
            calibration_state.var.recenter_id += 1
            settings.gui_recenter_eyes = True
        settings.gui_flip_y_axis = i >= 1350
        gaze = np.array([np.sin(i / 25.0), 0.7 * np.cos(i / 18.0)])
        # The eyes part ways now and then, more or less steadily
        part = 0.6 * (np.sin(i / 60.0) > 0.7) if i >= 400 else 0.0
        for k, eye in enumerate(eyes):
            noise = 0.02 + (0.15 if k == (i // 300) % 2 else 0.0)
            offset = part if k == 0 else 0.0
            px = 100 + 30 * (gaze[0] + offset) + rng.normal(0, 30 * noise)
            py = 75 + 20 * gaze[1] + rng.normal(0, 20 * noise)
            px, py = round(float(px), 2), round(float(py), 2)
            eye.eyeopen = 0.1 if 700 <= i < 740 and k == 1 else 0.8
            x, y, _ = (round(float(v), 9) for v in osc_calibrate_filter.cal.cal_osc(eye, px, py, 0))
            dfr = [round(eye.dfr_x, 9), round(eye.dfr_y, 9)]
            rows.append([px, py, x, y, *dfr])
    fits = [[e.config.calib_axes, e.config.calib_XOFF, e.config.calib_YOFF] for e in eyes]
    print("classic", fits, rows[-1])
    save("classic.json", {"start": 100.0, "fits": fits, "rows": rows})


if __name__ == "__main__":
    make_classic()
