# Golden data for tests/trackers/test_{one_euro_filter,onnx_runtime,daddy,leap}.cpp, made by the Python trackers.
# Run from the repository with PYTHONPATH=eyetrackapp and HOME set to a temporary folder

import collections
import json
import pathlib
import types

import cv2
import numpy as np

import daddy
import leap
import one_euro_filter

OUT = pathlib.Path(__file__).resolve().parent.parent / "fixtures" / "trackers"
clock = [0.0]
one_euro_filter.perf_counter = lambda: clock[0]


def save(name, data):
    (OUT / name).write_text(json.dumps(data, separators=(",", ":")) + "\n")


# -- synthetic eyes: skin, eyeball between two lids, iris, pupil, glints --


def eye_image(width, height, pupil, openness, seed):
    rng = np.random.default_rng(seed)
    scale = 4
    w, h = width * scale, height * scale
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    skin = 150 + 40 * (xx / w) - 25 * np.abs(yy / h - 0.5)
    cx, cy = w / 2, h / 2
    half_w = 0.42 * w
    lid = 1 - ((xx - cx) / half_w) ** 2
    upper, lower = 0.30 * h * openness, 0.16 * h * openness
    inside = (lid > 0) & (yy > cy - upper * lid) & (yy < cy + lower * lid)
    eye = np.full((h, w), 190, np.float32)
    px, py = pupil[0] * w, pupil[1] * h
    r = np.hypot(xx - px, yy - py) / h
    eye[r < 0.20] = 95
    eye[r < 0.085] = 18
    for gx, gy in ((-0.05, -0.05), (0.06, -0.04)):
        eye[np.hypot(xx - px - gx * h, yy - py - gy * h) < 0.012 * h] = 250
    img = np.where(inside, eye, skin)
    # Lashes
    edge = (lid > 0) & (np.abs(yy - (cy - upper * lid)) < 0.012 * h)
    img[edge] = 45
    img = cv2.GaussianBlur(img, (0, 0), 1.1 * scale)
    img = cv2.resize(img, (width, height), interpolation=cv2.INTER_AREA)
    return np.clip(img + rng.normal(0, 2.0, img.shape), 0, 255).astype(np.uint8)


# The first has DADDY's input size: builds of OpenCV resize a little differently, and this one needs none
IMAGES = [
    ("eye_open.png", 192, 192, (0.50, 0.50), 1.0),
    ("eye_side.png", 200, 150, (0.36, 0.45), 0.9),
    ("eye_squint.png", 260, 180, (0.58, 0.52), 0.45),
]


def make_one_euro():
    rng = np.random.default_rng(5)
    cases = []
    for name, step_s, dts in (
        ("plain", None, rng.uniform(0.001, 0.03, 60)),
        ("tiny_steps", None, np.array([0.01, 0.0, 1e-10, 0.01, 2.0, 0.008])),
        ("fixed_step", 1 / 120, rng.uniform(0.001, 0.04, 60)),
        ("fixed_step_stall", 1 / 120, np.array([0.01, 0.0, 0.0001, 5.0, 0.008, 1 / 120, 0.3, 0.004])),
    ):
        clock[0] = 100.0
        x0 = np.array([0.0, 0.5, -1.0])
        filt = one_euro_filter.OneEuroFilter(x0, min_cutoff=0.5, beta=0.3, d_cutoff=1.2, step_s=step_s)
        filt.min_cutoff[1] = 0.0004
        filt.beta[1] = 0.9
        filt.beta[2] = 0.0
        times, xs, ys = [], [], []
        x = x0.copy()
        for dt in dts:
            clock[0] += float(dt)
            x = x + rng.normal(0, 0.2, 3)
            times.append(clock[0])
            xs.append(x.tolist())
            ys.append(filt(x).tolist())
        cases.append({"name": name, "step_s": step_s, "t": times, "x": xs, "y": ys})
    save("one_euro.json", cases)


def make_daddy(images):
    clock[0] = 50.0
    tracker = daddy.External_Run_DADDY()
    session, name = tracker.algo.ort_session, tracker.algo.input_name
    file, img = images[0]
    heatmaps = session.run(None, {name: np.divide(img[None, None], 255, dtype=np.float32)})[0]
    size = (640, 480)
    preds, scores = daddy.get_final_preds(heatmaps, size)
    out = {
        "start": clock[0],
        "size": size,
        "points": preds[0].tolist(),
        "scores": scores[0, :, 0].tolist(),
        "frames": [],
    }
    print("daddy", preds[0].round(1).tolist(), scores[0, :, 0].round(2).tolist())
    # One tracker over a sequence: smoothing included
    for file, img in [images[0]] * 4 + [images[1]] * 3 + [images[2]] * 5:
        clock[0] += 1 / 90
        drawn = img.copy()
        x, y = tracker.run(drawn)
        out["frames"].append({"image": file, "t": clock[0], "x": x, "y": y})
    cv2.imwrite(str(OUT / "daddy_drawn.png"), drawn)
    print("daddy", out["frames"])
    save("daddy.json", out)


