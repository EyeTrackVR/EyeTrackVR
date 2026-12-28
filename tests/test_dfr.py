# Per-game DFR: off until enabled per game, remembered, live on/off and quality through the FR-Utility registry values

import hashlib
import io
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import threading
import time
import tomllib
import types
from types import SimpleNamespace
import zipfile

import pytest

from config import EyeTrackSettingsConfig
from ovr import dfr, dfr_monitor, dfr_setup
from tests.tk_support import tk_module_root, tk_root  # noqa: F401

LANG_EN = Path(__file__).resolve().parents[1] / "eyetrackapp" / "lang" / "en.toml"
GAME = "steam.app.823500"  # a Direct3D 11 OpenVR game with no foveation of its own


class FakeRegistry:
    def __init__(self, **values):
        self.values = dict(values)
        self.writes = []  # "mode" writes, in order

    def set(self, name, value):
        self.values[name] = value
        if name == "mode":
            self.writes.append(value)

    def get(self, name):
        return self.values.get(name)


class FakeConfig:
    def __init__(self, tool_dir=""):
        self.settings = SimpleNamespace(gui_dfr_tool_dir=tool_dir, gui_dfr_games={}, gui_foveation_gaze=True)
        self.saves = 0

    def update(self, data, save=False):
        for k, v in data.items():
            setattr(self.settings, k, v)
        self.saves += int(save)


@pytest.fixture()
def tool(tmp_path):
    d = tmp_path / "PimaxMagic4All"
    d.mkdir()
    for name in dfr.TOOL_FILES:
        (d / name).write_bytes(b"x" + name.encode())
    return d


def make(
    tool_dir,
    *,
    steamvr=True,
    dfr_ui=False,
    system_ok=True,
    gaze=True,
    loads=True,
    registry=None,
    quad_views=True,
    steamvr_installed=True,
    other_runtime=False,
):
    # loads: what the game's module list says after MagicAttach ran
    attaches = []

    def attach(tool_dir, pid):
        attaches.append(pid)
        if loads:
            c.injected.add(pid)
        return True

    def has_module(pid):
        if pid in c.injected:
            return True
        return None if loads is None else False

    c = dfr.DfrController(
        config=FakeConfig(str(tool_dir)),
        registry=registry or FakeRegistry(),
        attach=attach,
        steamvr_running=lambda: steamvr,
        dfr_ui_running=lambda: dfr_ui,
        system_files_ok=lambda d: system_ok,
        gaze_ready=lambda: c.gaze,
        has_module=has_module,
        tracking=lambda exe: c.tracker,
        is_active=lambda pid: c.in_use,
        modules=lambda pid: c.modules,
        quad_views_ok=lambda: c.quad_views,
        xr_apps=lambda: c.xr,
        xr_gaze_ready=lambda: c.gaze,
        supported=lambda: c.supported,
        steamvr_installed=lambda: c.steamvr_installed,
        other_runtime=lambda: c.other_runtime,
        driver_registered=lambda: c.driver,
    )
    c.supported, c.steamvr_installed, c.other_runtime = True, steamvr_installed, other_runtime
    c.driver = False  # EyeTrackVR's SteamVR driver is registered with SteamVR
    c.quad_views = quad_views
    c.xr = []  # the OpenXR layer's reports (ovr/xr_apps.py)
    c.modules = {"d3d11.dll", "openvr_api.dll"}  # a Direct3D 11 OpenVR game
    c.gaze, c.tracker, c.injected, c.in_use = gaze, dfr.TRACKING_UNKNOWN, set(), True
    c._ensure_monitor = lambda running: None  # no real monitor process in tests
    c.PROCESS_CHECK_S = c.TOOL_CHECK_S = c.SYSTEM_CHECK_S = c.LOG_READ_S = c.XR_CHECK_S = 0.0
    return c, attaches


def scene(c, pid, key=GAME, name="Half-Life: Alyx", exe=""):
    c.on_monitor_message({"type": "scene", "pid": pid, "key": key, "name": name, "exe": exe})


def xr_app(pid=200, *, gaze_ago_ms=None, **fields):
    # An OpenXR layer report; gaze_ago_ms: gaze last located that long ago (None: never)
    from ovr import xr_apps

    values = dict(pid=pid, app="Some Game", runtime="VirtualDesktopXR", graphics="d3d11", gaze_source="etvr")
    values.update(fields)
    if gaze_ago_ms is not None:
        values["last_gaze_unix_ms"] = int(time.time() * 1000) - gaze_ago_ms
    return xr_apps.XrApp(**values)


# ------------------------------------------------------------------ decisions


def test_steamvr_off_touches_nothing(tool):
    c, attaches = make(tool, steamvr=False)
    assert c.tick().state == dfr.STEAMVR_OFF
    assert c.registry.values == {} and attaches == []


@pytest.mark.parametrize("steamvr", [False, True])
def test_missing_quad_views_is_reported_before_any_game(tool, steamvr):
    # PimaxMagic4All set up, Quad-Views-Foveated not: Set up must be offered without a game
    c, _ = make(tool, steamvr=steamvr, quad_views=False)
    st = c.tick()
    assert st.state == (dfr.NO_GAME if steamvr else dfr.STEAMVR_OFF) and not st.quad_views
    c.quad_views = True
    c.recheck_setup()
    assert c.tick().quad_views


def test_new_game_is_off_and_never_touched(tool):
    c, attaches = make(tool)
    scene(c, 100)
    st = c.status()
    assert (st.state, st.game_name, st.enabled, st.mode) == (dfr.OFF, "Half-Life: Alyx", False, "balanced")
    assert c.registry.values == {} and attaches == []


def test_enable_attaches_once_and_writes_quality_live(tool):
    c, attaches = make(tool)
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    assert c.tick().state == dfr.ATTACHED
    assert attaches == [100] and c.registry.writes == [dfr.MODES["balanced"]]
    entry = c.config.settings.gui_dfr_games[GAME]
    assert entry == {"enabled": True, "mode": "balanced", "name": "Half-Life: Alyx"} and c.config.saves == 1

    c.set_game(GAME, mode="maximum")  # live quality change, no re-attach
    assert attaches == [100] and c.registry.writes[-1] == dfr.MODES["maximum"]

    c.set_game(GAME, enabled=False)  # live off
    assert c.status().state == dfr.OFF and c.registry.writes[-1] == dfr.MODE_OFF
    c.set_game(GAME, enabled=True)  # same process: already injected
    assert attaches == [100] and c.registry.writes[-1] == dfr.MODES["maximum"]

    for _ in range(3):
        c.tick()
    assert attaches == [100] and c.registry.writes.count(dfr.MODES["maximum"]) == 2  # no rewrite spam


