"""The camera stream from the Quest app (native/quest_app, Stream.kt): one TCP
connection, frames acknowledged so the Quest can drop instead of queue, and
capture times carried over to this PC's clock."""

import socket
import threading
import types

import pytest

import quest_stream
from quest_link import MODE_STREAM, QuestDevice
from quest_stream import ACK, FRAME, HELLO, ClockOffset, QuestStream


def frame(side, seq, payload, captured_us=0, sent_us=0, kind=1, codec=1):
    return FRAME.pack(kind, side, codec, 0, seq, captured_us, sent_us, len(payload)) + payload


def read(conn, size):
    data = b""
    while len(data) < size:
        chunk = conn.recv(size - len(data))
        if not chunk:
            break
        data += chunk
    return data


@pytest.fixture
def quest():
    """A stand-in Quest: `serve(script)` runs script(connection) for the stream's one client."""
    server = socket.create_server(("127.0.0.1", 0))
    stream = None

    def serve(script, left="hmdcam://left", right="hmdcam://right"):
        nonlocal stream
        eye = lambda source: types.SimpleNamespace(capture_source=source)  # noqa: E731
        device = QuestDevice("Quest 3", "127.0.0.1", MODE_STREAM, server.getsockname()[1], ("left", "right"))
        link = types.SimpleNamespace(
            config=types.SimpleNamespace(left_eye=eye(left), right_eye=eye(right)), devices=lambda: [device]
        )
        done = threading.Event()

        def run():
            conn, _ = server.accept()
            with conn:
                script(conn)
                done.set()
                conn.recv(1)  # until the client goes

        threading.Thread(target=run, daemon=True).start()
        stream = QuestStream(link)
        stream.start()
        return stream, done

    yield serve
    if stream is not None:
        stream.stop()
    server.close()


def test_the_pc_says_which_eyes_it_wants(quest):
    seen = []
    stream, done = quest(lambda conn: seen.append(read(conn, HELLO.size)), right="COM3")
    assert done.wait(3)
    assert seen == [b"ETVS\x01\x01\x00\x00"]


def test_the_newest_picture_of_each_eye_is_kept_and_every_frame_acknowledged(quest):
    acks = []

    def script(conn):
        read(conn, HELLO.size)
        conn.sendall(frame(0, 1, b"old") + frame(1, 2, b"right") + frame(0, 3, b"new"))
        acks.extend(ACK.unpack(read(conn, ACK.size))[0] for _ in range(3))

    stream, done = quest(script)
    assert done.wait(3)
    assert acks == [1, 2, 3]
    # A frame is acknowledged before it is stored, so the last one may still be
    # on its way in: wait for the left picture that is not the first one.
    left = stream.latest("left", 1, 1.0)
    assert left[0] == b"new" and stream.latest("right", None, 1.0)[0] == b"right"
    # Nothing newer than what the caller already has.
    assert stream.latest("left", left[1], 0.05) is None


def test_anything_but_a_frame_ends_the_connection(quest):
    stream, done = quest(lambda conn: conn.sendall(read(conn, HELLO.size) and frame(0, 1, b"x", kind=9)))
    assert done.wait(3)
    assert stream.latest("left", None, 0.2) is None


def test_capture_times_keep_their_spacing_whatever_the_network_adds():
    clock = ClockOffset()
    quest_to_pc = 1000.0  # the Quest's clock started at another moment
    delays = [0.004, 0.030, 0.002, 0.050, 0.002]
    captured = [10.000, 10.011, 10.022, 10.033, 10.044]
    on_pc = []
    for at, delay in zip(captured, delays):
        sent = at + 0.003  # encoding
        offset = clock.update(sent, sent + quest_to_pc + delay)
        on_pc.append(at + offset)
    # Once the quick frame has come through, times are off by the link's best delay only.
    assert on_pc[2] - (captured[2] + quest_to_pc) == pytest.approx(0.002, abs=1e-6)
    assert on_pc[4] - on_pc[2] == pytest.approx(0.022, abs=1e-4)
    # A delayed frame is still placed when it was taken, not when it arrived.
    assert on_pc[3] - on_pc[2] == pytest.approx(0.011, abs=1e-4)


def test_stream_sources_are_not_the_tracked_on_quest_sources():
    assert quest_stream.stream_side("hmdcam://Left") == "left"
    assert quest_stream.stream_side("hmd://left") is None
    assert quest_stream.stream_side("hmdcam://both") is None
