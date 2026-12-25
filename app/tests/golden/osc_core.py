"""Golden data for tests/osc/test_osc_output.cpp and test_gaze_shared_memory.cpp: every packet the Python app sends for a
scripted run of eye samples and brows, in every output mode, and one gaze block.

Run from the repository: PYTHONPATH=eyetrackapp python app/tests/golden/osc_core.py
"""

import base64
import json
import os
import random
import tempfile
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from pythonosc.osc_message_builder import build_msg

from config import EyeTrackConfig, EyeTrackCameraConfig, EyeTrackSettingsConfig
from eye import EyeId
from osc import foveation_gaze_sender, gaze_shared_memory, vrchat_osc_sender
from osc.osc import SafeOSCClient, _ThrottledLog
from osc.osc_message import OSCMessage, OSCMessageType

OUT = Path(__file__).parents[1] / "fixtures" / "osc"


class Wire:
    # python-osc's client without its socket
    def __init__(self):
        self.packets = []

    def send_message(self, address, value):
        self.packets.append(base64.b64encode(build_msg(address, value).dgram).decode())

    def take(self):
        packets, self.packets = self.packets, []
        return packets


class Clock:
    now = 1000.0

    def __call__(self):
        return self.now


MODES = {
    "v1": {"gui_osc_vrcft_v1": True},
    "v2": {"gui_osc_vrcft_v2": True},
    "native": {"gui_vrc_native": True},
    "all": {"gui_osc_vrcft_v1": True, "gui_osc_vrcft_v2": True, "gui_vrc_native": True},
}


def sample(rng, step, eyes):
    lid = rng.choice([0.0, 0.0, 0.375, 0.75, 0.95, round(rng.uniform(0, 1.1), 6)])
    repeat = rng.random() < 0.2
    x, y = (0.25, -0.5) if repeat else (round(rng.uniform(-1, 1), 6), round(rng.uniform(-1, 1), 6))
    out = dict(
        dt=rng.choice([0.0, 0.008, 0.016, 0.21, 1.05]),
        eye=int(rng.choice(eyes)),
        x=x,
        y=y,
        dilation=round(rng.uniform(0, 1), 3),
        blink=lid,
        squeeze=rng.choice([0.0, 0.5, round(rng.uniform(0, 1), 6)]),
        brow=rng.choice([None, 0.5, -0.2, 1.3, round(rng.uniform(0, 1), 6)]),
        dfr=rng.choice([None, [round(rng.uniform(-1.5, 1.5), 6), round(rng.uniform(-1.5, 1.5), 6)]]),
    )
    if step == 9:
        out["x"] = "nan"  # dropped at the client, the rest of the sample goes out
    return out


def info(s):
    dfr = s["dfr"] or (None, None)
    return SimpleNamespace(
        x=float(s["x"]), y=s["y"], pupil_dilation=s["dilation"], blink=s["blink"], squeeze=s["squeeze"],
        avg_velocity=0.0, dfr_x=dfr[0], dfr_y=dfr[1], capture_ts=None,
    )  # fmt: skip


def run(name, settings, display, eyes, seed, to_module=False, bias=(None, False)):
    rng = random.Random(seed)
    values = {"gui_pyvrcft": False, **settings}
    config = EyeTrackConfig(
        right_eye=EyeTrackCameraConfig(), left_eye=EyeTrackCameraConfig(), settings=EyeTrackSettingsConfig(**values)
    )
    config.eye_display_id = display
    clock, wire, tool = Clock(), Wire(), Wire()
    log = _ThrottledLog()
    client, tool_client = SafeOSCClient(wire, "VRChat", log), SafeOSCClient(tool, "Foveation gaze", log)
    foveation_gaze_sender._pm4a_yaw_bias_tan = foveation_gaze_sender._pm4a_up_bias_tan = 0.0
    if bias[0]:
        foveation_gaze_sender.set_headset_projection(bias[0])
    foveation_gaze_sender.set_vertical_flip(bias[1])
    frames = []
    with mock.patch.object(vrchat_osc_sender, "time", SimpleNamespace(monotonic=clock)):
        sender = vrchat_osc_sender.VRChatOSCSender()
        foveation = foveation_gaze_sender.FoveationGazeSender()
        foveation.start(config.settings, tool_client)
        for step in range(26):
            s = sample(rng, step, eyes)
            clock.now += s["dt"]
            message = OSCMessage(type=OSCMessageType.EYE_INFO, data=(EyeId(s["eye"]), info(s)))
            foveation.output_osc_info(osc_message=message, main_config=config, config=config.settings)
            sender.output_osc_info(osc_message=message, client=client, main_config=config, config=config.settings)
            if s["brow"] is not None:
                sender.output_eyebrow_info(EyeId(s["eye"]), s["brow"], client, config, to_module=to_module)
            frames.append({**s, "vrchat": wire.take(), "foveation": tool.take()})
        foveation.stop()
    return dict(
        name=name, settings=values, display=int(display), to_module=to_module, headset=bias[0], flip=bias[1], frames=frames
    )


