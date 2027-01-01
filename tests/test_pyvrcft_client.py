# The embedded pyVRCFT client: which values reach which avatar address, the event-driven send loop

import logging
import socket
import struct
import threading
import time
from unittest import mock

import pytest

from osc.osc import FULL_FACE_ADDRESS
from pyvrcft import UnifiedTrackingData, VRCFTClient
from pyvrcft import client as pyclient
from pyvrcft import expressions as pyexpressions
from pyvrcft import osc as pyosc
from pyvrcft.avatar import AvatarInfo, AvatarParameter
from tests.osc_helpers import (
    collect_stray_garbage,
    LOCALHOST,
    avatar_tree,
    drain,
    free_udp_port,
    receive_until,
    udp_listener,
    vrchat_oscquery,
    wait_for,
    wire,
)

FACE = "/tracking/face/v1"
FT = "/avatar/parameters/FT/v2/"
CLOSED = "/tracking/eye/EyesClosedAmount"
PITCH_YAW = "/tracking/eye/LeftRightPitchYaw"
V1 = "/avatar/parameters/"


@pytest.fixture(autouse=True, scope="module")
def _main_thread_gc():
    collect_stray_garbage()


def _frame(jaw=1.0):
    data = UnifiedTrackingData()
    data.shapes["JawOpen"] = jaw
    return data


def _avatar(avatar_id="avtr_test", **types):
    params = [AvatarParameter(name=n, address=FT + n, type=t) for n, t in types.items()]
    return AvatarInfo(id=avatar_id, name="test", parameters=params)


@pytest.fixture
def avatars(monkeypatch):
    # avatar id -> AvatarInfo the disk lookup returns (unknown ids: an empty config)
    known = {}
    monkeypatch.setattr(pyclient, "load_avatar_config", lambda avatar_id: known.get(avatar_id, AvatarInfo(avatar_id)))
    return known


@pytest.fixture
def client(avatars):
    # A client that is not started: no sockets; ticks are driven with wire()
    return VRCFTClient(use_oscquery=False)


# ------------------------------------------------------------ what is sent


def test_held_values_move_to_the_avatars_addresses(client, avatars):
    client.set("JawOpen", 0.4)
    client.set("MouthClosed", 0.1)
    client.set("NotAVrcftParam", 0.1)
    default = {"v2/JawOpen": [pytest.approx(0.4)], "v2/MouthClosed": [pytest.approx(0.1)]}
    # No avatar yet: known params go to both default addresses, others wait
    assert wire(client) == {p + k: v for p in (V1, V1 + "FT/") for k, v in default.items()}
    avatars["avtr_jaw"] = _avatar("avtr_jaw", JawOpen=float)
    changes = []
    client.on_avatar_change = changes.append
    client._dispatch("/avatar/change", ["avtr_jaw"])
    assert [a.id for a in changes] == ["avtr_jaw"]
    assert wire(client) == {FT + "JawOpen": [pytest.approx(0.4)]}  # held value re-resolved and sent
    assert wire(client) == {}  # send-on-change


def test_force_relevant_sends_everything_to_default_addresses(client):
    client.set("JawOpen", 0.25)
    client.set_bool("EyeTrackingActive", True)
    client._dispatch("/vrcft/settings/forceRelevant", [True])
    assert wire(client) == {
        "/avatar/parameters/v2/JawOpen": [0.25],
        "/avatar/parameters/EyeTrackingActive": [True],
    }


def test_status_bools_are_sent_raw_to_matching_bool_params(client, avatars):
    # Status bools are not v2 params: VRCFT avatars declare them outside "v2/"
    avatars["avtr_b"] = AvatarInfo(
        "avtr_b",
        parameters=[
            AvatarParameter("EyeTrackingActive", "/avatar/parameters/FT/EyeTrackingActive", bool),
            AvatarParameter("LipTrackingActive", "/avatar/parameters/FT/LipTrackingActive", float),
        ],
    )
    client._dispatch("/avatar/change", ["avtr_b"])
    data = UnifiedTrackingData()
    data.eye_tracking_active = True
    data.expression_tracking_active = False
    client.update_tracking(data)
    sent = wire(client)
    assert sent["/avatar/parameters/FT/EyeTrackingActive"] == [True]
    assert "/avatar/parameters/FT/LipTrackingActive" not in sent  # a float param is not a status bool


