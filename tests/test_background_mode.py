"""Run in background (background_mode.py): tracking only while a VR game runs or the
window is open, a short grace period after, the sign-in start entry
(utils/login_autostart.py), the game the DFR controller sees, and the tray icon module."""

import sys
from types import SimpleNamespace

import pytest

import background_mode
from background_mode import TrackingGate
from config import EyeTrackSettingsConfig
from tests.test_dfr import make, scene, xr_app
from utils import login_autostart, tray_icon


# ---------------------------------------------------------------- gate


def test_off_always_tracks():
    gate = TrackingGate(grace_s=10)
    assert gate.update(False, False, "", 0.0)
    assert gate.update(False, False, "", 1000.0)


def test_started_hidden_waits_for_a_game():
    gate = TrackingGate(grace_s=10)
    assert not gate.update(True, False, "", 0.0)
    assert not gate.update(True, False, "", 500.0)
    assert gate.update(True, False, "Half-Life: Alyx", 501.0)


def test_game_closing_stops_after_the_grace_period():
    gate = TrackingGate(grace_s=10)
    assert gate.update(True, False, "Beat Saber", 0.0)
    assert gate.update(True, False, "", 5.0)  # SteamVR Home loading between games
    assert gate.update(True, False, "", 9.9)
    assert not gate.update(True, False, "", 10.0)


def test_open_window_tracks_and_closing_it_starts_the_grace_period():
    gate = TrackingGate(grace_s=10)
    assert not gate.update(True, False, "", 0.0)
    assert gate.update(True, True, "", 1.0)  # opened from the tray
    assert gate.update(True, False, "", 5.0)  # minimized again
    assert not gate.update(True, False, "", 11.0)


def test_turning_it_on_keeps_tracking_until_the_grace_runs_out():
    gate = TrackingGate(grace_s=10)
    assert gate.update(False, False, "", 0.0)
    assert gate.update(True, False, "", 3.0)
    assert not gate.update(True, False, "", 10.0)


def test_setting_is_off_by_default():
    assert EyeTrackSettingsConfig().gui_background_mode is False


@pytest.mark.parametrize(
    "argv, mode, wizard_done, hidden",
    [
        (["--background"], True, True, True),
        ([], True, True, False),  # opened by hand: show the window
        (["--background"], False, True, False),  # option turned off since
        (["--background"], True, False, False),  # setup wizard not done: it must be seen
    ],
)
def test_start_hidden(argv, mode, wizard_done, hidden):
    settings = SimpleNamespace(gui_background_mode=mode, gui_setup_wizard_done=wizard_done)
    assert background_mode.start_hidden(argv, settings) is hidden


# ---------------------------------------------------------------- the running game


def test_running_game_is_the_steamvr_scene_app(tmp_path):
    c, _ = make(str(tmp_path / "missing"))
    assert c.running_game() == ""
    scene(c, 100, key="steam.app.546560", name="Half-Life: Alyx")
    assert c.running_game() == "Half-Life: Alyx"
    scene(c, 0)
    assert c.running_game() == ""


@pytest.mark.parametrize("key", ["openvr.tool.steamvr_environments", "system.generated.x", "etvr.etvrapp"])
def test_steamvr_home_and_tools_are_no_game(tmp_path, key):
    c, _ = make(str(tmp_path / "missing"))
    scene(c, 100, key=key, name="SteamVR Home")
    assert c.running_game() == ""


def test_running_game_includes_openxr_apps_on_other_runtimes(tmp_path):
    c, _ = make(str(tmp_path / "missing"), steamvr=False)
    c.xr = [xr_app(app="Pavlov")]
    c.tick()
    assert c.running_game() == "Pavlov"


def test_scene_wanted_runs_the_game_monitor_without_the_dashboard(tmp_path):
    c, _ = make(str(tmp_path / "missing"))
    c.config.settings.gui_vr_dashboard = False
    wanted = []
    c._ensure_monitor = wanted.append
    c._companion_for_dashboard()
    c.scene_wanted = True
    c._companion_for_dashboard()
    assert wanted == [False, True]


# ---------------------------------------------------------------- sign-in start


def test_launch_args_from_source_end_with_background():
    args = login_autostart.launch_args()
    assert args[-1] == login_autostart.BACKGROUND_ARG
    assert len(args) == 3 and args[1].endswith(".py")


def test_windows_command_quotes_paths_with_spaces():
    cmd = login_autostart.windows_command([r"C:\Program Files\EyeTrackVR\EyeTrackApp.exe", "--background"])
    assert cmd == r'"C:\Program Files\EyeTrackVR\EyeTrackApp.exe" --background'


def test_desktop_entry_quotes_exec():
    text = login_autostart.desktop_entry(["/opt/Eye Track/EyeTrackApp", "--background"])
    assert 'Exec="/opt/Eye Track/EyeTrackApp" --background\n' in text
    assert text.startswith("[Desktop Entry]\n")


def test_windows_entry_is_added_and_removed(monkeypatch):
    store = {}
    monkeypatch.setattr(login_autostart.sys, "platform", "win32")
    monkeypatch.setattr(login_autostart, "_windows_get", lambda: store.get("v"))

    def put(command):
        if command is None:
            store.pop("v", None)
        else:
            store["v"] = command

    monkeypatch.setattr(login_autostart, "_windows_set", put)
    assert login_autostart.set_enabled(True)
    assert store["v"].endswith("--background")
    assert login_autostart.is_enabled()
    assert login_autostart.set_enabled(False)
    assert not login_autostart.is_enabled()


def test_linux_entry_is_added_and_removed(monkeypatch, tmp_path):
    monkeypatch.setattr(login_autostart.sys, "platform", "linux")
    monkeypatch.setenv("XDG_CONFIG_HOME", str(tmp_path))
    assert login_autostart.set_enabled(True)
    path = tmp_path / "autostart" / login_autostart.DESKTOP_NAME
    assert "--background" in path.read_text(encoding="utf-8")
    assert login_autostart.is_enabled()
    assert login_autostart.set_enabled(False)
    assert not path.exists()


# ---------------------------------------------------------------- tray icon


@pytest.mark.skipif(sys.platform != "win32", reason="the tray icon is Windows only")
def test_tray_structure_size_matches_windows():
    import ctypes

    # NOTIFYICONDATAW_V3_SIZE + hBalloonIcon: 976 bytes on 64-bit, 956 on 32-bit.
    expected = 976 if ctypes.sizeof(ctypes.c_void_p) == 8 else 956
    assert ctypes.sizeof(tray_icon._NOTIFYICONDATAW) == expected


def test_no_tray_elsewhere(monkeypatch):
    monkeypatch.setattr(tray_icon.sys, "platform", "linux")
    assert not tray_icon.supported()
    assert not tray_icon.signal_existing()
    assert not tray_icon.TrayIcon("x", "", lambda: None, lambda: None).start()
