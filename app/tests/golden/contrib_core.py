"""Golden data for tests/contrib: what the Python release makes of the same text, archives and encryption.

Run from the repository: PYTHONPATH=eyetrackapp python app/tests/golden/contrib_core.py [random cases]
"""

import json
import os
import random
import struct
import sys
import tempfile
import zipfile
import zlib
from pathlib import Path

import pyrage

import localization
from contributions.bundles import clean_hmd, dataset_bundle, inspect_bundle, issue_bundle, redact, submission_record
from contributions.report_window import condense_log
from contributions.window import version_label

OUT = Path(__file__).parents[1] / "fixtures" / "contrib"
COUNT = int(sys.argv[1]) if len(sys.argv) > 1 else 400
# Decrypts nothing but these fixtures
IDENTITY = "AGE-SECRET-KEY-1LZDRQGA7T3QFKFNWHDESUQ2CFKM5DWT4H6ZCMF5L8827QC5ZQAZQU74H7S"
random.seed(20261223)

# fmt: off
PIECES = [
    "2001:0db8:85a3:0000:0000:8a2e:0370:7334", "::1", "fe80::1%eth0", "::ffff:192.168.1.5", "15:56:01,123", "15:56:01.500", "4:3:2",
    "10:20:30:40", "1:2:3:4:5:6:7:8", "192.168.1.20", "1.2.3", "1.2.3.4.5", "255.1.1.1234", "a1.2.3.4",
    "C:\\Users\\John Smith\\AppData", "C:/Users/John Smith/x", "c:\\\\users\\\\bob", "/home/alice/x", "/Users/eve", "/HOME/eve",
    "Authorization: Bearer abc.def", "Bearer  xyz", "bearer\n q", "password=hunter2", "passwd : x", "API_KEY: s3", "api-key=1",
    "apikey= 2", "token=abc&n", "secret\t=\tq", "mytoken=5", "someone@example.com", "a.b+c-d@x.y.co", "@x.com", "a@b", "a@b.c",
    "a@b.cd1", ".a@b.com", "x@y.com.z9", "AKIAABCDEFGHIJKLMNOP", "AKIAABCDEFGHIJKLMNOPQ", "xAKIAABCDEFGHIJKLMNOP",
    "\u00e9", "\u017f", "\u0130", "\u212a", "\u0663", "\u4e2d", "\u00a0", "\u2028", "\u200b", "\U0001f600", "::", ":", "%", "%z", "@", ".",
    "-", "+", "_", "=", "/", "\\", "\n", "\r\n", " ", "  ", "\t", "a", "f", "g", "7", "Users", "home", "token", "key", "C:", "deadbeef",
    "0000", '"', "<", ">", "*",
]
# fmt: on


def redaction_cases():
    fixed = [
        "2026-11-24 15:56:01,123 INFO started",
        "peer 2001:db8::1:timeout",
        "ip:2001:db8::1",
        ":" * 60 + "g",
        "1:2:" + "a" * 50 + "z",
        "x" * 300 + "@" + "y." * 100 + "com",
        "C:\\Users\\a b",
        "C:\\Users\\a b\\c",
        "\u017f:\\U\u017fers\\x",
        "pa\u017f\u017fword=1 to\u212aen=2 author\u0131zation=3",
        "\u0661\u0662.1.2.3",
        "password = ",
        "a@b.co\u00e9 a@b.com_",
    ]
    made = ["".join(random.choices(PIECES, k=random.randint(1, 12))) for _ in range(COUNT)]
    return [[text, redact(text)] for text in fixed + made]


def hmd_cases():
    fixed = [
        "  Bigscreen\u202e Beyond\n2e ",
        "",
        "\u200b\n",
        "x" * 160,
        "x" * 161,
        " " + "x" * 160 + " ",
        "e\u0301" * 160,
        "\uac00\u11a8 \u1100\u1161\u11a8",
    ]
    alphabet = "aZ9 \t\n\u0301\u0327\u0308\u0344\u00e9\u1100\u1161\u11a8\uac00\u202e\u200b\ufeff\ue000\u0378\u2028\u3000\u212b\u0958\u0f73\U0001d15e\U0001f600q\u0323"
    made = ["".join(random.choices(alphabet, k=random.randint(1, 14))) for _ in range(COUNT)]
    made += [
        "".join(
            chr(
                random.choice(
                    [
                        random.randrange(0x20, 0x3000),
                        random.randrange(0x3000, 0xD7FF),
                        random.randrange(0xE000, 0x20000),
                    ]
                )
            )
            for _ in range(8)
        )
        for _ in range(COUNT)
    ]
    cases = []
    for text in fixed + made:
        try:
            cases.append([text, clean_hmd(text)])
        except ValueError:
            cases.append([text, None])
    return cases