def test_avatar_eye_params_switch_off_the_matching_native_endpoints(client, avatars):
    avatars["avtr_lids"] = _avatar("avtr_lids", EyeLidLeft=float, JawOpen=float)
    client._dispatch("/avatar/change", ["avtr_plain"])
    client.update_tracking(_frame())
    first = wire(client)
    assert {"/tracking/eye/EyesClosedAmount", "/tracking/eye/LeftRightPitchYaw"} <= set(first)
    client._dispatch("/avatar/change", ["avtr_lids"])
    frame = _frame()
    frame.eye.left.openness = 0.5
    frame.eye.left.gaze = (0.3, 0.0)
    client.update_tracking(frame)
    sent = wire(client)
    assert "/tracking/eye/EyesClosedAmount" not in sent  # the avatar animates its own lids
    assert "/tracking/eye/LeftRightPitchYaw" in sent  # but has no FT gaze params
    assert sent[FT + "EyeLidLeft"] == [pytest.approx(0.375)]


def test_legacy_v1_avatar_gets_v1_eye_params(client, avatars):
    legacy = [AvatarParameter("LeftEyeLidExpandedSqueeze", "/avatar/parameters/LeftEyeLidExpandedSqueeze", float)]
    avatars["avtr_v1"] = AvatarInfo("avtr_v1", parameters=legacy)
    client._dispatch("/avatar/change", ["avtr_v1"])
    client.update_tracking(UnifiedTrackingData())  # open eyes, no widen
    assert wire(client)["/avatar/parameters/LeftEyeLidExpandedSqueeze"] == [pytest.approx(0.8)]


def test_non_finite_values_are_never_stored_or_sent(client, avatars):
    # A NaN/inf set keeps the last good value
    client.set("JawOpen", 0.4)
    client.set("JawOpen", float("nan"))
    client.set("EyeLeftX", float("inf"))
    client.send_direct(CLOSED, 0.2)
    client.send_direct(CLOSED, float("nan"))
    assert client._direct[CLOSED].pending == 0.2
    avatars["avtr_late"] = _avatar("avtr_late", JawOpen=float, EyeLeftX=float)
    client._dispatch("/avatar/change", ["avtr_late"])
    assert wire(client) == {FT + "JawOpen": [pytest.approx(0.4)], CLOSED: [pytest.approx(0.2)]}
    client.send_direct(CLOSED, float("inf"))
    assert wire(client) == {}  # the avatar holds the last good values
    client.send_direct(CLOSED, 0.3)
    assert wire(client) == {CLOSED: [pytest.approx(0.3)]}


def test_tracking_pipeline_runs_once_per_tick_on_the_latest_frame(avatars, monkeypatch):
    face_calls = []
    real_face = pyexpressions.compute_face_v1
    monkeypatch.setattr(pyexpressions, "compute_face_v1", lambda *a: face_calls.append(1) or real_face(*a))
    outputs_calls = []
    real_outputs = pyclient.compute_outputs
    monkeypatch.setattr(pyclient, "compute_outputs", lambda *a, **k: outputs_calls.append(1) or real_outputs(*a, **k))

    client = VRCFTClient(use_oscquery=False, native_face=False, force_relevant=True)
    client._dispatch(FULL_FACE_ADDRESS, [True])  # avatar takes face/v1, but the option is off
    for jaw in (0.25, 0.75, 1.0, 0.5):  # several eye/brow messages within one tick
        client.update_tracking(_frame(jaw))
    sent = wire(client)

    assert sent["/avatar/parameters/v2/JawOpen"] == [0.5]
    assert len(outputs_calls) == 1
    assert face_calls == []
    assert FACE not in sent


# ------------------------------------------------------- /tracking/face/v1 gate


def test_face_payload_off_until_avatar_reports_full_face(client):
    client.update_tracking(_frame())
    assert FACE not in wire(client)

    client._dispatch(FULL_FACE_ADDRESS, [True])
    client.update_tracking(_frame())
    (payload,) = wire(client)[FACE]
    assert payload[36] == 255  # JawOpen
    # Send-on-change: an identical frame is not resent
    client.update_tracking(_frame())
    assert FACE not in wire(client)


def test_eye_endpoints_still_sent_alongside_face(client):
    client._dispatch(FULL_FACE_ADDRESS, [True])
    client.update_tracking(_frame())
    assert {FACE, "/tracking/eye/LeftRightPitchYaw", CLOSED} <= set(wire(client))


