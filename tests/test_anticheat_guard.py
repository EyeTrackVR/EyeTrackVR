# The OpenXR layer is taken out while an Easy Anti-Cheat game starts or runs, and put back after

from unittest import mock

import pytest

from ovr import anticheat_guard as guard
from ovr import gaze_selftest as st


@pytest.fixture
def world(monkeypatch):
    # A Windows PC whose processes and clock the test sets; calls is what the layer was told
    state = {"eac": False, "now": 1000.0}
    calls = []
    monkeypatch.setattr(guard, "supported", lambda: True)
    monkeypatch.setattr(guard, "eac_running", lambda: state["eac"])
    monkeypatch.setattr(guard.time, "monotonic", lambda: state["now"])
    monkeypatch.setattr(guard.threading, "Thread", mock.Mock())  # the tests poll by hand
    with mock.patch("ovr.openxr_layer_registration.sync_quietly", side_effect=calls.append):
        yield state, calls


@pytest.mark.parametrize(
    "name, hit",
    [
        ("start_protected_game.exe", True),
        ("EasyAntiCheat.exe", True),
        ("EasyAntiCheat_EOS.exe", True),
        ("EasyAntiCheat_EOS_Setup.exe", True),
        ("EAC_Launcher.exe", True),
        ("vrserver.exe", False),
        ("eyetrackvr.exe", False),
    ],
)
def test_easy_anti_cheat_process_names(name, hit):
    assert guard.is_eac(name) is hit


def test_layer_goes_while_easy_anti_cheat_runs_and_comes_back(world):
    state, calls = world
    g = guard.LayerGuard()
    g.set_wanted(True)
    g.poll()
    assert calls == [True]

    state["eac"] = True
    g.poll()
    g.poll()
    assert calls == [True, False] and g.blocked

    # The launcher gone and the service not up yet: still off
    state["eac"] = False
    state["now"] += guard.RELEASE_S - 1
    g.poll()
    assert calls == [True, False]

    state["now"] += 2
    g.poll()
    assert calls == [True, False, True] and not g.blocked


def test_layer_is_not_installed_into_a_running_easy_anti_cheat_game(world):
    state, calls = world
    state["eac"] = True
    g = guard.LayerGuard()
    g.set_wanted(True)
    assert calls == [False]


def test_setting_off_stays_off(world):
    state, calls = world
    g = guard.LayerGuard()
    g.set_wanted(False)
    state["eac"] = True
    g.poll()
    state["eac"] = False
    state["now"] += 60
    g.poll()
    g.close()
    assert calls == [False]


def test_layer_is_removed_when_the_app_closes(world):
    state, calls = world
    g = guard.LayerGuard()
    g.set_wanted(True)
    g.close()
    assert calls == [True, False]


def test_other_systems_keep_the_layer_and_start_no_watcher(monkeypatch, world):
    state, calls = world
    monkeypatch.setattr(guard, "supported", lambda: False)
    g = guard.LayerGuard()
    g.set_wanted(True)
    g.close()
    assert calls == [True]
    guard.threading.Thread.assert_not_called()


def test_self_test_explains_a_layer_that_is_off_for_easy_anti_cheat(tmp_path):
    p = st.Probes(layer_state=lambda: st.LayerState(tmp_path, True, False), eac_running=lambda: True)
    check = st.check_layer(p)
    assert check.status == st.SKIP and "Easy Anti-Cheat" in check.message
    p.eac_running = lambda: False
    assert st.check_layer(p).status != st.SKIP


@pytest.mark.skipif(not guard.supported(), reason="Windows process list")
def test_the_real_process_list_is_readable():
    names = [name.lower() for name in guard.process_names()]
    assert any(name.startswith("python") for name in names)
