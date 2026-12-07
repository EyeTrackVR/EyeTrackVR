"""The OpenXR layer's reports (native/openxr_layer/src/status.cpp) as the app reads them
(ovr/xr_apps.py), and the active runtime as the loader finds it (ovr/xr_runtime.py)."""

import json
import os
import time

import pytest

from ovr import xr_apps, xr_runtime

# One report exactly as status.cpp's toJson writes it (field order, null, escapes, newline).
LAYER_REPORT = (
    '{"version":1,"pid":4242,"exe":"C:\\\\Games\\\\DCS World\\\\bin\\\\DCS.exe","app":"DCS \\"World\\"",'
    '"engine":"","runtime":"VirtualDesktopXR","system":"Quest 3","graphics":"d3d11","eye_gaze_enabled":true,'
    '"quad_views_requested":false,"gaze_source":"etvr","gaze_published":true,"supports_reported":null,'
    '"qvf":true,"qvf_gaze_reads":120,"app_gaze_reads":0,"last_gaze_unix_ms":1796000382975,'
    '"updated_unix_ms":1796000382975}\n'
)


def test_layer_report_format():
    app = xr_apps.parse(LAYER_REPORT, key="4242-2")
    assert (app.pid, app.key, app.app, app.exe_name) == (4242, "4242-2", 'DCS "World"', "dcs.exe")
    assert (app.runtime, app.system, app.graphics, app.gaze_source) == ("VirtualDesktopXR", "Quest 3", "d3d11", "etvr")
    assert app.qvf and app.qvf_gaze_reads == 120 and app.supports_reported is None
    assert xr_apps.parse(LAYER_REPORT.replace('"version":1', '"version":2')) is None
    assert xr_apps.parse("{truncated") is None


def _write(directory, key, **fields):
    data = json.loads(LAYER_REPORT)
    data.update(fields)
    (directory / f"{key}.json").write_text(json.dumps(data), encoding="utf-8")


def test_only_live_processes_count_and_stale_reports_are_removed(tmp_path, monkeypatch):
    monkeypatch.setattr(xr_apps.sys, "platform", "win32")
    _write(tmp_path, "10-1", pid=10, exe="C:\\Games\\a.exe", updated_unix_ms=1)
    _write(tmp_path, "20-1", pid=20, exe="C:\\Games\\b.exe", updated_unix_ms=2)  # crashed
    _write(tmp_path, "30-1", pid=30, exe="C:\\Games\\c.exe", updated_unix_ms=3)  # pid reused by another program
    (tmp_path / "40-1.json").write_bytes(b"\xff not json")
    exes = {10: "c:\\games\\A.EXE", 30: "C:\\Windows\\notepad.exe", 40: ""}
    apps = xr_apps.read_apps(tmp_path, alive=lambda pid: pid in exes, exe_of=lambda pid: exes.get(pid, ""))
    assert [a.pid for a in apps] == [10]
    assert sorted(p.name for p in tmp_path.iterdir()) == ["10-1.json", "40-1.json"]


def test_foreground_is_the_game_reading_gaze():
    now = int(time.time() * 1000)
    idle = xr_apps.XrApp(pid=1, gaze_source="none", updated_unix_ms=now)
    served = xr_apps.XrApp(pid=2, gaze_source="etvr", updated_unix_ms=now - 10)
    reading = xr_apps.XrApp(pid=3, gaze_source="etvr", last_gaze_unix_ms=now, updated_unix_ms=now - 20)
    assert xr_apps.foreground([idle, served, reading]).pid == 3
    assert xr_apps.foreground([idle, served]).pid == 2
    assert xr_apps.foreground([idle]).pid == 1
    assert xr_apps.foreground([]) is None


def test_linux_runtime_search_order_matches_the_loader():
    env = {"HOME": "/home/u", "XDG_CONFIG_DIRS": "/opt/xdg:/etc/xdg"}
    assert xr_runtime.linux_candidates(env, arch="x86_64") == [
        "/home/u/.config/openxr/1/active_runtime.x86_64.json",
        "/home/u/.config/openxr/1/active_runtime.json",
        "/opt/xdg/openxr/1/active_runtime.x86_64.json",
        "/opt/xdg/openxr/1/active_runtime.json",
        "/etc/xdg/openxr/1/active_runtime.x86_64.json",
        "/etc/xdg/openxr/1/active_runtime.json",
        "/etc/openxr/1/active_runtime.x86_64.json",
        "/etc/openxr/1/active_runtime.json",
    ]


@pytest.mark.parametrize(
    "manifest, content, name, kind",
    [
        (
            "C:\\Program Files\\Virtual Desktop Streamer\\OpenXR\\virtualdesktop-openxr.json",
            "{}",
            "Virtual Desktop (VDXR)",
            xr_runtime.VDXR,
        ),
        (
            "C:\\Steam\\steamapps\\common\\SteamVR\\steamxr_win64.json",
            '{"runtime": {"name": "SteamVR"}}',
            "SteamVR",
            xr_runtime.STEAMVR,
        ),
        (
            "/usr/share/openxr/1/openxr_wivrn.json",
            '{"runtime": {"library_path": "../../../lib/wivrn/libopenxr_wivrn.so"}}',
            "WiVRn",
            xr_runtime.WIVRN,
        ),
        ("/opt/x/runtime.json", '{"runtime": {"name": "Acme XR"}}', "Acme XR", xr_runtime.OTHER),
    ],
)
def test_runtime_names(manifest, content, name, kind):
    runtime = xr_runtime.describe(manifest, read=lambda path: content)
    assert (runtime.name, runtime.kind, runtime.exists) == (name, kind, True)


def test_missing_runtime_manifest(tmp_path):
    runtime = xr_runtime.active_runtime(env={"XR_RUNTIME_JSON": str(tmp_path / "gone.json")})
    assert runtime is not None and not runtime.exists


def test_linux_keeps_reports_it_cannot_place_until_a_day_old(tmp_path, monkeypatch):
    # A game in another PID namespace (Flatpak Steam) has a pid that means nothing here.
    monkeypatch.setattr(xr_apps.sys, "platform", "linux")
    _write(tmp_path, "7-1", pid=7, exe="/games/a")
    _write(tmp_path, "8-1", pid=8, exe="/games/b")
    old = time.time() - xr_apps.UNSEEN_DELETE_S - 60
    os.utime(tmp_path / "8-1.json", (old, old))
    assert xr_apps.read_apps(tmp_path, alive=lambda pid: False, exe_of=lambda pid: "") == []
    assert sorted(p.name for p in tmp_path.iterdir()) == ["7-1.json"]