def test_avatar_change_closes_gate_and_false_stays_closed(client):
    client._dispatch(FULL_FACE_ADDRESS, [True])
    client._dispatch("/avatar/change", ["avtr_new"])
    client.update_tracking(_frame())
    assert FACE not in wire(client)

    client._dispatch(FULL_FACE_ADDRESS, [False])
    client.update_tracking(_frame())
    assert FACE not in wire(client)


def test_reopening_gate_resends_unchanged_payload(client):
    client._dispatch(FULL_FACE_ADDRESS, [True])
    client.update_tracking(_frame())
    assert FACE in wire(client)
    client._dispatch(FULL_FACE_ADDRESS, [False])
    client._dispatch(FULL_FACE_ADDRESS, [True])
    client.update_tracking(_frame())
    assert FACE in wire(client)


def test_oscquery_flag_used_when_osc_did_not_report(client, avatars):
    avatars["avtr_ft"] = AvatarInfo(id="avtr_ft", full_face_tracking=True)
    client._dispatch("/avatar/change", ["avtr_ft"])
    client.update_tracking(_frame())
    assert FACE in wire(client)


def test_osc_flag_beats_stale_oscquery_snapshot(client, monkeypatch):
    # EyeTrackVR's receiver path: the flag can land before the resolve thread
    resolved = []

    def slow_config(avatar_id):
        resolved.append(avatar_id)
        return AvatarInfo(id=avatar_id, full_face_tracking=True)  # stale: old avatar's value

    monkeypatch.setattr(pyclient, "load_avatar_config", slow_config)
    with mock.patch.object(pyclient.threading, "Thread") as thread:
        client.notify_avatar_change("avtr_plain")
        client.notify_full_face_tracking(False)
        # Now let the deferred resolve run
        kwargs = thread.call_args.kwargs
        kwargs["target"](*kwargs["args"], **kwargs.get("kwargs", {}))
    assert resolved == ["avtr_plain"]
    client.update_tracking(_frame())
    assert FACE not in wire(client)


def test_native_face_disabled_never_sends(avatars):
    client = VRCFTClient(use_oscquery=False, native_face=False)
    client._dispatch(FULL_FACE_ADDRESS, [True])
    client.update_tracking(_frame())
    assert FACE not in wire(client)


# --------------------------------------------------------------- send loop


def test_send_loop_sends_on_update_but_not_faster_than_the_rate():
    # rate=2: the old fixed timer sent at most every 0.5 s

    def recv_send(sock):
        # Block for one send (possibly several datagrams); return when it began
        sock.settimeout(2.0)
        sock.recvfrom(65535)
        arrived = time.monotonic()
        sock.settimeout(0.05)
        try:
            while True:
                sock.recvfrom(65535)
        except socket.timeout:
            pass
        return arrived

    with udp_listener() as vrchat:
        client = VRCFTClient(
            send_host=LOCALHOST,
            send_port=vrchat.getsockname()[1],
            recv_port=0,
            rate=2.0,
            use_oscquery=False,
            force_relevant=True,
        )
        with client:
            client.update_tracking(_frame(0.1))
            first = recv_send(vrchat)

            # A second update right away still waits out the minimum interval
            client.update_tracking(_frame(0.2))
            assert recv_send(vrchat) - first >= 0.45

            # Once the interval has passed, an update goes out immediately
            time.sleep(0.6)
            sent_at = time.monotonic()
            client.update_tracking(_frame(0.3))
            assert recv_send(vrchat) - sent_at < 0.15


def test_unchanged_frames_are_computed_at_most_once_per_interval(monkeypatch):
    calls = []
    real_outputs = pyclient.compute_outputs
    monkeypatch.setattr(pyclient, "compute_outputs", lambda *a, **k: calls.append(1) or real_outputs(*a, **k))
    with udp_listener() as vrchat:
        client = VRCFTClient(send_port=vrchat.getsockname()[1], recv_port=0, rate=20.0, use_oscquery=False)
        frame = _frame(0.5)
        with client:
            started = time.monotonic()
            while time.monotonic() - started < 0.25:  # identical frames, nothing new to send
                client.update_tracking(frame)
                time.sleep(0.001)
            elapsed = time.monotonic() - started
    assert 1 <= len(calls) <= elapsed / client.interval + 2


