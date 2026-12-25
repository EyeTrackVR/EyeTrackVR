"""Golden data for tests/calibration/test_gaze_capture.cpp, test_gaze_range_check.cpp and test_overlay_*.cpp.

Run from the repository: PYTHONPATH=eyetrackapp python app/tests/golden/calibration_overlay.py
"""

import json
import math
import struct
from pathlib import Path
from types import SimpleNamespace

import numpy as np

import gaze_capture
import gaze_range_check as check
import localization
import overlay_calibration
from eye import EyeId
from gaze_range_report import headset_report, log_report
from utils import gaze_preview
from utils.overlay_launch import headset_text

OUT = Path(__file__).parents[1] / "fixtures" / "calibration" / "overlay.json"
SETTINGS = {"gui_gaze_yaw_max_deg": 35.0, "gui_gaze_pitch_up_deg": 18.0, "gui_gaze_pitch_down_deg": 38.0}


class Clock:
    # Stands in for the time module: sleeping moves it on
    def __init__(self):
        self.now = 100.0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds


def finite(value):
    return value if math.isfinite(value) else None


def gaze_waits():
    # Two noisy eyes, blinks among them, waited on several times over
    rng = np.random.default_rng(7)
    cases = []
    for noise, lid, fps in ((0.004, 0.8, 90), (0.02, 0.35, 90), (0.045, 0.8, 60), (0.3, 0.8, 60)):
        eyes = []
        for eye in range(2):
            frames = []
            for i in range(int(3.2 * fps)):
                target = (0.1, 0.2) if i < fps else (-0.4, 0.1)
                x, y = np.array(target) + rng.normal(size=2) * noise * (1.0 + eye)
                blink = rng.random() < 0.06
                values = (100.0 + i / fps, x, y, 0.01 if blink else lid + 0.03 * rng.normal(), 0.5)
                frames.append([round(float(v), 6) for v in values])
            eyes.append(frames)
        clock = Clock()
        gaze_capture.time = clock
        processors = [SimpleNamespace(eye_id=EyeId.LEFT), SimpleNamespace(eye_id=EyeId.RIGHT)]
        trace = gaze_capture.GazeTrace(processors)

        class Feed(list):
            # Hands out the frames up to now, as an eye that is still tracking does
            def __init__(self, frames):
                self.all = frames

            def __iter__(self):
                return iter([tuple(f) for f in self.all if f[0] <= clock.now])

            def __len__(self):
                return sum(f[0] <= clock.now for f in self.all)

        for processor, frames in zip(processors, eyes):
            processor._next_smartcal_trace = Feed(frames)
        waits = []
        for timeout, rest in ((1.0, 0.8), (0.6, None), (0.6, None), (0.6, None)):
            rested = trace.wait_until_resting(timeout, rest)
            waits.append(
                {
                    "timeout": timeout,
                    "rest": rest,
                    "rested": rested,
                    "now": clock.now,
                    "stretch": trace.steadiest_stretch(),
                    "open_lids": [trace.open_lid(p) for p in processors],
                    "scatter": finite(trace.scatter(clock.now - 0.3, clock.now)),
                }
            )
        cases.append({"eyes": [[f[:4] for f in frames] for frames in eyes], "waits": waits})
    return cases


