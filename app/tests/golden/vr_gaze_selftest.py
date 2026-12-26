# Reports of the Python "Check VR eye gaze" self-test for tests/vr/test_gaze_selftest.cpp.
# From the repository: PYTHONPATH=eyetrackapp python app/tests/golden/vr_gaze_selftest.py
import copy
import json
from datetime import datetime
from pathlib import Path
from types import SimpleNamespace

from osc.gaze_shared_memory import GazeEye
from ovr import gaze_selftest as st
from ovr import xr_apps, xr_runtime

OUT = Path(__file__).resolve().parents[1] / "fixtures" / "vr" / "gaze_selftest.json"
NOW = 50_000_000_000
WHEN = datetime(2026, 11, 14, 10, 10, 0)


def line(text, level="Info"):
    return f"Sat Nov 14 2026 10:10:01.946 [{level}] - {text}"


def session(*lines):
    start = "vrserver 2.18.4 startup with PID=15812, config=C:\\Steam\\config, runtime=C:\\SteamVR, arch=win64"
    return "\n".join([line("====="), line(start), line("[vrserver] watchdogs enabled"), *lines]) + "\n"


def driver(text):
    return line("eyetrackvr: " + text)


LOADED = line("Loaded server driver eyetrackvr (IServerTrackedDeviceProvider_004) from C:\\driver_eyetrackvr.dll")
START, WATCHING = driver("EyeTrackVR gaze driver starting"), driver("Watching for the HMD")
ATTACH = driver("Attach via shim to device 0: CreateEyeTrackingComponent -> None (0)")
WRAP = driver("Wrapping HMD 'LHR-1234ABCD' to attach eye tracking")
PROP = "Prop_SupportsXrEyeGazeInteraction_Bool = "
GOOD = session(LOADED, START, WATCHING, line("lighthouse: LHR-1234ABCD H: Activating"), WRAP, ATTACH, driver(PROP + "0 -> 0"), driver(PROP + "1 -> 0"))
DENIED = session(LOADED, START, WATCHING, WRAP, driver("Attach via shim to device 0: CreateEyeTrackingComponent -> PermissionDenied (7)"))

BASE = {
    "setting": True,
    "supported": True,
    "gaze": {
        "exists": True,
        "where": "Local\\EyeTrackVR.Gaze.v1",
        "sample": {"clock": 1, "count": 42, "pid": 1234, "age_ns": 10_000_000, "flags": 3, "direction": [0.1, -0.25, -0.96]},
    },
    "mutex": True,
    "driver": {"manifest": True, "binary": True, "paths_file": "openvrpaths.vrpath", "registered": ["eyetrackvr"], "setting": ""},
    "layer": {"bundled": True, "installed": True, "entries": ["layer.json"]},
    "eac": False,
    "steamvr": True,
    "log": {"path": "vrserver.txt", "text": GOOD, "searched": ["vrserver.txt"]},
    "probe": {
        "ok": True,
        "hmd_connected": True,
        "tracking_system": "lighthouse",
        "model": "Index",
        "manufacturer": "Valve",
        "runtime_version": "2.18.4",
        "interface": "IVRSystem_023",
        "prop": {"value": True, "code": 0, "error": "TrackedProp_Success"},
        "foveation": {"available": True, "where": "test", "samples": [1, 2], "errors": []},
    },
    "runtime": {"manifest": "virtualdesktop-openxr.json", "name": "VDXR", "kind": "vdxr", "exists": True},
    "xr_apps": [{"pid": 50, "app": "DCS World", "runtime": "VDXR", "graphics": "d3d11", "gaze_source": "etvr", "qvf": True, "qvf_gaze_reads": 90, "recent": True}],
    "quad_views": True,
    "from_source": False,
}


def merged(base, change):
    out = copy.deepcopy(base)
    for key, value in change.items():
        out[key] = merged(out[key], value) if isinstance(value, dict) and isinstance(out.get(key), dict) else value
    return out


def log(*lines):
    return {"log": {"text": session(*lines)}}