def test_idle_tick_sends_values_that_became_sendable_without_an_update():
    # forceRelevant makes held values sendable without new tracking
    with udp_listener() as vrchat:
        client = VRCFTClient(send_port=vrchat.getsockname()[1], recv_port=0, use_oscquery=False)
        with client:
            client.set("Head/Yaw", 0.3)  # no avatar, and head pose has no default address
            assert drain(vrchat, settle=0.15) == []
            client._dispatch("/vrcft/settings/forceRelevant", [True])  # does not wake the loop
            received = receive_until(vrchat, lambda r: r)
    assert received == [("/avatar/parameters/v2/Head/Yaw", [pytest.approx(0.3)])]


def test_send_loop_survives_nan_in_binary_params():
    with udp_listener() as vrchat:
        client = VRCFTClient(
            send_host=LOCALHOST, send_port=vrchat.getsockname()[1], recv_port=free_udp_port(), use_oscquery=False
        )
        client.avatar = _avatar(JawOpen1=bool, JawOpen2=bool, JawOpen4=bool, EyeLeftX=float)
        # Bypass set's guard to prove the loop itself cannot be killed by a NaN reaching the binary encoding
        with client._lock:
            client._values["v2/JawOpen"] = float("nan")
            client._resolve_one("v2/JawOpen")
        assert client._slots["v2/JawOpen"], "binary slots should resolve"
        with client:
            send_thread = client._threads[0]
            assert send_thread.name == "pyvrcft-send"
            client.set("JawOpen", 0.99)
            client.set("EyeLeftX", 0.5)
            received = dict(receive_until(vrchat, lambda r: {FT + "EyeLeftX", FT + "JawOpen4"} <= {a for a, _ in r}))
            assert send_thread.is_alive()
    assert received[FT + "EyeLeftX"] == [0.5]
    assert received[FT + "JawOpen4"] == [True]


def test_sendto_failure_is_throttled(caplog):
    class FailingSock:
        def sendto(self, data, addr):
            raise OSError(10065, "host unreachable")

        def close(self):
            pass

    client = VRCFTClient(send_port=free_udp_port(), recv_port=0, use_oscquery=False, force_relevant=True)
    client.start()
    real_sock = client._send_sock
    client._send_sock = FailingSock()
    try:
        with caplog.at_level(logging.ERROR, logger="pyvrcft"):
            for i in range(30):  # ~30 send ticks, each with a changed value
                client.set("JawOpen", i / 100)
                time.sleep(0.01)
            assert client._threads[0].is_alive()
    finally:
        client.stop()
        real_sock.close()
    failures = [r for r in caplog.records if "OSC send to" in r.getMessage()]
    assert len(failures) == 1


# ---------------------------------------------------------- receive thread


def test_receive_thread_handles_avatar_messages_and_survives_garbage(avatars):
    avatars["avtr_rx"] = _avatar("avtr_rx", JawOpen=float)
    port = free_udp_port()
    client = VRCFTClient(send_port=free_udp_port(), recv_port=port, use_oscquery=False)
    seen = []
    client.on_message = lambda address, args: seen.append(address)
    with client, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as vrchat:
        header = pyosc.BUNDLE_HEADER + pyosc.IMMEDIATELY
        vrchat.sendto(header + struct.pack(">i", -12) + b"\x00" * 16, (LOCALHOST, port))
        vrchat.sendto(pyosc.encode_message("/avatar/change", ["avtr_rx"]), (LOCALHOST, port))
        vrchat.sendto(pyosc.encode_message("/still/alive", [1.0]), (LOCALHOST, port))
        assert wait_for(lambda: "/still/alive" in seen)
        assert client.avatar.id == "avtr_rx"
        assert next(t for t in client._threads if t.name == "pyvrcft-recv").is_alive()


def test_failing_callbacks_do_not_stop_message_handling(client, caplog):
    client.on_avatar_change = mock.Mock(side_effect=RuntimeError("callback"))
    client.on_message = mock.Mock(side_effect=RuntimeError("callback"))
    with caplog.at_level(logging.ERROR, logger="pyvrcft"):
        client._dispatch("/avatar/change", ["avtr_cb"])
    assert client.avatar.id == "avtr_cb"
    assert "on_avatar_change callback failed" in caplog.text and "on_message callback failed" in caplog.text


