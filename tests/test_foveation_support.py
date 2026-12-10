"""Where "Foveated rendering support" is offered at all (ovr/foveation_support.py): Windows
and Linux PCs, not a Steam Frame (its eye tracking is SteamVR's, and that build ships neither
the SteamVR driver nor the OpenXR layer) and not macOS. Where it isn't, the saved setting is
left alone but nothing is published or registered."""

import sys
import time
from types import SimpleNamespace
from unittest import mock

import pytest

import frame_eye
from ovr import foveation_support as fs
from ovr import openxr_layer_registration, steamvr_driver_registration, xr_runtime
from tests.osc_helpers import eye_msg, running_manager, use_free_ports, wait_until_sent


@pytest.fixture(autouse=True)
def _unchecked(monkeypatch):
    monkeypatch.setattr(fs, "_supported", None)  # checked once per run otherwise


def _machine(monkeypatch, tmp_path, platform, *, frame=False, frozen=False, driver=False, layer=False):
    monkeypatch.setattr(fs.sys, "platform", platform)
    monkeypatch.setattr(frame_eye, "is_steam_frame", lambda: frame)
    monkeypatch.setattr(sys, "frozen", frozen, raising=False)
    monkeypatch.setattr(steamvr_driver_registration, "bundled_driver_dir", lambda: tmp_path if driver else None)
    monkeypatch.setattr(openxr_layer_registration, "bundled_layer_dir", lambda: tmp_path if layer else None)


@pytest.mark.parametrize(
    "platform, machine, expected",
    [
        ("win32", dict(), True),
        ("win32", dict(frozen=True), True),  # PimaxMagic4All and Quad-Views-Foveated need neither
        ("darwin", dict(), False),
        ("linux", dict(), True),  # from source: the integrations are built by hand
        ("linux", dict(frozen=True, driver=True, layer=True), True),
        ("linux", dict(frozen=True, layer=True), True),
        ("linux", dict(frame=True), False),
        ("linux", dict(frame=True, frozen=True, driver=True, layer=True), False),
        # The Steam Frame build while its camera service isn't answering: still nothing to offer.
        ("linux", dict(frozen=True), False),
    ],
)
def test_supported_where_the_gaze_can_reach_something(monkeypatch, tmp_path, platform, machine, expected):
    _machine(monkeypatch, tmp_path, platform, **machine)
    assert fs.supported() is expected
    on, off = SimpleNamespace(gui_foveation_gaze=True), SimpleNamespace(gui_foveation_gaze=False)
    assert fs.enabled(on) is expected and fs.enabled(off) is False and fs.enabled(SimpleNamespace()) is False


def test_steamvr_counts_as_installed_once_it_has_run(monkeypatch, tmp_path):
    monkeypatch.setattr(steamvr_driver_registration, "openvrpaths_file", lambda: None)
    assert fs.steamvr_installed() is False
    monkeypatch.setattr(steamvr_driver_registration, "openvrpaths_file", lambda: tmp_path / "openvrpaths.vrpath")
    assert fs.steamvr_installed() is True


@pytest.mark.parametrize(
    "runtime, expected",
    [
        (None, ""),
        (xr_runtime.Runtime("C:\\Steam\\steamxr_win64.json", "SteamVR", xr_runtime.STEAMVR), ""),
        (xr_runtime.Runtime("C:\\VD\\virtualdesktop-openxr.json", "VDXR", xr_runtime.VDXR), "VDXR"),
        (xr_runtime.Runtime("/usr/share/openxr/1/openxr_monado.json", "Monado", xr_runtime.MONADO), "Monado"),
        (xr_runtime.Runtime("C:\\gone.json", "VDXR", xr_runtime.VDXR, exists=False), ""),  # uninstalled
    ],
)
def test_other_openxr_runtime(monkeypatch, runtime, expected):
    monkeypatch.setattr(xr_runtime, "active_runtime", lambda: runtime)
    assert fs.other_openxr_runtime() == expected


def test_other_openxr_runtime_survives_an_unreadable_one(monkeypatch):
    def broken():
        raise OSError("registry")

    monkeypatch.setattr(xr_runtime, "active_runtime", broken)
    assert fs.other_openxr_runtime() == ""


def test_unsupported_machine_publishes_and_registers_nothing(main_config_v2_params, monkeypatch):
    # A Steam Frame with the setting on (its default): VRChat output as usual, no gaze
    # for foveated rendering, and no SteamVR driver or OpenXR layer registered.
    monkeypatch.setattr(fs, "_supported", False)
    s = main_config_v2_params.settings
    use_free_ports(s)
    assert s.gui_foveation_gaze is True
    calls = []
    with (
        mock.patch("ovr.steamvr_driver_registration.sync_quietly", side_effect=lambda e: calls.append(("driver", e))),
        mock.patch("ovr.openxr_layer_registration.sync_quietly", side_effect=lambda e: calls.append(("layer", e))),
        running_manager(main_config_v2_params) as (manager, msg_queue),
    ):
        msg_queue.put(eye_msg(x=0.5))
        wait_until_sent(msg_queue)
        sender = manager.osc_sender
        assert sender.foveation_client is None and sender.foveation_sender.client is None
        assert sender.foveation_sender.shm.is_open is False
        assert ("/avatar/parameters/v2/EyeX", 0.5) in sender.vrc_client.messages
        deadline = time.monotonic() + 5
        while len(calls) < 2 and time.monotonic() < deadline:
            time.sleep(0.01)
    assert sorted(calls) == [("driver", False), ("layer", False)]
    assert s.gui_foveation_gaze is True  # the saved setting is not rewritten