def output_cases():
    both, right = EyeId.BOTH, EyeId.RIGHT
    two = [EyeId.RIGHT, EyeId.LEFT]
    quest3 = [-1.376, 0.839, -1.428, 0.966]
    limits = {"gui_gaze_yaw_max_deg": 35.0, "gui_gaze_pitch_up_deg": 20.0, "gui_gaze_pitch_down_deg": 30.0}
    renamed = {"osc_left_eye_x_address": "/avatar/parameters/x", "osc_right_eye_x_address": "/avatar/parameters/x"}
    cases = []
    for i, (mode, settings) in enumerate(MODES.items()):
        cases.append(run(f"{mode} two eyes", settings, both, two, i))
        cases.append(
            run(
                f"{mode} two eyes, falloff, inverted",
                {**settings, **limits, "gui_outer_side_falloff": True, "osc_invert_eye_close": True},
                both, two, 10 + i, to_module=True, bias=(quest3, False),
            )
        )  # fmt: skip
        cases.append(run(f"{mode} one eye", settings, right, [EyeId.LEFT], 20 + i, bias=(quest3, True)))
        cases.append(run(f"{mode} second camera silent", {**settings, **renamed}, both, [EyeId.RIGHT], 30 + i))
    return cases


def gaze_block():
    path = os.path.join(tempfile.mkdtemp(), "block")
    left = gaze_shared_memory.GazeEye(gaze_shared_memory.direction_from_pitch_yaw(-7.5, 12.25), 0.8, 1.0, 3)
    right = gaze_shared_memory.GazeEye(gaze_shared_memory.direction_from_pitch_yaw(3.0, -89.5), 0.4, 0.5, 3)
    with (
        mock.patch.object(gaze_shared_memory, "POSIX_PATH", path),
        mock.patch.object(gaze_shared_memory, "clock_id", lambda: gaze_shared_memory.CLOCK_MONOTONIC_NS),
        mock.patch.object(gaze_shared_memory.time, "perf_counter_ns", lambda: 9_876_543_210_123),
        mock.patch.object(gaze_shared_memory.os, "getpid", lambda: 4242),
    ):
        writer = gaze_shared_memory.GazeSharedMemory()
        writer.fov = (40.0, 15.0, 41.5)
        assert writer.open()
        writer.publish(left, right, 1234)
        block = bytes(writer._map[:])
        writer.close()
    return block.hex()


def codec():
    args = [True, False, -3, 2**31 - 1, 0.1, -1.5e-7, "caf\u00e9", "", b"\x01\x02\x03"]
    return base64.b64encode(build_msg("/a/b", args).dgram).decode()


def main():
    data = {"cases": output_cases(), "gaze_block": gaze_block(), "all_argument_types": codec()}
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / "osc_core.json").write_text(json.dumps(data, separators=(",", ":")) + "\n", encoding="utf-8")


if __name__ == "__main__":
    with (
        mock.patch.object(gaze_shared_memory, "POSIX_PATH", os.path.join(tempfile.mkdtemp(), "gaze")),
        mock.patch.object(gaze_shared_memory, "WIN32_NAME", "Local\\EyeTrackVR.Gaze.golden"),
        mock.patch.object(foveation_gaze_sender, "FOVEATION_MUTEX", "Local\\eyetrackvr-osc-gaze-golden"),
    ):
        main()
