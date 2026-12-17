# Project Babble's mouth tracking: read from the Babble app and sent by pyVRCFT next to the eyes

import contextlib
import math
import socket
import time

import pytest

from config import EyeTrackSettingsConfig
from osc import babble_input
from osc.babble_input import BLOCKED, NEUTRAL, OFF, RECEIVING, WAITING, BabbleInput, read_shapes
from pyvrcft import client as pyclient
from pyvrcft import osc as pyosc
from pyvrcft.expressions import FACE_V1_KEYS, UNIFIED_EXPRESSIONS, is_eye_param
from tests.osc_helpers import (
    LOCALHOST,
    avatar_tree,
    drain,
    eye_msg,
    fast_server_shutdown,
    free_udp_port,
    running_manager,
    set_output_mode,
    udp_listener,
    vrchat_oscquery,
    wait_for,
)

PARAMS = {
    "v2/JawOpen": "f",
    "v2/EyeLidLeft": "f",
    "v2/EyeLeftX": "f",
    "EyeTrackingActive": "T",
    "ExpressionTrackingActive": "T",
}
MOUTH = {"/avatar/parameters/v2/JawOpen", "/avatar/parameters/ExpressionTrackingActive"}


def send_babble(port, **shapes):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        for name, value in shapes.items():
            sock.sendto(pyosc.encode_message(f"/{name}", (float(value),)), (LOCALHOST, port))


def test_shapes_are_mouth_shapes():
    assert len(babble_input._SHAPES) == 45  # everything either Babble app sends
    assert set(NEUTRAL) <= set(UNIFIED_EXPRESSIONS)
    assert not [shape for shape in NEUTRAL if is_eye_param(f"v2/{shape}")]


@pytest.mark.parametrize(
    "address, args, shapes",
    [
        ("/jawOpen", (0.5,), {"JawOpen": 0.5}),
        ("/my/prefix/tongueOut", (0.5,), {"TongueOut": 0.5}),
        ("/mouthShrugUpper", (0.5,), {"MouthRaiserUpper": 0.5}),
        ("/mouthLeft", (0.5,), {"MouthUpperLeft": 0.5, "MouthLowerLeft": 0.5}),
        ("/jawOpen", (1.5,), {"JawOpen": 1.0}),
        ("/jawOpen", (-0.5,), {"JawOpen": 0.0}),
        ("/jawOpen", (math.nan,), {}),
        ("/jawOpen", ("open",), {}),
        ("/jawOpen", (), {}),
        ("/LeftEyeX", (0.5,), {}),  # EyeTrackVR does the eyes
    ],
)
def test_read_shapes(address, args, shapes):
    assert read_shapes(pyosc.encode_message(address, args)) == shapes


def test_read_shapes_ignores_garbage():
    assert read_shapes(b"not osc") == {}


@contextlib.contextmanager
def running_input(port):
    calls = []
    babble = BabbleInput(port, lambda shapes, active: calls.append((dict(shapes), active)))
    babble.start()
    try:
        yield babble, calls
    finally:
        babble.stop()


def test_silence_and_stop_reset_the_mouth(monkeypatch):
    monkeypatch.setattr(babble_input, "POLL_S", 0.02)
    monkeypatch.setattr(babble_input, "SILENCE_S", 0.2)
    port = free_udp_port()
    assert babble_input.status() == OFF
    with running_input(port) as (babble, calls):
        assert babble_input.status() == WAITING
        send_babble(port, jawOpen=0.5)
        assert wait_for(lambda: calls)
        assert calls[0] == ({"JawOpen": 0.5}, True)
        assert babble.state == RECEIVING
        while len(calls) < 2:  # its eyes keep coming: still no mouth
            send_babble(port, LeftEyeX=0.5)
            time.sleep(0.01)
        assert calls[1:] == [(NEUTRAL, False)]
        assert babble.state == WAITING
        send_babble(port, jawOpen=0.5)
        assert wait_for(lambda: babble.state == RECEIVING)
    assert calls[-1] == (NEUTRAL, False)
    assert babble_input.status() == OFF
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind((LOCALHOST, port))  # free again


