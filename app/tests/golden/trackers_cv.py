# Golden data for tests/trackers/test_{ahsf,ransac,ellipse_based_pupil_dilation,eye_falloff,osc_calibrate_filter}.cpp,
# made by the Python trackers.
# Run from the repository with PYTHONPATH=eyetrackapp and HOME set to a temporary folder

import json
import pathlib
import types

import cv2
import numpy as np

import calibration_state
import ellipse_based_pupil_dilation as ebpd
import one_euro_filter
import osc_calibrate_filter
import ransac
from ahsf import PupilDetectorHaar
from calibration_state import var
from eye import EyeId
from utils import eye_falloff
from utils.calibration_elipse import CalibrationEllipse

OUT = pathlib.Path(__file__).resolve().parent.parent / "fixtures" / "trackers"
IMAGES = ["eye_open.png", "eye_side.png", "eye_squint.png", "eye_large.png"]
clock = [0.0]
one_euro_filter.perf_counter = lambda: clock[0]
TIME = types.SimpleNamespace(time=lambda: clock[0], perf_counter=lambda: clock[0], monotonic=lambda: clock[0])


def save(name, data):
    (OUT / name).write_text(json.dumps(data, separators=(",", ":")) + "\n")


def load(name):
    return cv2.imread(str(OUT / name), cv2.IMREAD_GRAYSCALE)


def make_large_image():
    # Bigger than the 320x240 AHSF searches, so it is scaled down first
    img = np.full((300, 420), 170, np.uint8)
    cv2.ellipse(img, (190, 160), (140, 80), 0, 0, 360, 205, -1)
    cv2.ellipse(img, (205, 150), (52, 47), 20, 0, 360, 110, -1)
    cv2.ellipse(img, (205, 150), (25, 21), 20, 0, 360, 22, -1)
    cv2.circle(img, (192, 141), 4, 250, -1)
    cv2.imwrite(str(OUT / "eye_large.png"), cv2.GaussianBlur(img, (0, 0), 2))


def make_ahsf():
    rows = []
    for name in IMAGES:
        det = PupilDetectorHaar()
        preview, _, x, y, radius = det.detect_etvr(load(name))
        rects = [det.pupil_rect_coarse, det.outer_rect_coarse, det.pupil_rect_fine]
        rows.append({"image": name, "x": x, "y": y, "radius": radius, "mu_inner": float(det.mu_inner)})
        rows[-1]["rects"] = [[int(v) for v in rect] for rect in rects]
        print("ahsf", rows[-1])
        if name == "eye_large.png":
            cv2.imwrite(str(OUT / "ahsf_drawn.png"), preview)
    save("ahsf.json", rows)


class Draws:
    # A generator that remembers the draws it made
    def __init__(self, seed):
        self.rng = np.random.default_rng(seed)

    def random(self, shape):
        values = self.rng.random(shape)
        self.draws = values.argsort()[:, :10]
        return values


def make_ransac():
    rng = np.random.default_rng(11)
    cases = []
    for cx, cy, w, h, theta, count, noise in (
        (100, 80, 40, 25, 0.4, 60, 0.0),
        (150, 120, 22, 20, 0.0, 40, 0.8),
        (60, 50, 12, 9, 1.2, 14, 0.5),
        (200, 110, 60, 28, -0.7, 90, 2.0),
        (90, 90, 30, 30, 0.0, 10, 0.0),
    ):
        t = np.linspace(0, 2 * np.pi, count, endpoint=False)
        x = cx + w * np.cos(t) * np.cos(theta) - h * np.sin(t) * np.sin(theta) + rng.normal(0, noise, count)
        y = cy + w * np.cos(t) * np.sin(theta) + h * np.sin(t) * np.cos(theta) + rng.normal(0, noise, count)
        points = np.stack([x, y], axis=1).round().astype(np.int32)
        draws = Draws(count)
        fit = ransac.fit_rotated_ellipse_ransac(points, draws)
        cases.append({"points": points.tolist(), "draws": draws.draws.tolist(), "fit": [float(v) for v in fit]})
        print("ransac", cases[-1]["fit"])

    frames = []
    for name in IMAGES:
        img = load(name)
        x, y, radius = PupilDetectorHaar().detect_etvr(img)[2:]
        for around in (False, True):
            fits = []
            for seed in range(40):
                eye = types.SimpleNamespace(
                    rawx=x if around else 1.0,
                    rawy=y if around else 1.0,
                    radius=radius,
                    current_image_gray=img.copy(),
                    current_image_gray_clean=img.copy(),
                    settings=types.SimpleNamespace(gui_thresh_add=20),
                    failed=0,
                    detector_3d=types.SimpleNamespace(update_and_detect=lambda *_: {}),
                    last_projected_sphere={},
                    _ransac_rng=np.random.default_rng(seed),
                )
                rx, ry, _, thresh, w, h = ransac.RANSAC3D(eye, around)
                assert eye.failed == 0 and w > 0
                fits.append([float(v) for v in (rx, ry, w, h)])
            # What the fit gives from one draw to the next: the middle and how far it strays
            fits = np.array(fits)
            row = {
                "image": name,
                "around": [x, y, radius] if around else None,
                "median": np.median(fits, axis=0).tolist(),
            }
            row["spread"] = np.abs(fits - np.median(fits, axis=0)).max(axis=0).tolist()
            row["dark"] = int(np.count_nonzero(thresh == 0))
            row["bright"] = int(np.count_nonzero(thresh == 255))
            frames.append(row)
            print("ransac", row)
    save("ransac.json", {"fits": cases, "frames": frames})


