"""Golden data for tests/osc/test_expressions.cpp, test_params.cpp and test_pyvrcft_sender.cpp: the pyvrcft pipeline for random
faces, VRCFT's bit encoding, and every bundle the built-in VRCFT output sends for a scripted run of samples and avatars.

Run from the repository: PYTHONPATH=eyetrackapp python app/tests/golden/osc_vrcft.py
"""

import base64
import json
import random
from pathlib import Path
from types import SimpleNamespace

from eye import EyeId
from osc.osc_message import OSCMessage, OSCMessageType
from osc.pyvrcft_sender import PyVRCFTSender
from pyvrcft import client as pyclient
from pyvrcft import osc as pyosc
from pyvrcft.avatar import AvatarInfo, AvatarParameter
from pyvrcft.expressions import (
    UNIFIED_EXPRESSIONS,
    UnifiedTrackingData,
    compute_legacy_lid_bits,
    compute_legacy_outputs,
    compute_outputs,
)
from pyvrcft.params import BinaryBitSlot

OUT = Path(__file__).parents[1] / "fixtures" / "osc"
P = "/avatar/parameters/"
TYPES = {"float": float, "bool": bool, "int": int}


def expressions():
    rng = random.Random(5)
    data = UnifiedTrackingData()
    frames = []
    for i in range(16):
        high = 1.0 if i % 4 else 1.3
        shapes = [rng.choice([0.0, 1.0, round(rng.uniform(-0.1, high), 4)]) for _ in UNIFIED_EXPRESSIONS]
        for name, value in zip(UNIFIED_EXPRESSIONS, shapes):
            data.shapes[name] = value
        eyes = []
        for eye in (data.eye.left, data.eye.right):
            eye.gaze = (round(rng.uniform(-1.2, 1.2), 4), round(rng.uniform(-1.2, 1.2), 4))
            eye.openness = rng.choice([0.0, 1.0, round(rng.uniform(0, 1), 4)])
            eye.native_openness = rng.choice([None, round(rng.uniform(0, 1), 4)])
            eye.pupil_diameter_mm = round(rng.uniform(1.7, 8.2), 4)
            eyes.append([*eye.gaze, eye.openness, eye.native_openness, eye.pupil_diameter_mm])
        limits = [round(rng.uniform(5, 60), 2) for _ in range(3)] if i % 2 else [45.0, 45.0, 45.0]
        data.gaze_yaw_max_deg, data.gaze_pitch_up_deg, data.gaze_pitch_down_deg = limits
        outputs, native = compute_outputs(data)
        bits, toggles = compute_legacy_lid_bits(data)
        legacy = compute_legacy_outputs(data)
        frames.append(
            dict(
                shapes=shapes, eyes=eyes, limits=limits, outputs=list(outputs.values()), legacy=list(legacy.values()),
                bits=bits, toggles=toggles, pitch_yaw=native["/tracking/eye/LeftRightPitchYaw"],
                closed=native["/tracking/eye/EyesClosedAmount"][0], face=native["/tracking/face/v1"][0].hex(),
            )
        )  # fmt: skip
    return dict(output_names=list(outputs), legacy_names=list(legacy), frames=frames)


def bits():
    rng = random.Random(6)
    cases = []
    for _ in range(300):
        count = rng.randint(1, 8)
        shift = rng.randint(0, count)
        negative = rng.random() < 0.5
        value = rng.choice([0.0, 1.0, -1.0, 0.5, 0.99999, 0.999991, 1.4, rng.uniform(-1.1, 1.1), rng.randint(-8, 8) / 8])
        cases.append([shift, count, negative, value, BinaryBitSlot("/x", shift, 2**count, negative).encode(value)])
    return cases


def binary(name, weights, negative=False):
    params = {f"{name}{w}": "bool" for w in weights}
    return {**params, f"{name}Negative": "bool"} if negative else params