def test_settings_are_in_the_registry_before_the_game_is_attached(tool):
    # The injected code reads them as it loads; DFR-UI's "force fixed" must not survive
    c, _ = make(tool, registry=FakeRegistry(ignore_eye_tracking=1, invert_y_axis=1))
    seen = []
    c._attach = lambda d, pid: seen.append(dict(c.registry.values)) or True
    scene(c, 100)
    c.set_game(GAME, enabled=True, mode="minimum")
    assert seen == [{"ignore_eye_tracking": 0, "invert_y_axis": 0, "mode": dfr.MODES["minimum"]}]
    from osc import foveation_gaze_sender

    assert not foveation_gaze_sender._pm4a_flipped
    c.set_game(GAME, invert_y=True)  # per game, live
    assert c.registry.values["invert_y_axis"] == 1 and c.status().invert_y
    assert foveation_gaze_sender._pm4a_flipped  # the gaze sender corrects for the flipped game


def test_mode_changed_behind_our_back_is_put_back(tool):
    c, _ = make(tool)
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    c.registry.values["mode"] = dfr.MODES["debug"]  # e.g. DFR-UI opened and closed
    c.tick()
    assert c.registry.values["mode"] == dfr.MODES["balanced"]


def test_remembered_game_attaches_again_after_restart_and_others_are_off(tool):
    c, attaches = make(tool)
    scene(c, 100)
    c.set_game(GAME, enabled=True, mode="minimum")
    scene(c, 0)
    assert c.status().state == dfr.NO_GAME and c.registry.writes[-1] == dfr.MODE_OFF
    scene(c, 200)  # the game restarted: new process
    assert attaches == [100, 200] and c.registry.writes[-1] == dfr.MODES["minimum"]
    scene(c, 300, key="steam.app.111", name="Other Game")  # not enabled
    assert c.status().state == dfr.OFF and c.registry.writes[-1] == dfr.MODE_OFF and attaches == [100, 200]


def test_game_back_in_front_is_not_attached_twice(tool):
    c, attaches = make(tool)
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    scene(c, 0)
    scene(c, 100)  # same process again
    assert attaches == [100] and c.tick().state == dfr.ATTACHED


def test_app_restart_finds_the_game_already_injected(tool):
    # A fresh controller (the app restarted) while the game still runs with the DLLs in
    c, attaches = make(tool, registry=FakeRegistry(mode=dfr.MODES["maximum"]))
    c.injected.add(100)
    c.config.settings.gui_dfr_games = {GAME: {"enabled": True, "mode": "minimum"}}
    scene(c, 100)
    assert attaches == [] and c.status().state == dfr.ATTACHED
    assert c.registry.values["mode"] == dfr.MODES["minimum"]

    c, attaches = make(tool, registry=FakeRegistry(mode=dfr.MODES["maximum"]))
    c.injected.add(100)
    scene(c, 100)  # this game is off in the app, but the last run left it foveated
    assert c.status().state == dfr.OFF and c.registry.values["mode"] == dfr.MODE_OFF and attaches == []


def test_a_mode_left_by_dfr_ui_is_not_touched_for_a_game_we_never_injected(tool):
    c, _ = make(tool, registry=FakeRegistry(mode=dfr.MODES["maximum"]))
    scene(c, 100)
    assert c.status().state == dfr.OFF and c.registry.writes == []


def test_nothing_is_attached_until_the_gaze_output_is_up(tool):
    # The injected code picks its eye tracker once: attaching early means fixed foveation
    c, attaches = make(tool, gaze=False)
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    assert c.status().state == dfr.GAZE_OFF and attaches == [] and c.registry.values == {}
    c.gaze = True
    c.tick()
    assert attaches == [100]
    c.gaze = False  # gaze going away later does not undo a loaded game
    assert c.tick().state == dfr.ATTACHED


def test_attach_is_confirmed_from_the_games_module_list(tool):
    c, attaches = make(tool, loads=False)
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    assert c.status().state == dfr.ATTACHING and c.registry.values["mode"] == dfr.MODES["balanced"]
    c.injected.add(100)
    assert c.tick().state == dfr.ATTACHED and attaches == [100]


def test_injected_but_unused_is_not_reported_as_on(tool):
    # Seen live: attached to a running game, the injected DLL sat there and the game's rendering never went through it
    c, attaches = make(tool)
    c.in_use = False
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    assert c.tick().state == dfr.ATTACHING  # give the game a moment to pick it up
    c.ATTACH_CONFIRM_S = 0.0
    assert c.tick().state == dfr.IDLE and attaches == [100]
    assert c.registry.values["mode"] == dfr.MODES["balanced"]  # kept, in case it starts late
    c.in_use = True
    assert c.tick().state == dfr.ATTACHED
    c.in_use = None  # a process that can no longer be inspected stays as it was
    assert c.tick().state == dfr.ATTACHED


def test_game_that_never_loads_the_dlls_fails_and_can_be_retried(tool):
    c, attaches = make(tool, loads=False)
    c.ATTACH_CONFIRM_S = 0.0
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    assert c.tick().state == dfr.ATTACH_FAILED and attaches == [100]
    assert c.registry.values["mode"] == dfr.MODES["balanced"]  # kept: the DLLs may load late
    c.tick()
    assert attaches == [100]  # not retried every tick
    c.retry_attach()
    assert attaches == [100, 100]
    c.injected.add(100)
    assert c.tick().state == dfr.ATTACHED


def test_process_that_cannot_be_inspected_is_trusted_after_magic_attach(tool):
    c, attaches = make(tool, loads=None)  # e.g. an elevated game
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    assert c.tick().state == dfr.ATTACHED
    scene(c, 0)
    scene(c, 100)
    assert attaches == [100] and c.status().state == dfr.ATTACHED


def test_status_says_whether_the_game_follows_the_eyes(tool):
    c, _ = make(tool)
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    assert c.tick().tracking == dfr.TRACKING_UNKNOWN
    c.tracker = "VRChat OSC (EyeTrackVR)"
    assert c.tick().tracking == "VRChat OSC (EyeTrackVR)"


# ------------------------------------------------------------------ method per game


def test_known_and_detected_methods():
    d3d11_openvr = {"d3d11.dll", "openvr_api.dll"}.__contains__
    assert dfr.detect_method("steam.app.1", "", d3d11_openvr) == (dfr.METHOD_INJECT, "")
    assert dfr.detect_method("steam.app.546560", "", d3d11_openvr) == (dfr.METHOD_NATIVE, "")  # Half-Life: Alyx
    assert dfr.detect_method("steam.app.223750", "", d3d11_openvr) == (dfr.METHOD_OPENXR, "")  # DCS World
    assert dfr.detect_method("pid.7", "D:\\DCS World\\bin\\DCS.exe", d3d11_openvr) == (dfr.METHOD_OPENXR, "")
    openxr = {"d3d11.dll", "openxr_loader.dll"}.__contains__
    assert dfr.detect_method("steam.app.1", "", openxr) == (dfr.METHOD_OPENXR, "")
    both = {"d3d11.dll", "openxr_loader.dll", "openvr_api.dll"}.__contains__  # OpenVR game that ships the loader
    assert dfr.detect_method("steam.app.1", "", both) == (dfr.METHOD_INJECT, "")
    vulkan = {"vulkan-1.dll", "openvr_api.dll"}.__contains__
    assert dfr.detect_method("steam.app.1", "", vulkan) == (dfr.METHOD_NONE, "Vulkan")
    assert dfr.detect_method("steam.app.1", "", lambda dll: None) == (dfr.METHOD_INJECT, "")  # can't inspect


