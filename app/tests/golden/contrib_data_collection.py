"""Golden data for tests/contrib/test_data_collection.cpp: whole recordings of eyetrackapp/data_collection.py on a scripted overlay.

Run from the repository: PYTHONPATH=eyetrackapp python app/tests/golden/contrib_data_collection.py
"""

import json
import os
import queue
import struct
import tempfile
import threading
import time
import zipfile
from pathlib import Path
from types import SimpleNamespace

import numpy as np

import data_collection as dc
import data_collection_passes as passes
import data_collection_tts as tts
import localization

OUT = Path(__file__).parents[1] / "fixtures" / "contrib" / "data_collection.json"
SPEED = 40.0  # the app's clock runs this much faster
SEED = "aB3dE5gH1"
LOG = (
    "[INFO] Gaze range: centre=(0, 0) m (0\u00b0 elev)  \u00b11.47621 m (\u00b126.2\u00b0) x +0.803848/-2.5173 m "
    "(15\u00b0..-40\u00b0 elev)  coverage=0.7  cap=30\u00b0 lat/15\u00b0 up/40\u00b0 down  lens-polygons=yes  ellipse-scale=1\n"
)


class ScriptedOverlay:
    # Answers the app's commands at once. An old one knows neither the pinned dot nor the lights, and loses its fifth dot

    def __init__(self, events, old):
        self.events, self.old, self.dots = events, old, 0
        self.signals = queue.Queue()
        self.signals.put(255)
        self.sock = self
        self.process = SimpleNamespace(poll=lambda: None)

    def start(self):
        return self

    def finish(self):
        pass

    close = settimeout = setblocking = lambda self, *_a: None

    def log_text(self):
        return LOG

    def recvfrom(self, _size):
        try:
            return struct.pack(">i", self.signals.get(timeout=1.0 / SPEED)), None
        except queue.Empty:
            raise TimeoutError from None

    def sendto(self, data, _address):
        (code,) = struct.unpack(">i", data[:4])
        if code == passes.OVERLAY_CMD_TEXT:
            self.events.append(["text", data[4:].decode("utf-8")])
            return
        self.events.append(["send", code, *(round(v, 3) for v in struct.unpack(f">{(len(data) - 4) // 4}f", data[4:]))])
        if 100 <= code <= 106:
            answers = [*range(9), 10]
        elif code == 111:
            self.dots += 1
            answers = [] if self.old and self.dots == 5 else [20]
        elif code in (113, 130, 131):
            answers = [] if self.old else [21 if code == 113 else 22]
        else:
            answers = [19] if code in (119, 121) else []
        for answer in answers:
            self.signals.put(answer)


def eye(name, rotation):
    return SimpleNamespace(
        eye_id=SimpleNamespace(name=name),
        settings=SimpleNamespace(gui_setup_mode="etvr"),
        config=SimpleNamespace(rotation_angle=rotation),
        started=lambda: True,
    )


def record(overlay_kind):
    events = []
    window = dc.DataCollectionWindow.__new__(dc.DataCollectionWindow)
    window.eyes = window.active_eyes = [eye("RIGHT", -90), eye("LEFT", 12)]
    window.active_eye_labels = ["Right", "Left"]
    window.active_queues = [queue.Queue(maxsize=10), queue.Queue(maxsize=10)]
    window._attached_queues = []
    window._session_output_dir = None
    window.session_cancel = threading.Event()
    window._use_overlay = overlay_kind is not None

    def put(message):
        kind, data = message
        if kind == "status":
            events.append(["status", data.replace(root + os.sep, "")])
        elif kind == "progress":
            events.append(["progress", *data])
        elif kind == "capture_ready":
            window.zip = data

    def say(key):
        events.append(["say", tts.prompt_text(key)])
        done = threading.Event()
        done.set()
        return done

    window.gui_queue = SimpleNamespace(put=put)
    dc.say = passes.say = say
    overlay = ScriptedOverlay(events, overlay_kind == "old")
    dc.OverlaySession = lambda *args: events.append(["launch", *args]) or overlay
    dc._socket = SimpleNamespace(socket=lambda *_a: overlay, AF_INET=0, SOCK_DGRAM=0, timeout=TimeoutError)
    passes._socket = SimpleNamespace(error=OSError, timeout=TimeoutError)

    ended = threading.Event()

    def feed():
        number = 0
        while not ended.wait(0.002):
            number += 1
            for q in window.active_queues:
                try:
                    q.put_nowait((np.full((64, 64, 3), number % 256, np.uint8), number, 90.0, 0.0))
                except queue.Full:
                    pass

    with tempfile.TemporaryDirectory() as folder:
        root = os.path.realpath(folder)
        dc.capture_dir = lambda: root
        camera = threading.Thread(target=feed)
        camera.start()
        window._run_collection()
        ended.set()
        camera.join()
        with zipfile.ZipFile(window.zip) as archive:
            names = sorted(name for name in archive.namelist() if "_full_session_" not in name)
            manifest = json.loads(archive.read(next(n for n in names if n.endswith("capture_manifest.json"))))
            stamps = next(n for n in names if n.endswith("Left_timestamps.txt"))
            labels = [
                line.split(" ", 1)[1] for line in archive.read(stamps).decode().splitlines() if line[:1].isdigit()
            ]
        return {
            "events": events,
            "files": names,
            "manifest": manifest,
            "labels": labels,
            "zip": os.path.basename(window.zip),
        }


def main():
    localization.init_localization("en")
    fast = SimpleNamespace(
        time=lambda: time.monotonic() * SPEED,
        sleep=lambda seconds: time.sleep(seconds / SPEED),
        monotonic=time.monotonic,
        strftime=time.strftime,
    )
    dc.time = passes.time = fast
    dc.random = SimpleNamespace(choices=lambda *_a, **_kw: list(SEED))
    seeds = [SEED, "000000000", "zZ9yY8xX7", "", "\u00e9"]
    data = {
        "grids": {
            seed: [passes._jittered_grid_positions(seed, i, n) for i, n in enumerate((20, 22, 4, 4))] for seed in seeds
        },
        "blinkdots": {seed: passes._blinkdot_positions(seed) for seed in seeds},
        "sessions": {"none": record(None), "current": record("current"), "old": record("old")},
    }
    OUT.write_text(json.dumps(data, separators=(",", ":")) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