@pytest.mark.parametrize("recv_port", ["taken", 70000])
def test_unbindable_receive_port_falls_back_to_polling(recv_port):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as other_app:
        other_app.bind((LOCALHOST, 0))
        port = other_app.getsockname()[1] if recv_port == "taken" else recv_port
        with VRCFTClient(send_port=free_udp_port(), recv_port=port, use_oscquery=False) as client:
            assert client._recv_sock is None and client._poll_avatar
            assert [t.name for t in client._threads] == ["pyvrcft-send"]


@pytest.mark.parametrize(
    "params, native",
    [
        ({"EyeLeftX": float, "EyeLidLeft": float}, "not sent: the avatar has its own eye parameters"),
        ({"EyeLeftX": float}, "sent for eyelids"),
        ({"JawOpen": float}, "sent for gaze and eyelids"),
    ],
    ids=["ft-eyes", "ft-gaze-only", "no-eye-params"],
)
def test_avatar_log_line_says_whether_native_eye_tracking_is_sent(client, avatars, caplog, params, native):
    avatars["avtr_a"] = _avatar("avtr_a", **params)
    with caplog.at_level(logging.INFO, logger="pyvrcft"):
        client._dispatch("/avatar/change", ["avtr_a"])
    (line,) = [r.getMessage() for r in caplog.records if r.getMessage().startswith("Avatar avtr_a")]
    assert f"VRChat native eye tracking (/tracking/eye/*) {native}" in line


# ---------------------------------------------------------------- discovery


def test_avatar_switch_is_picked_up_without_a_receive_port(monkeypatch):
    monkeypatch.setattr(pyclient, "AVATAR_POLL_S", 0.02)
    from pyvrcft import avatar as pyavatar

    monkeypatch.setattr(pyavatar, "load_avatar_name", lambda avatar_id: "")
    with vrchat_oscquery(avatar_tree("avtr_old", {"v2/JawOpen": "f"})) as vrchat:
        monkeypatch.setattr(
            pyclient.mdns, "discover_vrchat_oscquery", lambda timeout=3.0, **_: (LOCALHOST, vrchat.server_address[1])
        )
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as other_app:
            other_app.bind((LOCALHOST, 0))  # another app owns the receive port
            client = VRCFTClient(send_port=free_udp_port(), recv_port=other_app.getsockname()[1])
            try:
                client.start()
                assert client._recv_sock is None
                assert wait_for(lambda: client.avatar is not None and client.avatar.id == "avtr_old")
                vrchat.body = avatar_tree("avtr_new", {"v2/JawOpen": "f"})
                assert wait_for(lambda: client.avatar.id == "avtr_new")
                started = time.monotonic()
                client.stop()
                assert time.monotonic() - started < 0.5
                polls = len(vrchat.requests)
                time.sleep(0.1)  # proving absence: five poll intervals
                assert len(vrchat.requests) <= polls + 1  # at most one poll already in flight
            finally:
                client.stop()


def test_stop_returns_promptly_during_discovery_backoff(monkeypatch):
    queries = []

    def not_found(timeout=3.0, **_):
        queries.append(1)
        return None

    monkeypatch.setattr(pyclient.mdns, "discover_vrchat_oscquery", not_found)
    client = VRCFTClient(send_port=free_udp_port(), recv_port=0)
    client.start()
    assert wait_for(lambda: queries)
    started = time.monotonic()
    client.stop()
    assert time.monotonic() - started < 0.5


def test_no_vrchat_sends_v1_and_v2(client):
    data = _frame()
    data.eye.left.gaze = (0.25, -0.5)
    data.shapes["EyeSquintLeft"] = 0.5
    data.shapes["BrowInnerUpLeft"] = 1.0
    data.eye_tracking_active = True
    data.expression_tracking_active = True
    client.update_tracking(data)
    sent = wire(client)
    prefix = "/avatar/parameters/"
    assert sent[prefix + "LeftEyeX"] == [0.25]
    assert sent[prefix + "EyesY"] == [-0.25]
    assert sent[prefix + "LeftEyeLidExpandedSqueeze"] == [pytest.approx(0.8)]
    assert sent[prefix + "EyeTrackingActive"] == [True]
    assert sent[prefix + "EyesSqueezeToggle"] == [False]
    for v2 in (prefix + "v2/", FT):
        assert sent[v2 + "EyeLeftX"] == [0.25] and sent[v2 + "EyeLidLeft"] == [0.75]
        assert sent[v2 + "EyeSquintLeft"] == [0.5] and sent[v2 + "BrowInnerUpLeft"] == [1.0]
        assert sent[v2 + "JawOpen"] == [1.0]
    assert sent[prefix + "ExpressionTrackingActive"] == sent[prefix + "LipTrackingActive"] == [True]
    # Nothing tracks the head, and VRChat's other native endpoints wait for an avatar
    assert not any("/Head/" in address for address in sent)
    assert {address for address in sent if not address.startswith(prefix)} == {PITCH_YAW}
    assert wire(client) == {}