def test_native_and_openxr_games_are_never_injected(tool):
    c, attaches = make(tool)
    c.config.settings.gui_dfr_games = {"steam.app.546560": {"enabled": True, "mode": "maximum"}}
    scene(c, 100, key="steam.app.546560")  # Half-Life: Alyx: it foveates itself
    st = c.status()
    assert (st.state, st.method, st.method_choice) == (dfr.NATIVE, dfr.METHOD_NATIVE, dfr.METHOD_AUTO)
    assert attaches == [] and c.registry.values == {}

    c.modules = {"d3d11.dll", "openxr_loader.dll"}
    scene(c, 200, key="steam.app.999")
    c.set_game("steam.app.999", enabled=True)
    assert c.status().state == dfr.OPENXR and attaches == []
    c.quad_views = False  # Quad-Views-Foveated missing: Set up offers to install it
    c.recheck_setup()
    assert c.status().state == dfr.NEEDS_QUAD_VIEWS and attaches == []
    assert c.status().state in dfr.SET_UP_STATES and c.status().state not in dfr.SETUP_STATES
    assert c.dashboard_state(c.status())["note"]
    c.quad_views = True

    c.modules = {"vulkan-1.dll", "openvr_api.dll"}
    scene(c, 300, key="steam.app.998")
    c.set_game("steam.app.998", enabled=True)
    assert (c.status().state, c.status().detail) == (dfr.RENDERER, "Vulkan") and attaches == []


def test_method_can_be_overridden_per_game(tool):
    c, attaches = make(tool)
    scene(c, 100, key="steam.app.546560")
    c.set_game("steam.app.546560", enabled=True, method=dfr.METHOD_INJECT)  # the user knows better
    assert c.tick().state == dfr.ATTACHED and attaches == [100]
    assert c.config.settings.gui_dfr_games["steam.app.546560"]["method"] == dfr.METHOD_INJECT
    c.set_game("steam.app.546560", method=dfr.METHOD_NONE)
    assert c.status().state == dfr.DISABLED and c.registry.values["mode"] == dfr.MODE_OFF
    c.set_game("steam.app.546560", method=dfr.METHOD_AUTO)
    assert c.status().state == dfr.NATIVE
    assert "method" not in c.config.settings.gui_dfr_games["steam.app.546560"]  # automatic is not stored


def test_detection_follows_the_game_while_it_starts_then_settles(tool):
    c, attaches = make(tool)
    c.modules = {"vulkan-1.dll"}  # nothing Direct3D yet
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    assert c.status().state == dfr.RENDERER and attaches == []
    c.modules = {"vulkan-1.dll", "d3d11.dll", "openvr_api.dll"}  # the renderer came up a moment later
    assert c.tick().state in (dfr.ATTACHING, dfr.ATTACHED) and attaches == [100]
    c.METHOD_SETTLE_S = 0.0
    c.modules = set()
    assert c.tick().method == dfr.METHOD_INJECT  # settled: later module changes don't flip it


def test_anti_cheat_games_are_never_attached(tool, tmp_path):
    c, attaches = make(tool)
    scene(c, 100, key="steam.app.438100", name="VRChat")
    c.set_game("steam.app.438100", enabled=True)
    assert c.status().state == dfr.BLOCKED and "Easy Anti-Cheat" in c.status().detail
    assert attaches == [] and c.registry.writes == []

    game = tmp_path / "SomeGame"
    (game / "EasyAntiCheat").mkdir(parents=True)
    (game / "bin").mkdir()
    scene(c, 101, key="steam.app.222", name="EAC Game", exe=str(game / "bin" / "game.exe"))
    c.set_game("steam.app.222", enabled=True)
    assert c.status().state == dfr.BLOCKED and attaches == []


def test_setup_states(tool, tmp_path):
    c, attaches = make(tmp_path / "missing")
    scene(c, 100)
    assert c.status().state == dfr.TOOL_MISSING
    c, attaches = make(tool, system_ok=False)
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    assert c.status().state == dfr.NEEDS_SYSTEM_FILES and attaches == []
    c, attaches = make(tool, dfr_ui=True)
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    assert c.status().state == dfr.DFR_UI_RUNNING and attaches == []


def test_nothing_runs_until_setup_is_done(tool, tmp_path):
    # No SteamVR polling and no monitor process for someone who never set DFR up
    polls, monitors = [], []
    c, _ = make(tmp_path / "missing")
    c._steamvr_running = lambda: polls.append(1) or True
    c._ensure_monitor = monitors.append
    assert c.tick().state == dfr.TOOL_MISSING
    assert polls == [] and monitors == [False]
    c.set_tool_dir(str(tool))
    assert c.status().state == dfr.NO_GAME and polls and monitors[-1] is True


def test_setup_states_show_while_steamvr_is_closed(tool, tmp_path):
    c, _ = make(tool, steamvr=False, system_ok=False)
    st = c.tick()
    assert st.state == dfr.NEEDS_SYSTEM_FILES and not st.steamvr
    c, _ = make(tmp_path / "missing", steamvr=False)
    assert c.tick().state == dfr.TOOL_MISSING
    c, _ = make(tool, steamvr=False)
    assert c.tick().state == dfr.STEAMVR_OFF
    c, _ = make(tool)
    st = c.tick()
    assert st.state == dfr.NO_GAME and st.steamvr


def test_magic_attach_that_cannot_start_is_not_retried_every_tick(tool):
    calls = []
    c, _ = make(tool)
    c._attach = lambda d, pid: calls.append(pid) and False
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    c.tick()
    assert c.status().state == dfr.ATTACH_FAILED and calls == [100]
    assert c.registry.values["mode"] == dfr.MODE_OFF


def test_steamvr_itself_is_not_a_game(tool):
    c, _ = make(tool)
    scene(c, 50, key="system.vrdashboard", name="Dashboard")
    assert c.status().state == dfr.NO_GAME
    c.set_game("system.vrdashboard", enabled=True)
    assert c.config.settings.gui_dfr_games == {}


def test_junk_from_the_monitor_is_ignored(tool):
    c, _ = make(tool)
    c.on_monitor_message({"type": "scene", "pid": "soon", "key": None})
    assert c.status().state == dfr.NO_GAME


def test_stop_turns_dfr_off_only_if_it_was_on(tool):
    c, _ = make(tool)
    scene(c, 100)
    c.stop()
    assert c.registry.writes == []
    c, _ = make(tool)
    scene(c, 100)
    c.set_game(GAME, enabled=True)
    c.stop()
    assert c.registry.writes[-1] == dfr.MODE_OFF


def test_stop_does_not_wait_for_the_monitor_to_exit(tool):
    # The monitor exits by itself once its socket closes; app exit must not block on it
    c, _ = make(tool)
    waited, closed = [], []
    c._monitor = SimpleNamespace(poll=lambda: None, wait=lambda timeout=None: waited.append(timeout), kill=lambda: None)
    c._monitor_socket = SimpleNamespace(close=lambda: closed.append(True))
    c.stop()
    assert closed == [True]
    assert waited == []
    assert c._monitor is None