NO_STEAMVR = {"driver": {"paths_file": None, "registered": None}, "steamvr": False}
STEAMVR_GAME = {"pid": 7, "app": "Game", "runtime": "SteamVR/OpenXR", "system": "HMD", "gaze_source": "runtime", "app_gaze_reads": 4}
CASES = {
    "good": {},
    "unsupported": {"supported": False},
    "setting off": {"setting": False},
    "no block": {"gaze": {"exists": False, "sample": None}},
    "bad block": {"gaze": {"sample": None}},
    "nothing published": {"gaze": {"sample": {"count": 0}}},
    "stale": {"gaze": {"sample": {"age_ns": 4_200_000_000}}},
    "from the future": {"gaze": {"sample": {"age_ns": -3_000_000_000}}},
    "eyes closed": {"gaze": {"sample": {"flags": 2, "age_ns": 20_000_000}}},
    "other clock": {"gaze": {"sample": {"clock": 99, "flags": 0}}},
    "no mutex": {"mutex": False},
    "not windows": {"mutex": None, "quad_views": None},
    "no driver": {"driver": {"manifest": False, "binary": False}},
    "no driver from source": {"driver": {"binary": False}, "from_source": True},
    "never ran steamvr": {"driver": {"paths_file": None, "registered": None}, "runtime": None},
    "unreadable paths": {"driver": {"registered": None}},
    "not registered": {"driver": {"registered": []}},
    "registered elsewhere": {"driver": {"registered": ["other", "older"]}},
    "driver off": {"driver": {"setting": "disabled"}},
    "driver in safe mode": {"driver": {"setting": "blocked_by_safe_mode"}},
    "no layer": {"layer": {"bundled": False, "installed": False, "entries": []}},
    "no layer from source": {"layer": {"bundled": False, "installed": False, "entries": []}, "from_source": True},
    "layer elsewhere": {"layer": {"installed": False, "entries": ["old.json", "older.json"]}},
    "layer kept out": {"layer": {"installed": False, "entries": []}, "eac": True},
    "steamvr closed": {"steamvr": False},
    "no log": {"log": {"path": None, "text": "", "searched": ["a.txt", "b.txt"]}},
    "denied": {"log": {"text": GOOD + DENIED}},
    "log says disabled": log(line("Not loading driver eyetrackvr because it is disabled in settings", "Warning")),
    "not loaded": log(line("lighthouse: hello")),
    "not loaded last time": {**log(line("lighthouse: hello")), "steamvr": False},
    "no headset": log(LOADED, START, WATCHING),
    "no headset, no hook": {**log(LOADED, START, driver("Could not patch IVRServerDriverHost::TrackedDeviceAdded"), driver("HMD shim unavailable; relying on direct attach")), "steamvr": False},
    "attach rejected": log(LOADED, START, driver("Attach via direct to device 3: CreateEyeTrackingComponent -> InvalidParam (4)")),
    "no property": log(LOADED, START, ATTACH),
    "property failed": log(LOADED, START, ATTACH, driver(PROP + "1 -> 3")),
    "property zero": log(LOADED, START, ATTACH, driver(PROP + "0 -> 0")),
    "updates rejected": log(LOADED, START, ATTACH, driver(PROP + "1 -> 0"), driver("UpdateEyeTrackingComponent -> InvalidHandle (3)")),
    "no session": {"probe": {"ok": False, "error": "InitError_Init_NoServerForBackgroundApp"}},
    "headset off": {"probe": {"hmd_connected": False, "model": None, "manufacturer": None}},
    "headset without names": {"probe": {"tracking_system": None, "model": None}},
    "no gaze property": {"probe": {"prop": {"value": False, "code": 4, "error": "TrackedProp_UnknownProperty"}}},
    "gaze property false": {"probe": {"prop": {"value": False}}},
    "no foveation call": {"probe": {"foveation": {"available": False, "where": "not available in this OpenVR binding"}}},
    "foveation fixed": {"probe": {"foveation": {"samples": [5, 5, 5]}}},
    "foveation broken": {"probe": {"foveation": {"samples": [], "errors": ["a", "b", "c", "d"]}}},
    "runtime gone": {"runtime": {"exists": False}},
    "steamvr runtime": {"runtime": {"name": "SteamVR", "kind": "steamvr"}},
    "no openxr": {"runtime": None, "xr_apps": []},
    "no quad views": {"quad_views": False, "xr_apps": [{"pid": 9, "app": "Pavlov VR", "gaze_source": "etvr", "quad_views_requested": True}]},
    "restart the game": {"xr_apps": [{"pid": 50, "app": "DCS World", "gaze_source": "etvr", "eye_gaze_enabled": True, "supports_reported": False}]},
    "several games": {"xr_apps": [STEAMVR_GAME, {"pid": 8, "exe": "C:\\g\\a.exe", "gaze_source": "etvr", "qvf": True}, {"pid": 10, "gaze_source": "none"}]},
    "game on a headset with eye tracking": {"xr_apps": [STEAMVR_GAME], "driver": {"registered": []}},
    "no steamvr": NO_STEAMVR,
    "no steamvr, no game": {**NO_STEAMVR, "xr_apps": []},
    "no steamvr, no layer": {**NO_STEAMVR, "layer": {"installed": False, "entries": []}},
}


