"""Golden data for tests/calibration/test_gaze_capture.cpp and test_overlay_*.cpp.

Run from the repository: PYTHONPATH=eyetrackapp python app/tests/golden/calibration_overlay.py
"""

import json
import math
import struct
from pathlib import Path
from types import SimpleNamespace

import numpy as np

import gaze_capture
import overlay_calibration
from eye import EyeId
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
        "preview": preview_packets(),
        "ellipse_scale": [[r, overlay_calibration.ellipse_range_scale(r)] for r in ranges],
        "headset_text": [[lines, headset_text(lines)] for lines in texts],
    }
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(golden, separators=(",", ":"), ensure_ascii=False) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