def test_settings_model_keeps_per_game_choices():
    s = EyeTrackSettingsConfig(
        gui_dfr_tool_dir="C:\\tools\\pm4a", gui_dfr_games={"steam.app.1": {"enabled": True, "mode": "debug"}}
    )
    again = EyeTrackSettingsConfig(**json.loads(s.model_dump_json()))
    assert again.gui_dfr_games == {"steam.app.1": {"enabled": True, "mode": "debug"}}
    assert EyeTrackSettingsConfig().gui_dfr_games == {} and EyeTrackSettingsConfig().gui_dfr_tool_dir == ""


# ------------------------------------------------------------------ helpers


def test_tool_and_system_file_checks(tool, tmp_path):
    assert dfr.tool_missing_files(str(tool)) == []
    (tool / "MagicAttach_x64.exe").unlink()
    assert dfr.tool_missing_files(str(tool)) == ["MagicAttach_x64.exe"]
    assert dfr.tool_missing_files("") == list(dfr.TOOL_FILES)

    system32 = tmp_path / "System32"
    system32.mkdir()
    assert not dfr.system_files_installed(str(tool), system32) and not dfr.system_files_present(system32)
    for name in dfr.SYSTEM_FILES:
        (system32 / name).write_bytes((tool / name).read_bytes())
    assert dfr.system_files_installed(str(tool), system32)
    (system32 / "VarjoLib.dll").write_bytes(b"older copy")
    assert not dfr.system_files_installed(str(tool), system32) and dfr.system_files_present(system32)


@pytest.mark.skipif(sys.platform != "win32", reason="cmd.exe")
def test_system_files_command_copies_into_a_folder_with_spaces(tmp_path):
    source = tmp_path / "Pimax Magic (copy)"
    source.mkdir()
    for name in dfr.SYSTEM_FILES:
        (source / name).write_bytes(b"new " + name.encode())
    system32 = tmp_path / "System 32"
    system32.mkdir()
    (system32 / "VarjoLib.dll").write_bytes(b"old")
    done = subprocess.run("cmd.exe " + dfr.system_files_command(str(source), system32))
    assert done.returncode == 0 and dfr.system_files_installed(str(source), system32)
    with pytest.raises(ValueError):
        dfr.system_files_command(str(tmp_path / "a&b"), system32)


def test_anti_cheat_detection(tmp_path):
    assert dfr.anti_cheat_reason(GAME, "") == ""
    clean = tmp_path / "Clean" / "game.exe"
    clean.parent.mkdir()
    assert dfr.anti_cheat_reason("k", str(clean)) == ""
    be = tmp_path / "BE" / "Binaries" / "Win64" / "game.exe"
    be.parent.mkdir(parents=True)
    (tmp_path / "BE" / "BattlEye").mkdir()
    assert dfr.anti_cheat_reason("k", str(be)) == "BattlEye"


def test_tracking_is_read_from_the_tools_log(tmp_path):
    log = tmp_path / "PvrEmu.log"
    exe = "C:\\g\\a.exe"
    assert dfr.tracking_from_log(exe, log) == dfr.TRACKING_UNKNOWN  # no log yet
    hello = f"2026-11-14 10:00:00 +0100: Hello World from '{exe}'!\n"
    log.write_text(hello)
    assert dfr.tracking_from_log(exe, log) == dfr.TRACKING_UNKNOWN
    log.write_text(hello + "x: Using eye tracking: VRChat OSC (EyeTrackVR)\nx: Foveation is active\n")
    assert dfr.tracking_from_log(exe, log) == "VRChat OSC (EyeTrackVR)"
    assert dfr.tracking_from_log("C:\\g\\other.exe", log) == dfr.TRACKING_UNKNOWN  # another game's log
    log.write_text(hello + "x: No supported eye tracking device found\n")
    assert dfr.tracking_from_log(exe, log) == dfr.TRACKING_NONE


@pytest.mark.skipif(sys.platform != "win32", reason="Windows module list")
def test_module_list_of_a_real_process():
    assert dfr.process_has_module(os.getpid(), ("kernel32.dll",)) is True
    assert dfr.process_has_module(os.getpid(), ("libmagicd3d1164.dll",)) is False
    assert dfr.process_has_module(0) is None


# ------------------------------------------------------------------ one-step setup


def _release_zip(names=dfr.TOOL_FILES, folder="PimaxMagic4All/"):
    data = io.BytesIO()
    with zipfile.ZipFile(data, "w") as bundle:
        for name in names:
            bundle.writestr(folder + name, b"bin " + name.encode())
        bundle.writestr(folder + "DFR-UI.exe", b"not needed")
        bundle.writestr("../escape.dll", b"zip slip")
    return data.getvalue()


def test_download_checks_the_pinned_checksum_before_unpacking(tmp_path, monkeypatch):
    archive = _release_zip()
    target = tmp_path / "tool"
    with pytest.raises(dfr_setup.SetupError) as error:
        dfr_setup.download_tool(target, fetch=lambda url: archive)
    assert error.value.reason == dfr_setup.BAD_DOWNLOAD and not target.exists()

    monkeypatch.setattr(dfr_setup, "RELEASE_SHA256", hashlib.sha256(archive).hexdigest())
    assert dfr_setup.download_tool(target, fetch=lambda url: archive) == target
    assert sorted(p.name for p in target.iterdir()) == sorted(dfr.TOOL_FILES)  # only what DFR needs
    assert dfr.tool_missing_files(str(target)) == [] and not (tmp_path / "escape.dll").exists()

    def offline(url):
        raise OSError("no network")

    with pytest.raises(dfr_setup.SetupError) as error:
        dfr_setup.download_tool(target, fetch=offline)
    assert error.value.reason == dfr_setup.DOWNLOAD_FAILED


def test_archive_without_the_tool_is_rejected(tmp_path):
    with pytest.raises(dfr_setup.SetupError) as error:
        dfr_setup.extract_tool(_release_zip(names=dfr.TOOL_FILES[:2]), tmp_path / "tool")
    assert error.value.reason == dfr_setup.BAD_DOWNLOAD and not (tmp_path / "tool").exists()
    with pytest.raises(dfr_setup.SetupError):
        dfr_setup.extract_tool(b"not a zip", tmp_path / "tool")


