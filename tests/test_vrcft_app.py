# VRCFaceTracking next to EyeTrackVR: noticing it runs, when to offer its output, finding the ETVR module

import sys
from types import SimpleNamespace

import pytest

from config import EyeTrackSettingsConfig
from osc import vrcft_app


@pytest.mark.parametrize(
    "platform, check, name",
    [
        ("win32", "_windows_process_running", "vrcfacetracking.exe"),
        ("linux", "_linux_process_running", "VRCFaceTracking"),
    ],
)
def test_running_looks_for_the_app(monkeypatch, platform, check, name):
    import ovr

    seen = []
    service = SimpleNamespace(**{check: lambda n: seen.append(n) or True})
    monkeypatch.setitem(sys.modules, "ovr.openvr_service", service)
    monkeypatch.setattr(ovr, "openvr_service", service, raising=False)
    monkeypatch.setattr(vrcft_app.sys, "platform", platform)
    assert vrcft_app.running() is True
    assert seen == [name]

    def broken(_name):
        raise OSError("no process list")

    setattr(service, check, broken)
    assert vrcft_app.running() is False  # never ask on a guess


@pytest.mark.parametrize(
    "changes, running, offered",
    [
        ({}, True, True),
        ({}, False, False),
        ({"gui_vrcft_offer": False}, True, False),  # answered No
        (vrcft_app.OUTPUT_SETTINGS, True, False),  # answered Yes
    ],
)
def test_offered_only_while_both_apps_send(monkeypatch, changes, running, offered):
    monkeypatch.setattr(vrcft_app, "running", lambda: running)
    assert vrcft_app.should_offer(EyeTrackSettingsConfig(**changes)) is offered


def test_module_missing(monkeypatch, tmp_path):
    monkeypatch.setenv("APPDATA", str(tmp_path))
    assert vrcft_app.module_missing() is False  # no VRCFaceTracking folder: can't tell
    libs = tmp_path / "VRCFaceTracking" / "CustomLibs"
    (libs / "360b014b").mkdir(parents=True)
    (libs / "360b014b" / "VRCFaceTracking.Baballonia.dll").touch()
    assert vrcft_app.module_missing() is True
    (libs / "360b014b" / vrcft_app.MODULE_DLL).touch()
    assert vrcft_app.module_missing() is False
    (libs / "360b014b" / vrcft_app.MODULE_DLL).rename(libs / vrcft_app.MODULE_DLL)
    assert vrcft_app.module_missing() is False