def probes(case):
    gaze, drv, layer, log_tail, runtime = (case[key] for key in ("gaze", "driver", "layer", "log", "runtime"))
    sample = gaze["sample"]
    if sample is not None:
        eye = GazeEye(tuple(sample["direction"]), 0.5, 0.75, sample["flags"])
        sample = {
            "clock": sample["clock"],
            "sample_count": sample["count"],
            "pid": sample["pid"],
            "publish_time_ns": NOW - sample["age_ns"],
            "eyes": [eye, eye, eye],
        }

    def app(fields):
        fields = dict(fields)
        recent = fields.pop("recent", False)
        return xr_apps.XrApp(last_gaze_unix_ms=2**53 if recent else 0, **fields)

    return st.Probes(
        supported=lambda: case["supported"],
        read_gaze=lambda: st.GazeBlock(gaze["exists"], sample, gaze["where"]),
        now_ns=lambda: NOW,
        clock_id=lambda: 1,
        mutex_exists=lambda: case["mutex"],
        driver_state=lambda: st.DriverState(
            Path("eyetrackvr"),
            "driver.dll",
            drv["manifest"],
            drv["binary"],
            Path(drv["paths_file"]) if drv["paths_file"] else None,
            drv["registered"],
            drv["setting"] or None,
        ),
        layer_state=lambda: st.LayerState(Path("layer"), layer["bundled"], layer["installed"], layer["entries"]),
        eac_running=lambda: case["eac"],
        steamvr_running=lambda: case["steamvr"],
        vrserver_log=lambda: st.LogTail(Path(log_tail["path"]) if log_tail["path"] else None, log_tail["text"], log_tail["searched"]),
        openvr_probe=lambda: case["probe"],
        xr_runtime=lambda: runtime and xr_runtime.Runtime(runtime["manifest"], runtime["name"], runtime["kind"], runtime["exists"]),
        xr_apps=lambda: [app(fields) for fields in case["xr_apps"]],
        quad_views=lambda: case["quad_views"],
        frozen=not case["from_source"],
    )


def main():
    out = {}
    for name, change in CASES.items():
        case = merged(BASE, change)
        checks = st.run_checks(SimpleNamespace(gui_foveation_gaze=case["setting"]), probes(case))
        crashed = [c for c in checks if "crashed" in c.message]
        assert not crashed, (name, crashed)
        report = st.format_report(checks, WHEN).replace("Foveated rendering support", "Share gaze with games")  # its name in the C++ app
        out[name] = {"change": change, "report": report}
    data = {"now_ns": NOW, "base": BASE, "cases": out}
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(data, indent=1, ensure_ascii=False) + "\n", encoding="utf-8")


main()