def test_discovery_switch_disconnect_and_reconnect_reroute_held_tracking(client, monkeypatch):
    endpoint = (LOCALHOST, 9100)
    data = _frame()
    data.eye.left.gaze_x = 0.25
    data.eye.left.openness = 0.0
    client.update_tracking(data)
    legacy = wire(client)
    assert legacy["/avatar/parameters/LeftEyeX"] == [0.25]
    responses = iter([None, AvatarInfo(), _avatar("avtr_found", EyeLeftX=float), _avatar("avtr_back", JawOpen=float)])
    monkeypatch.setattr(pyclient, "fetch_avatar_oscquery", lambda *_: next(responses))
    for _ in range(2):
        # A stale advertisement or an unrelated HTTP response is insufficient.
        client._oscquery_endpoint = endpoint
        client._resolve_avatar()
        assert client.avatar is None and client._oscquery_endpoint is None
        assert wire(client) == {}
    client._oscquery_endpoint = endpoint
    client._resolve_avatar()
    assert wire(client) == {FT + "EyeLeftX": [0.25], CLOSED: [0.5]}
    client.notify_full_face_tracking(True)
    client.update_tracking(data)
    assert FACE in wire(client)
    monkeypatch.setattr(pyclient, "fetch_avatar_id_oscquery", lambda *_: None)
    client._poll_avatar_change(endpoint, "avtr_found", threading.Event())
    assert client.avatar is None and client._oscquery_endpoint is None
    assert wire(client) == legacy
    client._oscquery_endpoint = endpoint
    client._resolve_avatar()
    assert set(wire(client)) == {FT + "JawOpen", CLOSED, "/tracking/eye/LeftRightPitchYaw"}


def test_dead_service_advertisement_does_not_displace_forwarded_avatar(client, avatars, monkeypatch):
    avatars["avtr_disk"] = _avatar("avtr_disk", EyeLeftX=float)
    client._dispatch("/avatar/change", ["avtr_disk"])
    monkeypatch.setattr(pyclient, "fetch_avatar_oscquery", lambda *_: None)
    client._resolve_avatar(candidate=(LOCALHOST, 9100))
    assert client._oscquery_endpoint is None
    assert client.avatar is avatars["avtr_disk"]
    client.update_tracking(_frame())
    assert set(wire(client)) == {FT + "EyeLeftX", CLOSED}


def test_unresolved_change_drops_previous_avatar_and_stays_quiet(client, monkeypatch, caplog):
    monkeypatch.setattr(
        pyclient, "load_avatar_config", lambda name: _avatar(name, JawOpen=float) if name == "a" else None
    )
    client._dispatch("/avatar/change", ["a"])
    client.update_tracking(_frame())
    assert FT + "JawOpen" in wire(client)
    with caplog.at_level(logging.WARNING, logger="pyvrcft"):
        for _ in range(4):
            client._dispatch("/avatar/change", ["unknown"])
    assert client.avatar is None and not caplog.records
    assert "/avatar/parameters/EyesX" in wire(client)


def test_vrchat_not_found_backs_off_quietly(monkeypatch, caplog):
    queries = []

    def not_found(timeout=3.0, **_):
        queries.append(1)
        return None

    monkeypatch.setattr(pyclient.mdns, "discover_vrchat_oscquery", not_found)
    client = VRCFTClient(recv_port=0, use_oscquery=False)
    stop = threading.Event()
    waits = []

    def fake_wait(timeout=None):
        waits.append(timeout)
        if len(waits) >= 6:
            stop.set()
        return stop.is_set()

    monkeypatch.setattr(stop, "wait", fake_wait)
    with caplog.at_level(logging.INFO, logger="pyvrcft"):
        client._discover_loop(stop)
    assert len(queries) == 6
    assert waits == [15, 30, 60, 120, 120, 120]
    assert not caplog.records