def test_setup_runs_only_the_steps_that_are_missing(tool, tmp_path):
    steps = []
    state = {"installed": False}

    def install(tool_dir, msi, disabled=""):
        assert msi is None  # Quad-Views-Foveated is installed here
        state["installed"] = True
        return True

    def run(c, *, present=False, steamvr=False, download=None):
        return dfr_setup.run(
            c,
            steps.append,
            download=download or (lambda: pytest.fail("must not download")),
            install=install,
            installed=lambda d: state["installed"],
            present=lambda: present,
            steamvr_running=lambda: steamvr,
            quad_views_installed=lambda: True,
            quad_views_disabled=lambda: "",
            download_quad_views=lambda: pytest.fail("must not download"),
            steamvr_installed=lambda: True,
        )

    c, _ = make(tmp_path / "missing", system_ok=False)
    assert run(c, download=lambda: tool) == str(tool) and steps == ["download", "system_files"]
    dfr_setup.finish(c, str(tool))
    assert c.config.settings.gui_dfr_tool_dir == ""  # the incomplete chosen folder no longer hides it

    steps.clear()
    c, _ = make(tool)
    assert run(c) == str(tool) and steps == []  # already set up: nothing to do

    state["installed"] = False
    assert run(c, steamvr=True) == str(tool)  # first install: nothing can have the DLLs loaded
    state["installed"] = False
    with pytest.raises(dfr_setup.SetupError) as error:
        run(c, present=True, steamvr=True)  # replacing copies a running game may hold
    assert error.value.reason == dfr_setup.STEAMVR_RUNNING


def test_setup_installs_quad_views_with_the_system_files_in_one_step(tool, tmp_path):
    calls, steps, warnings = [], [], []
    state = {"system": False, "qv": False}

    def install(tool_dir, msi, disabled=""):
        calls.append((tool_dir, msi))
        state["system"] |= tool_dir is not None
        state["qv"] |= msi is not None
        return True

    def run(c, download_quad_views):
        return dfr_setup.run(
            c,
            steps.append,
            download=lambda: tool,
            install=install,
            installed=lambda d: state["system"],
            present=lambda: False,
            steamvr_running=lambda: False,
            quad_views_installed=lambda: state["qv"],
            quad_views_disabled=lambda: "",
            download_quad_views=download_quad_views,
            steamvr_installed=lambda: True,
            quad_warning=warnings.append,
        )

    msi = tmp_path / "qv.msi"
    c, _ = make(tmp_path / "missing", system_ok=False)
    assert run(c, lambda: msi) == str(tool)
    assert calls == [(str(tool), msi)]  # one elevated step for both
    assert steps == ["download", "download_quad_views", "system_files"]

    # PimaxMagic4All already set up: only Quad-Views-Foveated is installed
    calls.clear()
    state["qv"] = False
    run(c, lambda: msi)
    assert calls == [(None, msi)]

    # A failed Quad-Views-Foveated download doesn't stop PimaxMagic4All's setup
    calls.clear()
    state.update(system=False, qv=False)

    def offline():
        raise OSError("offline")

    assert run(c, offline) == str(tool) and calls == [(str(tool), None)]
    assert warnings == [dfr_setup.DOWNLOAD_FAILED]


@pytest.mark.parametrize(
    "exit_code, reason",
    [
        (None, dfr_setup.ELEVATION_FAILED),
        (-1, dfr_setup.INSTALL_TIMEOUT),
        (1603, dfr_setup.QUAD_INSTALL_FAILED),
        (0, None),
        (3010, None),
    ],
)
def test_quad_views_elevated_setup_status(monkeypatch, tmp_path, exit_code, reason):
    monkeypatch.setattr(dfr, "run_elevated", lambda parameters, timeout_ms: exit_code)
    if reason is None:
        assert dfr_setup.install_elevated(None, tmp_path / "qv.msi")
    else:
        with pytest.raises(dfr_setup.SetupError) as exc:
            dfr_setup.install_elevated(None, tmp_path / "qv.msi")
        assert exc.value.reason == reason


def test_quad_views_detection_and_download(tmp_path, monkeypatch):
    from ovr import quad_views

    manifest = r"C:\Program Files\OpenXR-Quad-Views-Foveated\openxr-api-layer.json"
    on_disk = lambda path: path == manifest  # noqa: E731
    assert quad_views.installed({manifest: 0}, exists=on_disk)
    assert not quad_views.installed({manifest: 1}, exists=on_disk)  # disabled
    assert not quad_views.installed({manifest: 0}, exists=lambda path: False)  # uninstalled, key left behind
    assert not quad_views.installed({r"C:\x\XR_APILAYER_EYETRACKVR_eye_gaze.json": 0}, exists=lambda path: True)

    good = b"msi"
    monkeypatch.setattr(quad_views, "RELEASE_SHA256", hashlib.sha256(good).hexdigest())
    with pytest.raises(ValueError):
        quad_views.download(tmp_path, fetch=lambda url: b"tampered")
    assert not list(tmp_path.iterdir())
    path = quad_views.download(tmp_path, fetch=lambda url: good)
    assert path.read_bytes() == good
    assert quad_views.download(tmp_path, fetch=lambda url: pytest.fail("reuses the file")) == path
    assert r'msiexec.exe /i "C:\a b\q.msi" /qn' in quad_views.install_command(Path(r"C:\a b\q.msi"))
    with pytest.raises(ValueError):
        quad_views.install_command(Path(r"C:\a&b\q.msi"))


@pytest.mark.parametrize("works", (True, False))
def test_setup_switches_a_disabled_quad_views_layer_on(tmp_path, works):
    # The MSI succeeds without enabling a layer that was switched off
    manifest = r"C:\Program Files\OpenXR-Quad-Views-Foveated\openxr-api-layer.json"
    installs, state = [], {"qv": False}

    def install(tool_dir, msi, disabled):
        installs.append((tool_dir, msi, disabled))
        state["qv"] = works
        return True

    c, _ = make(tmp_path / "missing", steamvr_installed=False)

    def run():
        return dfr_setup.run(
            c,
            install=install,
            quad_views_installed=lambda: state["qv"],
            quad_views_disabled=lambda: manifest,
            download_quad_views=lambda: pytest.fail("it is installed already"),
            steamvr_installed=lambda: False,
        )

    if works:
        assert run() == ""
    else:
        with pytest.raises(dfr_setup.SetupError):  # the Windows prompt was declined
            run()
    assert installs == [(None, None, manifest)]


def test_the_elevated_step_enables_only_the_quad_views_layer(monkeypatch):
    from ovr import quad_views

    manifest = r"C:\Program Files\OpenXR-Quad-Views-Foveated\openxr-api-layer.json"
    there = lambda path: True  # noqa: E731
    assert quad_views.disabled_manifest({r"C:\x\other.json": 1, manifest: 1}, exists=there) == manifest
    assert quad_views.disabled_manifest({manifest: 0}, exists=there) == ""
    assert quad_views.disabled_manifest({manifest: 1}, exists=lambda path: False) == ""
    ran = []
    monkeypatch.setattr(dfr, "run_elevated", lambda parameters, timeout_ms: ran.append(parameters) or 0)
    assert dfr_setup.install_elevated(None, None, manifest)
    key = r"HKLM\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit"
    assert ran == [f'/d /s /c "(reg.exe add "{key}" /v "{manifest}" /t REG_DWORD /d 0 /f /reg:64)"']
    with pytest.raises(ValueError):
        quad_views.enable_command(r"C:\a&b\openxr-api-layer.json")


