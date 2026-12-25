# Packets and numbers of quest_link, quest_stream and psvr2_toolkit, for tests/camera.
# Run from the repository with PYTHONPATH=eyetrackapp
import json
from pathlib import Path

import numpy as np
from pythonosc.osc_message_builder import OscMessageBuilder

import psvr2_toolkit
import quest_link
import quest_stream

OUT = Path(__file__).resolve().parents[1] / "fixtures" / "camera" / "net.json"
OUT.parent.mkdir(parents=True, exist_ok=True)
rng = np.random.default_rng(5)

RAW = [0.5, 0.7, 0.1, 0.4, 0.6, 0.0, 0.2, -0.3, 0.25, -0.35, 0.15, -0.25]
MODEL = "NEXT_ETVR_122126.onnx"


def pass_case(seq=7, valid=1, age_ms=10, raw=RAW, pupil=(0.4, 0.5), model=MODEL):
    builder = OscMessageBuilder(quest_link.PASS_ADDRESS)
    for value in (seq, valid, age_ms):
        builder.add_arg(value, "i")
    builder.add_arg(model, "s")
    for value in (*raw, *pupil):
        builder.add_arg(float(value), "f")
    data = builder.build().dgram
    quest_link.time.perf_counter = lambda: 100.0
    parsed = quest_link.parse_pass(data)
    expected = parsed and {
        "seq": parsed.seq,
        "raw": parsed.raw.tolist(),
        "pupil": None if parsed.pupil is None else parsed.pupil.tolist(),
        "valid": list(parsed.valid.values()),
        "ts": parsed.ts,
        "model": parsed.model,
    }
    return {"data": data.hex(), "expected": expected}


nan = float("nan")
passes = [
    pass_case(),
    pass_case(seq=-3, valid=2, age_ms=-5, pupil=(nan, 0.5), model="é" * 90),
    pass_case(seq=2**31 - 1, valid=3, age_ms=5000, model=""),
    pass_case(raw=[nan] + RAW[1:]),
    pass_case(raw=RAW[1:]),
    pass_case(raw=[*RAW, 0.0]),
]

clock = quest_stream.ClockOffset()
arrived, clock_steps = 50.0, []
for _ in range(60):
    arrived += float(rng.uniform(0.005, 0.02))
    sent = arrived * 1.0002 - 40.0 - float(rng.exponential(0.01))
    clock_steps.append([sent, arrived, clock.update(sent, arrived)])

golden = {
    "probe": quest_link.control_packet("probe", 'Büro "PC" \\ 1\x7f\U0001f600').decode(),
    "passes": passes,
    "hello": [quest_stream.hello(sides).hex() for sides in ([], ["left"], ["right"], ["left", "right"])],
    "ack": quest_stream.ACK.pack(0xFEDCBA98).hex(),
    "frame_header": quest_stream.FRAME.pack(1, 1, 1, 9, 0x89ABCDEF, 2**63 + 5, 1234567890123, 65536).hex(),
    "clock": clock_steps,
    "psvr2_header": psvr2_toolkit.HEADER.pack(b"VI", 3, 80256, 4000000001, 77, 6).hex(),
    "psvr2_problem": psvr2_toolkit.header_problem(psvr2_toolkit.HEADER.pack(b"X\x01", 2, 0, 0, 0, 11)),
}
OUT.write_text(json.dumps(golden, indent=1, allow_nan=False) + "\n", encoding="utf-8")