def test_vrchat_not_found_is_not_logged_once_an_avatar_is_known(monkeypatch, caplog):
    # A forwarded /avatar/change resolved from disk: params are known, nothing to warn about
    monkeypatch.setattr(pyclient.mdns, "discover_vrchat_oscquery", lambda timeout=3.0, **_: None)
    client = VRCFTClient(recv_port=0, use_oscquery=False)
    client.avatar = AvatarInfo("avtr_loaded")
    stop = threading.Event()
    monkeypatch.setattr(stop, "wait", lambda timeout=None: stop.set() or True)
    with caplog.at_level(logging.WARNING, logger="pyvrcft"):
        client._discover_loop(stop)
    assert "VRChat OSCQuery not found" not in caplog.text


def test_stop_does_not_wait_for_an_mdns_query_in_flight(monkeypatch):
    release = threading.Event()
    in_query = threading.Event()

    def slow_query(timeout=3.0, **_):
        in_query.set()
        release.wait(timeout)
        return None

    monkeypatch.setattr(pyclient.mdns, "discover_vrchat_oscquery", slow_query)
    client = VRCFTClient(send_port=free_udp_port(), recv_port=0)
    client.start()
    try:
        assert in_query.wait(3.0)
        started = time.monotonic()
        client.stop()
        assert time.monotonic() - started < 0.5
    finally:
        release.set()


def test_failed_avatar_fetch_forgets_the_endpoint_and_discovery_runs_again(monkeypatch):
    monkeypatch.setattr(pyclient, "HEARTBEAT_S", 0.05)
    queries = []
    monkeypatch.setattr(
        pyclient, "fetch_avatar_oscquery", lambda host, port: _avatar("avtr_back", EyeX=float) if port == 9101 else None
    )
    monkeypatch.setattr(pyclient, "fetch_avatar_id_oscquery", lambda host, port: "avtr_back")

    def found(timeout=3.0, **_):
        queries.append(1)
        return (LOCALHOST, 9100 + len(queries))

    monkeypatch.setattr(pyclient.mdns, "discover_vrchat_oscquery", found)
    client = VRCFTClient(recv_port=0, use_oscquery=False)
    client._oscquery_endpoint = (LOCALHOST, 9100)
    # A loaded avatar with parameters: discovery does not fetch on its own
    client.avatar = _avatar("avtr_loaded", JawOpen=float)

    stop = threading.Event()
    thread = threading.Thread(target=client._discover_loop, args=(stop,), daemon=True)
    thread.start()
    try:
        client._resolve_avatar("")  # e.g. /avatar/change after VRChat restarted
        assert client._oscquery_endpoint is None
        assert wait_for(lambda: client.avatar is not None and client.avatar.id == "avtr_back")
        assert client._oscquery_endpoint == (LOCALHOST, 9101)
        assert len(queries) == 1  # endpoint known until then: no mDNS traffic
    finally:
        stop.set()
        thread.join(2.0)
    assert not thread.is_alive()


# ------------------------------------------- avatar detection with ROSC on


def test_receive_port_zero_polls_oscquery_for_avatar_switches(monkeypatch):
    # recv :0: the socket binds but nobody sends to it, so avatar switches come from OSCQuery polling
    monkeypatch.setattr(pyclient, "AVATAR_POLL_S", 0.02)
    from pyvrcft import avatar as pyavatar

    monkeypatch.setattr(pyavatar, "load_avatar_name", lambda avatar_id: "")
    with vrchat_oscquery(avatar_tree("avtr_old", {"v2/JawOpen": "f"})) as vrchat:
        monkeypatch.setattr(
            pyclient.mdns, "discover_vrchat_oscquery", lambda timeout=3.0, **_: (LOCALHOST, vrchat.server_address[1])
        )
        with VRCFTClient(send_port=free_udp_port(), recv_port=0) as client:
            assert client._recv_sock is not None and client._poll_avatar
            assert wait_for(lambda: client.avatar is not None and client.avatar.id == "avtr_old")
            vrchat.body = avatar_tree("avtr_new", {"v2/JawOpen": "f"})
            assert wait_for(lambda: client.avatar.id == "avtr_new")