def test_release_builds_leave_out_the_debug_view(tool, monkeypatch):
    import build_info

    assert "debug" in dfr.user_modes()
    monkeypatch.setattr(build_info, "is_release_build", lambda: True)
    assert dfr.user_modes() == ("maximum", "balanced", "minimum")
    c, _ = make(tool)
    c.config.settings.gui_dfr_games = {GAME: {"enabled": True, "mode": "debug"}}
    assert c.game_settings(GAME)["mode"] == dfr.DEFAULT_MODE  # saved by a dev build
    c.set_game(GAME, mode="debug")
    assert c.game_settings(GAME)["mode"] == dfr.DEFAULT_MODE
    assert "debug" not in c.dashboard_state(c.status())["qualities"]


# ------------------------------------------------------------------ monitor protocol


def test_controller_reads_monitor_lines_over_a_socket(tool):
    c, attaches = make(tool)
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen(1)
    port = listener.getsockname()[1]
    fake_process = SimpleNamespace(poll=lambda: None, wait=lambda timeout=None: 0, kill=lambda: None)
    c._monitor = fake_process
    reader = threading.Thread(target=c._read_monitor, args=(fake_process, listener))
    reader.start()

    client = socket.create_connection(("127.0.0.1", port))
    client.sendall((json.dumps({"type": "scene", "pid": 77, "key": GAME, "name": "HL:A", "exe": ""}) + "\n").encode())
    deadline = time.monotonic() + 3
    while c.status().game_key != GAME and time.monotonic() < deadline:
        time.sleep(0.01)
    assert c.status().game_name == "HL:A"
    client.close()  # monitor exited: the game is gone
    reader.join(3)
    assert c.status().state == dfr.NO_GAME


def _fake_openvr(polls_before_quit=3):
    vr = types.ModuleType("openvr")
    vr.VRApplication_Background = 3
    vr.VREvent_Quit = 700
    vr.VRApplicationProperty_Name_String = 2000
    state = {"polls": 0}

    class Event:
        eventType = 0

    class Apps:
        def getCurrentSceneProcessId(self):
            return 4242

        class function_table:  # the raw OpenVR call the monitor uses first
            @staticmethod
            def getApplicationKeyByProcessId(pid, buffer, size):
                buffer.value = b"steam.app.546560"
                return 0

        def getApplicationKeyByProcessId(self, pid):
            raise AssertionError("pyopenvr's wrapper is only the fallback")

        def getApplicationPropertyString(self, key, prop):
            return "Half-Life: Alyx"

    class System:
        def pollNextEvent(self, event):
            state["polls"] += 1
            if state["polls"] > polls_before_quit and event.eventType != vr.VREvent_Quit:
                event.eventType = vr.VREvent_Quit
                return True
            return False

        def acknowledgeQuit_Exiting(self):
            state["acked"] = True

    vr.init = lambda kind: None
    vr.shutdown = lambda: state.__setitem__("shutdown", True)
    vr.VRApplications = Apps
    vr.VRSystem = System
    vr.VREvent_t = Event
    return vr, state


def test_monitor_reports_the_game_then_quits_with_steamvr(monkeypatch):
    vr, state = _fake_openvr()
    monkeypatch.setitem(sys.modules, "openvr", vr)
    monkeypatch.setattr(dfr_monitor, "POLL_S", 0.01)
    monkeypatch.setattr(dfr_monitor, "process_image_path", lambda pid: "C:\\Games\\hlvr.exe")
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen(1)
    result = {}
    t = threading.Thread(target=lambda: result.setdefault("rc", dfr_monitor.run(listener.getsockname()[1])))
    t.start()
    conn, _ = listener.accept()
    lines = [json.loads(line) for line in conn.makefile("r", encoding="utf-8")]
    t.join(3)
    listener.close()
    assert lines[0] == {
        "type": "scene",
        "pid": 4242,
        "key": "steam.app.546560",
        "name": "Half-Life: Alyx",
        "exe": "C:\\Games\\hlvr.exe",
    }
    assert lines[-1] == {"type": "quit"}
    assert result["rc"] == 0 and state.get("acked") and state.get("shutdown")


def test_monitor_exits_when_the_app_closes_the_socket(monkeypatch):
    vr, state = _fake_openvr(polls_before_quit=10**9)
    monkeypatch.setitem(sys.modules, "openvr", vr)
    monkeypatch.setattr(dfr_monitor, "POLL_S", 0.01)
    monkeypatch.setattr(dfr_monitor, "process_image_path", lambda pid: "")
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen(1)
    t = threading.Thread(target=dfr_monitor.run, args=(listener.getsockname()[1],))
    t.start()
    conn, _ = listener.accept()
    conn.makefile("r").readline()
    conn.close()
    t.join(3)
    listener.close()
    assert not t.is_alive() and state.get("shutdown")


# ------------------------------------------------------------------ panel


@pytest.mark.parametrize(
    "state",
    [
        dfr.UNSUPPORTED,
        dfr.STEAMVR_OFF,
        dfr.NO_GAME,
        dfr.TOOL_MISSING,
        dfr.NEEDS_SYSTEM_FILES,
        dfr.DFR_UI_RUNNING,
        dfr.BLOCKED,
        dfr.OFF,
        dfr.GAZE_OFF,
        dfr.ATTACHING,
        dfr.ATTACHED,
        dfr.IDLE,
        dfr.ATTACH_FAILED,
        dfr.NATIVE,
        dfr.OPENXR,
        dfr.NEEDS_QUAD_VIEWS,
        dfr.RENDERER,
        dfr.DISABLED,
        *dfr.XR_STATES,
    ],
)
def test_panel_shows_every_state(state, monkeypatch, tk_root):  # noqa: F811
    from settings import dfr_panel

    # The real strings: a state without one raises KeyError instead of showing its key
    with open(LANG_EN, "rb") as file:
        tables = tomllib.load(file)
    strings = tables["dfr"]

    def tr(key, **fmt):
        table, name = key.split(".")
        return tables[table][name].format(**fmt)

    monkeypatch.setattr(dfr_panel, "tr", tr)
    for reason in ("DOWNLOAD_FAILED", "BAD_DOWNLOAD", "WRITE_FAILED", "STEAMVR_RUNNING", "SYSTEM_FILES_FAILED"):
        assert "setup_" + getattr(dfr_setup, reason) in strings

    status = dfr.Status(state, game_key="steam.app.1", game_name="Game", enabled=True, mode="minimum", detail="EAC")
    controller = types.SimpleNamespace(status=lambda: status, tool_dir=lambda: "")
    config = types.SimpleNamespace(settings=types.SimpleNamespace(gui_foveation_gaze=False))
    panel = dfr_panel.DfrPanel(controller, config)
    panel.build(tk_root)
    panel._refresh()
    assert panel.enabled_var.get() is True
    assert panel.status_label.cget("text").strip()
    # Settings that don't apply are hidden, not greyed out
    in_setup = state in dfr.SETUP_STATES
    usable = not in_setup and state not in dfr.NO_SWITCH_STATES
    assert (panel.switch_row.winfo_manager() == "pack") is usable
    assert (panel.quality_row.winfo_manager() == "pack") is usable
    assert (panel.method_row.winfo_manager() == "pack") is (not in_setup and state != dfr.BLOCKED)
    assert (panel.game_label.winfo_manager() == "pack") is not in_setup
    can_set_up = state in dfr.SET_UP_STATES
    assert (panel.setup_btn.winfo_manager() == "pack") is can_set_up
    assert (panel.retry_btn.winfo_manager() == "pack") is (state == dfr.ATTACH_FAILED)
    assert (panel.gaze_btn.winfo_manager() == "pack") is (state == dfr.GAZE_OFF)
    status.quad_views = False  # Quad-Views-Foveated alone is missing: Set up
    panel._refresh()
    assert panel.setup_btn.winfo_manager() == "pack"
    status.quad_views = True
    for tracking in (dfr.TRACKING_NONE, "VRChat OSC (EyeTrackVR)"):
        status.tracking = tracking
        panel._refresh()
        assert panel.status_label.cget("text").strip()