def range_checks():
    rng = np.random.default_rng(11)
    settings = SimpleNamespace(gui_model_variant="ETVR LARGE", **SETTINGS)
    points = check.check_points()
    cases = []
    for noise, off, lost in ((0.004, 0.01, 0.0), (0.02, 0.05, 0.1), (0.05, 0.1, 0.3), (0.004, 0.0, 1.0)):
        gaze_range = (41.5, 27.0, -33.0, -1.5)
        fit = {
            "w": [1.1, 0.03, -0.02, 0.9, 0.05, 1.3, 1.2, 0.0],
            "b": [0.01, -0.02],
            "warp": "angle",
        }
        fitted = SimpleNamespace(_next_smartcal_w=fit["w"], _next_smartcal_b=fit["b"], _next_smartcal_warp="angle")
        plain = SimpleNamespace(_next_smartcal_w=None, _next_smartcal_b=None)
        frames, samples = {}, {}
        for i, (tan_x, tan_y) in enumerate(check.next_smartcal_dot_tangents(gaze_range, [p[2:] for p in points])):
            if rng.random() < lost / 2:
                continue
            dot = []
            for _ in range(2):
                bias = rng.normal(size=2) * off * (1.0 + math.hypot(tan_x, tan_y))
                dot.append(
                    [
                        [
                            0.0,
                            round(float(tan_x + bias[0] + noise * rng.normal()), 6),
                            round(float(tan_y + bias[1] + noise * rng.normal()), 6),
                            0.05 if rng.random() < lost else 0.8,
                            0.5,
                        ]
                        for _ in range(9)
                    ]
                )
            frames[i] = [[f[1:4] for f in eye] for eye in dot]
            samples[i] = check.gaze_samples(
                [(fitted, dot[0]), (plain, dot[1])], settings, None, {id(fitted): 0.3, id(plain): 0.3}
            )
        result = check.score(points, samples, gaze_range, settings)
        reports = {}
        for language in ("en", "de", "ja"):
            localization.init_localization(language)
            reports[language] = [headset_report(result), log_report(result)]
        cases.append(
            {
                "range": gaze_range,
                "fit": fit,
                "frames": frames,
                "rays": [[r.name, r.verified_deg, r.shown_deg, r.points] for r in result.rays],
                "max": [result.max_error_deg, result.max_jitter_deg],
                "tracked": result.tracked,
                "reports": reports,
            }
        )
    return {"points": points, "args": check.overlay_range_args(), "cases": cases}


def preview_packets():
    now = [50.0]
    gaze_preview.time = SimpleNamespace(monotonic=lambda: now[0])
    out = []
    for invert in (False, True):
        stream = gaze_preview.GazePreviewStream(SimpleNamespace(osc_invert_eye_close=invert, **SETTINGS))
        stream._sock.close()
        packets = []
        stream._send = packets.append
        for at, eye, x, y, blink, single in (
            (50.0, "left", 0.2, 0.4, 1.0, False),
            (50.1, "right", 0.6, -0.9, 0.5, False),
            (50.2, "right", float("nan"), 0.0, 0.5, False),
            (50.3, "right", 0.7, -0.8, 0.45, False),  # the left eye is stale by now
            (50.32, "left", -1.0, 0.31, 1.4, False),
            (50.33, "right", 0.123, 0.321, 0.7, True),
        ):
            now[0] = at
            before = len(packets)
            stream.feed(eye, SimpleNamespace(x=x, y=y, blink=blink), single)
            packet = struct.unpack(">ifff", packets[-1]) if len(packets) > before else None
            out.append([invert, at, eye, x if math.isfinite(x) else None, y, blink, single, packet])
    return out


def main():
    texts = [["one", "two"], ["\u00e9" * 150, "\u00fc" * 60, "end"], ["a" + "\u3042" * 150], [""]]
    ranges = [(26.2, 15.0, -40.0, 0.0), (16.0, 15.0, -28.1, 0.0), (5.0, 1.0, -1.0, 0.0), (41.5, 27.0, -45.0, -1.5)]
    lids = [[], [0.2] * 50 + [0.01] * 5, [0.9] * 50, [0.0] * 50, [0.31, 0.5, 0.42, 0.1]]
    golden = {
        "settings": {**SETTINGS, "gui_model_variant": "ETVR LARGE"},
        "open_lid": [[values, gaze_capture.open_lid(values)] for values in lids],
        "gaze_waits": gaze_waits(),
        "range_check": range_checks(),
        "preview": preview_packets(),
        "ellipse_scale": [[r, overlay_calibration.ellipse_range_scale(r)] for r in ranges],
        "headset_text": [[lines, headset_text(lines)] for lines in texts],
    }
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(golden, separators=(",", ":"), ensure_ascii=False) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