AVATARS = {
    # Unified Expressions as floats, bools and bits, some twice, next to parameters that only look like them
    "avtr_v2": {
        **{f"FT/v2/{n}": "float" for n in ("EyeLeftX", "EyeRightX", "EyeY", "EyeLidLeft", "JawOpen", "PupilDilation")},
        **binary("FT/v2/EyeLidRight", (1, 2, 4)), **binary("FT/v2/SmileFrown", (1, 2, 4, 8), True),
        **binary("FT/v2/BrowExpression", (1, 2), True), **binary("v2/SmileFrown", (1, 2, 4, 16), True),
        "v2/JawOpen": "float", "OtherFT/v1/v2/JawOpen": "float", "v2/MouthClosed": "bool", "FT/v2/EyeSquintLeft3": "bool",
        "v2/JawOpenLimit": "float", "JawOpen": "float", "v2/TongueOut": "int",
        "FT/EyeTrackingActive": "bool", "FT/LipTrackingActive": "bool", "ExpressionTrackingActive": "float",
    },
    # The older names, with bits and toggles
    "avtr_v1": {
        **{n: "float" for n in ("LeftEyeX", "EyesY", "LeftEyeLidExpandedSqueeze", "EyeLidExpanded", "EyesDilation", "EyesWiden")},
        **binary("RightEyeLidExpanded", (1, 2, 4)), **binary("CombinedEyeLidExpandedSqueeze", (1, 2, 4), True),
        **binary("EyeLidExpandedSqueeze", (1, 2)),
        **{f"{e}{k}Toggle": "bool" for e in ("LeftEye", "RightEye", "Eyes") for k in ("Widen", "Squeeze")},
        "EyeTrackingActive": "bool",
    },
    "avtr_plain": {"Outfit": "int", "v2/BrowUp": "float"},
}  # fmt: skip


def avatar(avatar_id):
    params = [AvatarParameter(n.rsplit("/", 1)[-1], P + n, TYPES[t]) for n, t in AVATARS[avatar_id].items()]
    return AvatarInfo(avatar_id, avatar_id.title(), params, True if avatar_id == "avtr_v1" else None)


def session(seed, display, force=False, invert=False):
    rng = random.Random(seed)
    sender = PyVRCFTSender()
    sender.client = client = pyclient.VRCFTClient(use_oscquery=False, force_relevant=force, send_eyes=False, send_face=False)
    limits = [40.0, 15.0, 40.0]
    sender.data.gaze_yaw_max_deg, sender.data.gaze_pitch_up_deg, sender.data.gaze_pitch_down_deg = limits
    main_config, settings = SimpleNamespace(eye_display_id=display), SimpleNamespace(osc_invert_eye_close=invert)
    eyes = [EyeId.LEFT, EyeId.RIGHT] if display == EyeId.BOTH else [display]
    script = ["eye"] * 2 if force else ["eye"] * 3 + ["avtr_v2"] + ["eye", "face", "brow"] * 3 + ["full", "eye", "avtr_v1", "eye", "face"]
    script += [] if force else ["eye"] * 3 + ["brow", "avtr_plain", "eye", "eye", "mouth_off", "avtr_v2", "eye"]
    steps = []
    for kind in script:
        step = {"kind": kind}
        eye = rng.choice(eyes)
        if kind == "eye":
            lid = rng.choice([0.0, 0.375, 0.75, 0.95, round(rng.uniform(0, 1.1), 4)])
            nan = float("nan") if rng.random() < 0.1 else None
            values = dict(
                x=round(rng.uniform(-1, 1), 4), y=round(rng.uniform(-1, 1), 4), blink=lid,
                squeeze=rng.choice([0.0, 0.5, 1.0]), pupil_dilation=round(rng.uniform(0, 1), 3),
            )  # fmt: skip
            step.update(eye=int(eye), **values, nan=nan is not None)
            info = SimpleNamespace(**values, avg_velocity=0.0)
            if nan is not None:
                info.x = info.blink = nan
            sender.output_osc_info(OSCMessage(OSCMessageType.EYE_INFO, data=(eye, info)), main_config, settings)
        elif kind == "brow":
            step.update(eye=int(eye), brow=round(rng.uniform(0, 1), 4))
            sender.output_eyebrow_info(eye, step["brow"], main_config)
        elif kind in ("face", "mouth_off"):
            names = ["JawOpen", "MouthClosed", "MouthCornerPullLeft", "MouthFrownRight", "TongueOut"]
            shapes = {n: 0.0 if kind == "mouth_off" else round(rng.uniform(0, 1), 4) for n in names}
            step["shapes"] = shapes
            sender.output_face(shapes, kind == "face")
        elif kind == "full":
            client.notify_full_face_tracking(True)
        else:
            client._dispatch("/avatar/change", [kind])
        messages = client._collect_messages()
        step["packets"] = [base64.b64encode(b).decode() for b in pyosc.pack_bundles(messages)]
        steps.append(step)
    return dict(display=int(display), force=force, invert=invert, limits=limits, steps=steps)


def main():
    pyclient.load_avatar_config = avatar
    data = dict(
        expressions=expressions(),
        bits=bits(),
        avatars={i: [[n, t] for n, t in params.items()] for i, params in AVATARS.items()},
        sessions=[
            session(1, EyeId.BOTH), session(2, EyeId.BOTH, invert=True), session(3, EyeId.RIGHT), session(4, EyeId.BOTH, force=True)
        ],
    )  # fmt: skip
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / "osc_vrcft.json").write_text(json.dumps(data, separators=(",", ":")) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