def log_cases():
    cases = []
    for _ in range(max(20, COUNT // 10)):
        lines = []
        for i in range(random.randint(1, 60)):
            level = random.choice(["DEBUG", "DEBUG", "INFO", "WARNING", "ERROR", "CRITICAL", "ERRORS"])
            stamp = f"2026-12-01 10:00:{i:02d},{random.randrange(1000):03d} "
            line = random.choice(
                [stamp + f"{level:<8} spam", stamp + f"{level:<8} line {i}", "Traceback", "", "  File \u00fc", " "]
            )
            lines += [line] * random.choice([1, 1, 1, 3])
        text = "\n".join(lines) + random.choice(["", "\n"])
        limit, newline = random.choice([64, 400, 1000, 5000]), random.choice([1, 2])
        cases.append([text, limit, newline, *condense_log(text, limit, newline)])
    return cases


def frame():
    header = struct.pack(">IIBBBBB", 240, 200, 8, 0, 0, 0, 0)
    chunk = struct.pack(">I", 13) + b"IHDR" + header + struct.pack(">I", zlib.crc32(b"IHDR" + header))
    return b"\x89PNG\r\n\x1a\n" + chunk + random.randbytes(300)


def write_archives():
    manifest = {
        "schema": "etvr-capture-v1",
        "image_coordinate_frame": "raw_camera",
        "eyes": [{"eye": "Left", "camera_rotation_degrees": -90}, {"eye": "Right", "camera_rotation_degrees": 0}],
        "dilation_reference": {
            "target_type": "illumination_phase_only",
            "backdrop_gray_8bit": {"dim": 0, "bright": 255},
            "adaptation_seconds": 2.5,
            "frames_per_phase": 30,
        },
        "gaze_range_degrees": {"yaw": 33.5, "top": 20.0, "bottom": -40.0, "centre": 0.0},
    }
    recording = "v6_Abc123456_Data_Output/v6_Abc123456_"
    with tempfile.TemporaryDirectory() as folder:
        source, log = Path(folder) / "capture.zip", Path(folder) / "app.log"
        with zipfile.ZipFile(source, "w") as archive:
            archive.writestr("v6_Abc123456_Data_Output/capture_manifest.json", json.dumps(manifest, indent=2))
            archive.writestr(recording + "Left_01_gaze.png", frame())
            archive.writestr(recording + "Left_26_blinkdot_x+0.000_y-0.412.png", frame())
            archive.writestr(
                recording + "Left_timestamps.txt",
                "# Recorded on: 2026-12-23\r\n# Frame,Time\r\n1,0.5\n\n2,0.6\u2028x\n",
            )
            archive.writestr(recording + "full_session_Right.avi", b"RIFF\x00\x00\x00\x00AVI " + random.randbytes(200))
        submission = submission_record(
            "0123456789abcdef" * 2, "dataset", "dataset-test", "ab" * 32, "Bigscreen Beyond \u2713 2e"
        )
        (OUT / "capture.zip").write_bytes(source.read_bytes())
        dataset_bundle(source, OUT / "dataset.zip", submission)
        log.write_bytes(b"at 192.168.1.20\r\ntoken=abc\rend \xc3\xbc\n")
        issue = submission_record("fedcba9876543210" * 2, "issue", "issue-test", "cd" * 32)
        issue_bundle("Froze on /home/alice", [log], OUT / "issue.zip", issue)
    identity = pyrage.x25519.Identity.from_str(IDENTITY)
    (OUT / "dataset.zip.age").write_bytes(pyrage.encrypt((OUT / "dataset.zip").read_bytes(), [identity.to_public()]))
    summary = inspect_bundle(OUT / "dataset.zip", "dataset")
    return {
        "submission": submission.decode(),
        "issue_submission": issue.decode(),
        "eyes": summary["eyes"],
        "members": summary["members"],
        "unpacked": summary["unpacked"],
        "recipient": str(identity.to_public()),
    }


def write(name, value):
    (OUT / name).write_text(
        json.dumps(value, ensure_ascii=True, separators=(",", ":")) + "\n", encoding="utf-8", newline="\n"
    )


os.environ["TZ"] = "UTC"
OUT.mkdir(parents=True, exist_ok=True)
localization.init_localization("de")
labels = [
    [version, version_label(version)]
    for version in ("dataset-2026-10-24-v3", "x2026-03-04-v12", "draft", "2026-1-24-v3")
]
write("text.json", {"redact": redaction_cases(), "hmd": hmd_cases(), "logs": log_cases(), "german_labels": labels})
write("archives.json", write_archives())