def test_port_in_use_is_tried_again(monkeypatch):
    monkeypatch.setattr(babble_input, "RETRY_S", 0.05)
    with udp_listener() as vrcft:
        port = vrcft.getsockname()[1]
        with running_input(port) as (babble, calls):
            assert wait_for(lambda: babble.state == BLOCKED)
            vrcft.close()
            assert wait_for(lambda: babble.state == WAITING)
            send_babble(port, jawOpen=0.5)
            assert wait_for(lambda: calls)


@pytest.fixture
def babble_avatar(main_config, monkeypatch):
    # An avatar with eye and mouth params and native face tracking, EyeTrackVR with Babble on: (config, VRChat's socket)
    fast_server_shutdown(monkeypatch)
    monkeypatch.setattr(pyclient, "load_avatar_config", lambda avatar_id: None)
    s = main_config.settings
    set_output_mode(s, "pyvrcft")
    s.gui_ROSC = False
    s.gui_babble = True
    s.gui_babble_port = free_udp_port()
    with vrchat_oscquery(avatar_tree("avtr_face", PARAMS, full_face=True)) as server, udp_listener(0.05) as sock:
        found = (LOCALHOST, server.server_address[1])
        monkeypatch.setattr(pyclient.mdns, "discover_vrchat_oscquery", lambda timeout=3.0, **_: found)
        s.gui_osc_port = sock.getsockname()[1]
        yield main_config, sock


def test_babble_mouth_reaches_the_avatar_with_the_eyes(babble_avatar):
    config, sock = babble_avatar
    with running_manager(config, mock_udp=False) as (manager, msg_queue):
        client = manager.osc_sender.pyvrcft_sender.client
        assert wait_for(lambda: (avatar := client.avatar) is not None and avatar.id == "avtr_face")
        assert drain(sock) == []  # nothing to send yet, so nothing is claimed

        send_babble(config.settings.gui_babble_port, jawOpen=0.5)
        sent = dict(drain(sock))
        assert set(sent) == {*MOUTH, "/tracking/face/v1"}  # no eye params: they may be another app's
        assert sent["/avatar/parameters/v2/JawOpen"] == [0.5]
        assert sent["/avatar/parameters/ExpressionTrackingActive"] == [True]

        msg_queue.put(eye_msg(0, x=0.25, blink=0.75))
        msg_queue.put(eye_msg(1, x=0.25, blink=0.75))
        sent = dict(drain(sock))
        assert sent["/avatar/parameters/EyeTrackingActive"] == [True]
        assert sent["/avatar/parameters/v2/EyeLeftX"] == [0.25]
        face = dict(zip(FACE_V1_KEYS, sent["/tracking/face/v1"][0]))
        assert face["JawOpen"] and face["EyeLookOutRight"]  # one packet with both

        config.settings.gui_babble = False
        manager.update({"gui_babble": False})
        assert dict(drain(sock))["/avatar/parameters/v2/JawOpen"] == [0.0]


@pytest.mark.parametrize("mode", ["v2", "native"])
def test_babble_needs_the_pyvrcft_output(main_config, mode):
    set_output_mode(main_config.settings, mode)
    main_config.settings.gui_babble = True
    with running_manager(main_config):
        assert babble_input.status() == OFF


@pytest.mark.parametrize(
    "changes, babble, vrcft, offered",
    [
        ({}, True, False, True),
        ({}, False, False, False),
        ({}, True, True, False),  # VRCFaceTracking sends the mouth
        ({"gui_babble": True}, True, False, False),
        ({"gui_babble_offer": False}, True, False, False),  # answered No
        ({"gui_pyvrcft": False}, True, False, False),
    ],
)
def test_offered_only_when_nothing_sends_the_mouth(monkeypatch, changes, babble, vrcft, offered):
    monkeypatch.setattr(babble_input.vrcft_app, "process_running", lambda name: babble and name == "Babble_App")
    monkeypatch.setattr(babble_input.vrcft_app, "running", lambda: vrcft)
    assert babble_input.should_offer(EyeTrackSettingsConfig(**changes)) is offered