def test_fixed_receive_port_does_not_poll():
    with VRCFTClient(send_port=free_udp_port(), recv_port=free_udp_port(), use_oscquery=False) as client:
        assert client._recv_sock is not None and not client._poll_avatar


def test_poll_skips_an_avatar_a_forwarded_change_is_resolving(client, monkeypatch):
    monkeypatch.setattr(pyclient, "fetch_avatar_id_oscquery", lambda host, port: "avtr_new")
    dispatched = []
    monkeypatch.setattr(client, "_dispatch", lambda address, args, **_: dispatched.append(args[0]))
    stop = threading.Event()
    client._pending_change_id = "avtr_new"  # notify_avatar_change's thread is on it
    assert client._poll_avatar_change((LOCALHOST, 1), "avtr_old", stop) == "avtr_old"
    assert dispatched == []
    client._pending_change_id = None  # that resolve failed: the next poll takes over
    assert client._poll_avatar_change((LOCALHOST, 1), "avtr_old", stop) == "avtr_new"
    assert dispatched == ["avtr_new"]


def test_forwarded_change_resolves_once_and_clears_pending(avatars, monkeypatch):
    avatars["avtr_fw"] = _avatar("avtr_fw", JawOpen=float)
    client = VRCFTClient(use_oscquery=False)
    resolved = []
    real = client._resolve_avatar
    monkeypatch.setattr(client, "_resolve_avatar", lambda *a, **k: (resolved.append(a), real(*a, **k)))
    client.notify_avatar_change("avtr_fw")
    assert client._pending_change_id in ("avtr_fw", None)  # set before the thread runs
    assert wait_for(lambda: client.avatar is not None and client.avatar.id == "avtr_fw")
    assert wait_for(lambda: client._pending_change_id is None)
    assert resolved == [("avtr_fw",)]


# --------------------------------------------- avatars listed without params


def test_oscquery_id_without_parameters_falls_back_to_the_disk_config(monkeypatch):
    monkeypatch.setattr(
        pyclient, "fetch_avatar_oscquery", lambda host, port: AvatarInfo("avtr_loading", full_face_tracking=True)
    )
    looked_up = []

    def disk(avatar_id):
        looked_up.append(avatar_id)
        return _avatar(avatar_id, EyeLeftX=float)

    monkeypatch.setattr(pyclient, "load_avatar_config", disk)
    client = VRCFTClient(use_oscquery=False)
    client._oscquery_endpoint = (LOCALHOST, 9100)
    client._resolve_avatar()  # startup fetch: no id from /avatar/change
    assert looked_up == ["avtr_loading"]
    assert client.avatar.id == "avtr_loading" and client.avatar.parameters
    assert client.avatar.full_face_tracking is True  # carried over from OSCQuery
    assert not client._native_gaze_ok  # the avatar's own FT gaze params take over


def test_avatar_listed_without_parameters_is_fetched_again(monkeypatch, caplog):
    # No disk config either: the empty avatar is used
    monkeypatch.setattr(pyclient, "AVATAR_POLL_S", 0.02)
    monkeypatch.setattr(pyclient, "load_avatar_config", lambda avatar_id: None)
    from pyvrcft import avatar as pyavatar

    monkeypatch.setattr(pyavatar, "load_avatar_name", lambda avatar_id: "")
    with vrchat_oscquery(avatar_tree("avtr_slow", {})) as vrchat:
        monkeypatch.setattr(
            pyclient.mdns, "discover_vrchat_oscquery", lambda timeout=3.0, **_: (LOCALHOST, vrchat.server_address[1])
        )
        with caplog.at_level(logging.INFO, logger="pyvrcft"):
            with VRCFTClient(send_port=free_udp_port(), recv_port=free_udp_port()) as client:
                assert wait_for(lambda: client.avatar is not None and client.avatar.id == "avtr_slow")
                assert wait_for(lambda: len(vrchat.requests) >= 3)  # still fetching
                assert caplog.text.count("Avatar avtr_slow") == 1
                vrchat.body = avatar_tree("avtr_slow", {"v2/JawOpen": "f"})
                assert wait_for(lambda: client.avatar.parameters)
                fetched = len(vrchat.requests)
                time.sleep(0.15)
                assert len(vrchat.requests) <= fetched + 1  # complete now: no more re-fetching