def camera(**kw):
    values = dict(
        leap_calib_request_seq=0,
        leap_lid_metric_version=1,
        leap_calibrated=False,
        leap_calibration_percentile_90=0,
        leap_calibration_percentile_2=0,
    )
    return types.SimpleNamespace(**{**values, **kw})


def leap_config(eye):
    settings = types.SimpleNamespace(gui_use_gpu=False, leap_calibration_duration=3, leap_lid_min_calibration_span=0.02)
    return types.SimpleNamespace(settings=settings, left_eye=eye, saves=0, save=lambda: None)


class Clock:
    @staticmethod
    def time():
        return clock[0]


def make_leap(images):
    # leap_run with a calibrated eye and the lid filter out of the way
    eye = camera(leap_calibrated=True, leap_calibration_percentile_90=0.52, leap_calibration_percentile_2=-0.35)
    runner = leap.LEAP_C(eye, leap_config(eye))
    runner.one_euro_filter_float = lambda x: x
    out = []
    for file, img in images:
        runner.current_image_gray = runner.current_image_gray_clean = img
        runner.leap_run()
        frame, landmarks = runner.output_queue.get(timeout=20)
        runner.output_queue.put((frame, landmarks))
        drawn, x, y, lid = runner.leap_run()
        runner.output_queue.get(timeout=20)
        print("leap", file, landmarks.round(3).tolist(), x, y, lid)
        out.append({"image": file, "landmarks": landmarks.tolist(), "x": x, "y": y, "lid": float(lid)})
    cv2.imwrite(str(OUT / "leap_drawn.png"), drawn)
    runner.shutdown()
    save("leap.json", {"percentile_90": 0.52, "percentile_2": -0.35, "frames": out})


def make_lid():
    # The calibration alone: made-up lid distances instead of a model
    real_time, leap.time = leap.time, Clock
    eye = camera(leap_lid_metric_version=0)
    config = leap_config(eye)
    runner = leap.LEAP_C.__new__(leap.LEAP_C)
    runner._last_result = None
    runner.queues = []
    runner.config, runner.eye_config = config, eye
    runner._seen_calib_request_seq = 0
    runner._calib_start = runner._last_percentile_refresh = 0.0
    runner._open_percentile = runner._closed_percentile = 0.8
    runner.openlist = collections.deque(maxlen=2000)
    runner.one_euro_filter_float = lambda x: x
    runner.current_image_gray = runner.current_image_gray_clean = np.zeros((8, 8), np.uint8)
    runner.output_queue = leap.Queue()
    rng = np.random.default_rng(3)
    clock[0] = 1000.0
    rows = []
    for i in range(700):
        clock[0] += 1 / 90
        if i < 290:
            d = 0.2 + rng.normal(0, 0.001)  # never blinks: rejected
        else:
            d = max(0.01, 0.2 + rng.normal(0, 0.01) - (0.18 if i % 40 < 6 else 0.0))
        if i == 620:
            eye.leap_calib_request_seq += 1
        landmarks = np.zeros((7, 2))
        landmarks[3] = (0.0, d)
        landmarks[4] = (d, 0.0)
        runner.output_queue.put((None, landmarks))
        lid = runner.leap_run()[3]
        rows.append(
            [
                clock[0],
                d,
                eye.leap_calib_request_seq,
                float(lid),
                bool(eye.leap_calibrated),
                float(eye.leap_calibration_percentile_90),
                float(eye.leap_calibration_percentile_2),
            ]
        )
    leap.time = real_time
    print("lid", [i for i in range(1, 700) if rows[i][4] != rows[i - 1][4]], rows[610])
    save("leap_lid.json", {"duration": 3, "rows": rows})


def protobuf(*fields):
    # (number, value) pairs: numbers as varints, texts and messages as bytes
    def varint(n):
        out = b""
        while n > 0x7F:
            out += bytes([n & 0x7F | 0x80])
            n >>= 7
        return out + bytes([n])

    data = b""
    for number, value in fields:
        if isinstance(value, int):
            data += varint(number << 3) + varint(value)
        else:
            value = value.encode() if isinstance(value, str) else value
            data += varint(number << 3 | 2) + varint(len(value)) + value
    return data


def make_half_model():
    # A model that returns its half precision input, for a batch of any size
    def tensor(name):
        shape = protobuf((1, protobuf((2, "batch"))), (1, protobuf((1, 3))))
        return protobuf((1, name), (2, protobuf((1, protobuf((1, 10), (2, shape))))))

    node = protobuf((1, "in"), (2, "out"), (4, "Identity"))
    graph = protobuf((1, node), (2, "half"), (11, tensor("in")), (12, tensor("out")))
    meta = protobuf((1, "gaze_space"), (2, "norm"))
    model = protobuf((1, 8), (7, graph), (8, protobuf((1, ""), (2, 17))), (14, meta))
    (OUT / "half.onnx").write_bytes(model)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    images = []
    for i, (file, width, height, pupil, openness) in enumerate(IMAGES):
        img = eye_image(width, height, pupil, openness, i)
        cv2.imwrite(str(OUT / file), img)
        images.append((file, img))
    make_one_euro()
    make_half_model()
    make_daddy(images)
    make_leap(images)
    make_lid()


if __name__ == "__main__":
    main()