def make_dilation():
    ebpd.time = TIME
    rng = np.random.default_rng(2)
    clock[0] = 20.0
    tracker = ebpd.EllipseBasedPupilDilation(EyeId.LEFT)
    tracker.save = lambda: None
    frame = np.zeros((24, 32), np.uint8)
    rows = []
    for i in range(700):
        clock[0] += 1 / 90
        spread = 2 if i % 200 < 120 else 9
        x, y = 15 + rng.normal(0, spread), 11 + rng.normal(0, spread)
        size = 18 + 5 * np.sin(i / 40) + rng.normal(0, 0.4)
        w, h = size * 1.1, size * (0.3 if i % 90 < 5 else 0.95)
        w, h, x, y = (round(float(v), 3) for v in (w, h, x, y))
        if i == 500:
            tracker.change_roi({"rotation_angle": 0, "roi_window_x": 3, "roi_window_y": 0})
        average = 0 if i < 250 else 6
        out = tracker.intense(w, h, x, y, frame, 200, average)
        rows.append([w, h, x, y, average, round(float(out), 12)])
    print("dilation", rows[-1], tracker.maxval, int(tracker.data[:, :-1].astype(np.int64).sum()))
    total = int(tracker.data[:, :-1].astype(np.int64).sum())
    save("dilation.json", {"start": 20.0, "maxval": float(tracker.maxval), "sum": total, "rows": rows})


def reset_shared_state():
    for store in (var.past_xy, var.last_t, var.velocity_rolling, var.kp_past, var.kp_rolling):
        store.clear()
    var.l_eye_x = var.r_eye_x = var.left_y = var.right_y = 0.0
    var.l_eye_velocity = var.r_eye_velocity = var.l_keypoint_noise = var.r_keypoint_noise = 0.0
    var.l_eye_openness = var.r_eye_openness = 1.0
    eye_falloff._noise, eye_falloff._counts, eye_falloff._last_stash = {}, {}, {}
    eye_falloff._latched_eye = None
    calibration_state.recenter_armed.clear()
    calibration_state.recenter_done.clear()


def make_classic():
    # Both eyes of the pixel trackers through cal_osc, with a calibration run, a recenter and every falloff mode
    osc_calibrate_filter.time = eye_falloff.time = TIME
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
        settings.gui_outer_side_falloff = 400 <= i < 1000
        settings.gui_left_eye_dominant = 1000 <= i < 1200
        settings.gui_right_eye_dominant = 1200 <= i < 1350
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
            x, y, velocity = (round(float(v), 9) for v in osc_calibrate_filter.cal.cal_osc(eye, px, py, 0))
            dfr = [round(eye.dfr_x, 9), round(eye.dfr_y, 9)]
            latch = eye_falloff._latched_eye
            rows.append([px, py, eye.eyeopen, x, y, velocity, *dfr, None if latch is None else int(latch)])
    fits = [[e.config.calib_axes, e.config.calib_XOFF, e.config.calib_YOFF] for e in eyes]
    print("classic", fits, rows[-1], sum(r[8] is not None for r in rows))
    save("classic.json", {"start": 100.0, "fits": fits, "rows": rows})


if __name__ == "__main__":
    make_large_image()
    make_ahsf()
    make_ransac()
    make_dilation()
    make_classic()
