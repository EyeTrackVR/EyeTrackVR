"""The Quest app's camera stream ("PC VR, PC tracks"): questcam://left|right.

One TCP connection carries both eyes, opened by this PC to the Quest found by
quest_link. Built for a live picture, not a complete one:

  PC -> Quest   hello: "ETVS", u8 version, u8 eyes wanted (bit 0 left, bit 1 right), u16 0
  Quest -> PC   frame: u8 1, u8 eye, u8 codec (1 = JPEG), u8 0, u32 seq,
                u64 capture time, u64 send time (Quest clock, microseconds),
                u32 length, then the picture
  PC -> Quest   ack: u32 seq, as soon as a frame has arrived

Frame drop: the Quest sends an eye's newest picture only while at most two of
that eye's frames are unacknowledged, so a slow link skips pictures on the
Quest instead of queueing them. Each picture is a whole JPEG, so a skipped one
costs nothing. Sync: every frame carries when the Quest's camera took it; that
is moved onto this PC's clock by the smallest send-to-arrival delay seen, so
both eyes keep their real spacing whatever the network did to them.
All integers are big-endian.
"""

from __future__ import annotations

import logging
import socket
import struct
import threading
import time

import quest_link
from quest_link import MODE_STREAM, STREAM_SOURCE_PREFIX

logger = logging.getLogger(__name__)

MAGIC = b"ETVS"
VERSION = 1
HELLO = struct.Struct(">4sBBH")
FRAME = struct.Struct(">BBBBIQQI")
ACK = struct.Struct(">I")
TYPE_FRAME = 1
CODEC_JPEG = 1
SIDES = ("left", "right")
MAX_FRAME_BYTES = 4 * 1024 * 1024

_CONNECT_TIMEOUT_S = 2.0
_QUIET_TIMEOUT_S = 3.0  # no frame for this long: reconnect
_RETRY_S = 1.0
# The Quest's clock may run this much faster or slower than ours (far more than a real crystal does).
_CLOCK_DRIFT = 1e-3


def is_quest_stream_source(source) -> bool:
    return str(source).strip().lower().startswith(STREAM_SOURCE_PREFIX)


def stream_side(source) -> str | None:
    side = str(source).strip().lower()[len(STREAM_SOURCE_PREFIX) :].strip("/")
    return side if is_quest_stream_source(source) and side in SIDES else None


def hello(sides) -> bytes:
    return HELLO.pack(MAGIC, VERSION, sum(1 << SIDES.index(side) for side in sides), 0)


class ClockOffset:
    """Quest time -> this PC's perf_counter. A frame cannot arrive before it
    was sent, so the smallest (arrival - send) seen is the offset plus the
    link's best-case delay; it creeps up slowly so clock drift cannot pin it."""

    def __init__(self):
        self._offset = None
        self._at = 0.0

    def update(self, sent_s: float, arrived_s: float) -> float:
        sample = arrived_s - sent_s
        if self._offset is None:
            self._offset = sample
        else:
            self._offset = min(sample, self._offset + _CLOCK_DRIFT * max(0.0, arrived_s - self._at))
        self._at = arrived_s
        return self._offset


class QuestStream:
    def __init__(self, link, connect=socket.create_connection):
        self._link = link
        self._connect = connect
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._new_frame = threading.Condition()
        self._frames: dict = {}  # side -> (jpeg, count, capture time on our clock)
        self._count = 0
        self.connected = False

    def start(self) -> None:
        if self._thread is None:
            self._thread = threading.Thread(target=self.run, name="QuestStream", daemon=True)
            self._thread.start()

    def stop(self) -> None:
        self._stop.set()

    def wanted_sides(self) -> list:
        eyes = {"left": self._link.config.left_eye, "right": self._link.config.right_eye}
        return [side for side in SIDES if stream_side(eyes[side].capture_source) == side]

    def latest(self, side: str, after, timeout: float):
        """(jpeg bytes, count, capture time) of *side*'s newest picture once it
        is not number *after*, or None after *timeout*."""
        with self._new_frame:
            self._new_frame.wait_for(lambda: side in self._frames and self._frames[side][1] != after, timeout)
            frame = self._frames.get(side)
        return frame if frame is not None and frame[1] != after else None

    def run(self) -> None:
        while not self._stop.is_set():
            sides = self.wanted_sides()
            device = next((d for d in self._link.devices() if d.mode == MODE_STREAM and d.stream_port), None)
            if not sides or device is None:
                self._stop.wait(0.25)
                continue
            try:
                with self._connect((device.address, device.stream_port), _CONNECT_TIMEOUT_S) as s:
                    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    s.settimeout(_QUIET_TIMEOUT_S)
                    s.sendall(hello(sides))
                    self.connected = True
                    self.receive(s, sides)
            except OSError as e:
                logger.debug("Quest stream: %s", e)
            finally:
                self.connected = False
                with self._new_frame:
                    self._frames.clear()
            self._stop.wait(_RETRY_S)

    def receive(self, s, sides) -> None:
        """Read frames until the connection ends or the wanted eyes change."""
        clock = ClockOffset()
        reader = s.makefile("rb")
        while not self._stop.is_set() and self.wanted_sides() == sides:
            header = reader.read(FRAME.size)
            if len(header) < FRAME.size:
                return
            kind, side, codec, _flags, seq, captured_us, sent_us, length = FRAME.unpack(header)
            if kind != TYPE_FRAME or side >= len(SIDES) or length > MAX_FRAME_BYTES:
                logger.warning("Quest stream: unexpected data, reconnecting.")
                return
            payload = reader.read(length)
            if len(payload) < length:
                return
            arrived = time.perf_counter()
            # Acknowledged before anything else: this is what lets the Quest send the next one.
            s.sendall(ACK.pack(seq))
            if codec != CODEC_JPEG:
                continue
            offset = clock.update(sent_us / 1e6, arrived)
            with self._new_frame:
                self._count += 1
                # Never later than now: the tracker reads the age of a picture from this.
                self._frames[SIDES[side]] = (payload, self._count, min(arrived, captured_us / 1e6 + offset))
                self._new_frame.notify_all()


def latest(side: str, after, timeout: float):
    stream = getattr(quest_link._link, "stream", None)
    if stream is None:
        time.sleep(timeout)
        return None
    return stream.latest(side, after, timeout)