# ------------------------------------------------------------------ OpenXR games (layer reports)


@pytest.mark.parametrize(
    "report, quad_views, expected",
    [
        (dict(qvf=True, qvf_gaze_reads=50, gaze_ago_ms=100), True, dfr.XR_QUAD_VIEWS),
        (dict(qvf=True, qvf_gaze_reads=50, gaze_ago_ms=60_000), True, dfr.XR_QUAD_VIEWS_NO_GAZE),
        (dict(app_gaze_reads=9, gaze_ago_ms=100), True, dfr.XR_GAME_GAZE),
        (dict(gaze_source="runtime"), True, dfr.XR_RUNTIME_GAZE),
        # Told "no eye gaze" at start while gaze is on now: a quad views game must restart...
        (dict(app="DCS World", eye_gaze_enabled=True, supports_reported=False), True, dfr.XR_RESTART),
        # ...but any Direct3D 11 game has eye gaze enabled under QVF: no restart advice for those
        (dict(eye_gaze_enabled=True, supports_reported=False), True, dfr.XR_NO_EYE_TRACKING),
        (dict(app="DCS World"), False, dfr.NEEDS_QUAD_VIEWS),
        (dict(gaze_source="none"), True, dfr.XR_NO_EYE_TRACKING),
    ],
)
def test_openxr_game_on_another_runtime(tool, report, quad_views, expected):
    # No SteamVR game in front (VDXR, WMR...): the layer's report is all there is
    c, attaches = make(tool, steamvr=False, quad_views=quad_views)
    c.xr = [xr_app(**report)]
    st = c.tick()
    assert (st.state, st.xr_only, st.runtime) == (expected, True, "VirtualDesktopXR")
    assert st.game_name == c.xr[0].app and attaches == [] and c.registry.values == {}


def test_openxr_game_shows_before_pimaxmagic4all_is_set_up(tmp_path):
    # Someone on VDXR who never set up injection still sees their OpenXR game
    c, _ = make(tmp_path / "missing", steamvr=False)
    assert c.tick().state == dfr.TOOL_MISSING
    c.xr = [xr_app(qvf=True, qvf_gaze_reads=5, gaze_ago_ms=100)]
    st = c.tick()
    assert st.state == dfr.XR_QUAD_VIEWS and st.setup_needed  # Set up stays reachable


def test_steamvr_openxr_game_is_never_injected_and_shows_its_report(tool):
    # The module check would say "inject" (Direct3D 11 + openvr_api.dll); the layer is proof of OpenXR
    c, attaches = make(tool)
    c.set_game(GAME, enabled=True)
    c.xr = [xr_app(pid=100, runtime="SteamVR/OpenXR", app_gaze_reads=3, gaze_ago_ms=100)]
    scene(c, 100)
    st = c.tick()
    assert (st.method, st.state, st.runtime, st.xr_only) == (
        dfr.METHOD_OPENXR,
        dfr.XR_GAME_GAZE,
        "SteamVR/OpenXR",
        False,
    )
    assert attaches == []


def test_reports_of_other_processes_dont_change_the_steamvr_game(tool):
    c, attaches = make(tool)
    c.set_game(GAME, enabled=True)
    c.xr = [xr_app(pid=999)]
    scene(c, 100)
    assert c.tick().state == dfr.ATTACHED and attaches == [100]


def test_auto_enable_turns_on_new_games_only(tool, tmp_path):
    c, attaches = make(tool)
    c.config.settings.gui_dfr_auto_enable = True
    (tmp_path / "Some Game").mkdir()
    scene(c, 100, exe=str(tmp_path / "Some Game" / "game.exe"))  # a folder with no anti-cheat in it
    assert c.tick().state == dfr.ATTACHED and attaches == [100]
    # A choice saved for a game always wins over the automatic one
    c.set_game(GAME, enabled=False)
    assert c.tick().state == dfr.OFF


@pytest.mark.parametrize("folder", [None, "missing"])
def test_auto_enable_never_attaches_where_anti_cheat_could_not_be_checked(tool, tmp_path, folder):
    # Unknown executable, or a folder that can't be listed: anti-cheat was never looked for
    c, attaches = make(tool)
    c.config.settings.gui_dfr_auto_enable = True
    scene(c, 100, exe=str(tmp_path / folder / "game.exe") if folder else "")
    st = c.tick()
    assert (st.state, st.enabled) == (dfr.OFF, False) and attaches == []
    c.set_game(GAME, enabled=True)  # the user's own switch still works, as before
    assert c.tick().state == dfr.ATTACHED and attaches == [100]


def test_quad_views_settings_ask_only_before_replacing_the_users_own(tmp_path):
    from ovr import quad_views

    path = tmp_path / "Quad-Views-Foveated" / "settings.cfg"
    asked = []

    def ask(answer):
        return lambda: asked.append(answer) or answer

    assert quad_views.apply_settings(ask(True), path) and asked == []  # none yet: just written
    assert path.read_text(encoding="utf-8") == quad_views.SETTINGS
    assert quad_views.apply_settings(ask(True), path) and asked == []  # ours: updated freely
    path.write_text("peripheral_multiplier=0.3\n", encoding="utf-8")  # the user's own
    assert not quad_views.apply_settings(ask(False), path) and asked == [False]
    assert path.read_text(encoding="utf-8") == "peripheral_multiplier=0.3\n"
    assert quad_views.apply_settings(ask(True), path) and path.read_text(encoding="utf-8") == quad_views.SETTINGS


# ------------------------------------------------------------------ without SteamVR, Linux, Steam Frame


def test_without_steamvr_only_openxr_games_count(tmp_path):
    # A PC that never ran SteamVR: no OpenVR games, so PimaxMagic4All is not asked for, nothing is polled
    c, attaches = make(tmp_path / "missing", steamvr_installed=False, quad_views=False)
    c._steamvr_running = lambda: pytest.fail("no SteamVR to look for")
    st = c.tick()
    assert (st.state, st.injection, st.quad_views) == (dfr.NO_GAME, False, False)  # Set up adds Quad-Views-Foveated
    c.quad_views = True
    assert c.tick().state == dfr.NO_GAME
    c.xr = [xr_app(qvf=True, qvf_gaze_reads=5, gaze_ago_ms=100)]
    st = c.tick()
    assert (st.state, st.setup_needed, st.injection) == (dfr.XR_QUAD_VIEWS, False, False)
    assert attaches == [] and c.registry.values == {}
    # SteamVR installed later: PimaxMagic4All's setup is offered again
    c.steamvr_installed, c.xr = True, []
    c._steamvr_running = lambda: False
    assert c.tick().state == dfr.TOOL_MISSING


def test_idle_does_not_ask_for_steamvr_while_another_runtime_is_active(tool):
    c, _ = make(tool, steamvr=False, other_runtime=True)
    assert c.tick().state == dfr.NO_GAME  # "Start a game", not "Start SteamVR"
    c.other_runtime = False
    assert c.tick().state == dfr.STEAMVR_OFF


@pytest.mark.parametrize(
    "report, driver, gaze, expected",
    [
        # SteamVR's eye tracking is EyeTrackVR's while its driver is registered there...
        (dict(), True, True, dfr.XR_DRIVER_GAZE),
        (dict(), False, True, dfr.XR_RUNTIME_GAZE),  # ...else it is the headset's own
        # The layer can't count reads it passes through: Quad-Views-Foveated having set up is the sign
        (dict(qvf=True), True, True, dfr.XR_QUAD_VIEWS),
        (dict(qvf=True), True, False, dfr.XR_QUAD_VIEWS_NO_GAZE),
        (dict(qvf=True), False, False, dfr.XR_QUAD_VIEWS),
        (dict(runtime="VirtualDesktopXR"), True, True, dfr.XR_RUNTIME_GAZE),  # a Quest Pro on VDXR
    ],
)
def test_openxr_game_on_steamvr_reads_gaze_through_the_driver(tool, report, driver, gaze, expected):
    c, _ = make(tool, gaze=gaze)
    c.driver = driver
    c.xr = [xr_app(pid=100, **{"runtime": "SteamVR/OpenXR", "gaze_source": "runtime", **report})]
    scene(c, 100)
    assert c.tick().state == expected


@pytest.mark.parametrize("dashboard", [False, True])
def test_linux_shows_openxr_games_and_never_asks_for_steamvr(tool, monkeypatch, dashboard):
    c, attaches = make(tool, steamvr=dashboard)
    c.config.settings.gui_vr_dashboard = dashboard
    c.registry = None
    monkeypatch.setattr(dfr.sys, "platform", "linux")
    st = c.tick()
    assert (st.state, st.injection, st.steamvr) == (dfr.NO_GAME, False, dashboard)  # Monado, WiVRn or SteamVR
    c.xr = [xr_app(runtime="Monado", graphics="vulkan", app_gaze_reads=4, gaze_ago_ms=100)]
    st = c.tick()
    assert (st.state, st.xr_only, st.quad_views, st.injection) == (dfr.XR_GAME_GAZE, True, True, False)
    assert attaches == []


def test_steam_frame_has_no_foveated_rendering(tool, monkeypatch):
    c, _ = make(tool)
    c.registry = None
    c.supported = False  # ovr/foveation_support.py
    monkeypatch.setattr(dfr.sys, "platform", "linux")
    c.xr = [xr_app()]  # even a report would not be shown
    st = c.tick()
    assert (st.state, st.injection) == (dfr.UNSUPPORTED, False)
    assert c.dashboard_state(st)["dfr_supported"] is False


def test_setup_without_steamvr_installs_quad_views_only(tmp_path):
    steps, installs = [], []
    state = {"qv": False, "works": True}

    def install(tool_dir, msi, disabled=""):
        installs.append((tool_dir, msi))
        state["qv"] = state["works"]
        return True

    def run(c, download_quad_views=lambda: tmp_path / "qvf.msi"):
        return dfr_setup.run(
            c,
            steps.append,
            download=lambda: pytest.fail("PimaxMagic4All has no games to work in"),
            install=install,
            installed=lambda d: pytest.fail("no system files to check"),
            present=lambda: False,
            steamvr_running=lambda: False,
            quad_views_installed=lambda: state["qv"],
            quad_views_disabled=lambda: "",
            download_quad_views=download_quad_views,
            steamvr_installed=lambda: False,
        )

    c, _ = make(tmp_path / "missing", steamvr_installed=False)
    c.config.settings.gui_dfr_tool_dir = "C:\\chosen"
    assert run(c) == "" and steps == ["download_quad_views", "system_files"]
    assert installs == [(None, tmp_path / "qvf.msi")]
    dfr_setup.finish(c, "")
    assert c.config.settings.gui_dfr_tool_dir == "C:\\chosen"  # nothing was set up to replace it
    steps.clear()
    assert run(c, lambda: pytest.fail("already installed")) == "" and steps == []

    # Alone, its failure is the setup's failure
    state.update(qv=False, works=False)
    with pytest.raises(dfr_setup.SetupError) as error:
        run(c)
    assert error.value.reason == dfr_setup.QUAD_LAYER_FAILED  # installer finished but layer is absent

    def offline():
        raise OSError("offline")

    with pytest.raises(dfr_setup.SetupError) as error:
        run(c, offline)
    assert error.value.reason == dfr_setup.DOWNLOAD_FAILED

    def tampered():
        raise ValueError("checksum")

    with pytest.raises(dfr_setup.SetupError) as error:
        run(c, tampered)
    assert error.value.reason == dfr_setup.BAD_DOWNLOAD


def test_panel_hides_the_automatic_switch_without_pimaxmagic4all(monkeypatch, tk_root):  # noqa: F811
    from settings import dfr_panel

    monkeypatch.setattr(dfr_panel.sys, "platform", "win32")
    status = dfr.Status(dfr.NO_GAME, quad_views=False, injection=False)
    controller = types.SimpleNamespace(status=lambda: status, tool_dir=lambda: "")
    config = types.SimpleNamespace(settings=types.SimpleNamespace(gui_foveation_gaze=True))
    panel = dfr_panel.DfrPanel(controller, config)
    panel.build(tk_root)
    panel._refresh()
    assert panel.auto_cb.winfo_manager() != "pack"
    assert panel.setup_btn.winfo_manager() == "pack"  # Quad-Views-Foveated is still worth adding
    assert dfr_panel.tr("dfr.quad_views_missing") in panel.status_label.cget("text")
    status.injection = True
    panel._refresh()
    assert panel.auto_cb.winfo_manager() == "pack"


def test_idle_panel_on_linux_says_what_follows_the_eyes(monkeypatch, tk_root):  # noqa: F811
    from settings import dfr_panel

    monkeypatch.setattr(dfr_panel.sys, "platform", "linux")
    status = dfr.Status(dfr.NO_GAME, injection=False)
    controller = types.SimpleNamespace(status=lambda: status, tool_dir=lambda: "")
    config = types.SimpleNamespace(settings=types.SimpleNamespace(gui_foveation_gaze=True))
    panel = dfr_panel.DfrPanel(controller, config)
    panel.build(tk_root)
    panel._refresh()
    text = panel.status_label.cget("text")
    assert dfr_panel.tr("wizard.foveation_linux_hint") in text and dfr_panel.tr("dfr.state_no_game") in text
    assert panel.setup_btn.winfo_manager() != "pack" and panel.auto_cb.winfo_manager() != "pack"
