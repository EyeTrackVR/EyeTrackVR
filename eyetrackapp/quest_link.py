"""Link to the EyeTrackVR Quest app (packaging/android).

The Quest app reads the USB eye cameras on the headset and either streams them
(the ``questcam://left`` / ``questcam://right`` capture sources, quest_stream)
or tracks on the headset and sends each NEXT pass's untouched model output, which arrives
here as the ``quest://left`` / ``quest://right`` capture sources: no camera and
no model on this PC, everything after the model runs here (quest_next).

Every exchange is started by this PC, so it should need no Windows Firewall
rule: the firewall lets answers to our own outbound UDP through, including, by
default, unicast answers to a broadcast (untested on a locked-down network):

  PC -> broadcast:28350   {"etvr":"probe","name":<pc>}          every 2 s
  Quest -> PC             {"etvr":"quest","name","mode","stream","eyes","pc"}
  PC -> Quest:28350       {"etvr":"sub","name":<pc>}            every 1 s
  Quest -> PC             OSC /etvr/quest/next  (see parse_pass)
  PC -> Quest:28351 TCP   the camera stream     (see quest_stream)

The probe is also how the Quest finds this PC: it lists the PCs it hears and
only sends eye data to the one its user confirmed.
"""

from __future__ import annotations

import json
import logging
import select
import socket
import threading
import time
from dataclasses import dataclass
from typing import NamedTuple

import numpy as np
from pythonosc.osc_message import OscMessage

from eye import EyeId

logger = logging.getLogger(__name__)

PORT = 28350
PROTOCOL = 1
QUEST_SOURCE_PREFIX = "quest://"
QUEST_LEFT_SOURCE = "quest://left"
QUEST_RIGHT_SOURCE = "quest://right"
STREAM_SOURCE_PREFIX = "questcam://"  # the Quest's cameras, tracked here (quest_stream)
PASS_ADDRESS = "/etvr/quest/next"
PASS_OUTPUTS = 12  # the NEXT Hybrid output vector, exactly as the model returned it
BLANK_FRAME = np.zeros((192, 192, 3), dtype=np.uint8)  # stands in for the camera picture
BLANK_FRAME.setflags(write=False)
MODE_TRACK = "pc"  # the Quest tracks and sends eye data
MODE_STREAM = "stream"  # the Quest streams its cameras

_PROBE_S = 2.0
_SUBSCRIBE_S = 1.0
_DEVICE_TTL_S = 6.0
_TRACKING_TTL_S = 1.0
_ADAPTERS_S = 30.0  # how often the PC's own addresses are looked up again
_SIDES = {"left": EyeId.LEFT, "right": EyeId.RIGHT}


def is_quest_source(source) -> bool:
    return str(source).strip().lower().startswith(QUEST_SOURCE_PREFIX)


def quest_source_side(source) -> str | None:
    side = str(source).strip().lower()[len(QUEST_SOURCE_PREFIX) :].strip("/")
    return side if is_quest_source(source) and side in _SIDES else None


@dataclass(frozen=True)
class QuestDevice:
    name: str
    address: str
    mode: str
    stream_port: int
    eyes: tuple
    pc: str = ""  # the PC its user confirmed for eye data (MODE_TRACK)

    def sources(self) -> list[str]:
        """The capture sources this Quest offers right now, left first."""
        if self.mode == MODE_STREAM:
            return [STREAM_SOURCE_PREFIX + side for side in _SIDES if side in self.eyes]
        if self.mode == MODE_TRACK:
            return [QUEST_SOURCE_PREFIX + side for side in _SIDES if side in self.eyes]
        return []


def control_packet(kind: str, name: str) -> bytes:
    return json.dumps({"etvr": kind, "name": name, "v": PROTOCOL}).encode()


def parse_reply(data: bytes, address: str) -> QuestDevice | None:
    """A Quest's answer to a probe, or None for anything else."""
    try:
        reply = json.loads(data)
        if reply.get("etvr") != "quest":
            return None
        return QuestDevice(
            name=str(reply.get("name") or "Quest")[:40],
            address=address,
            mode=str(reply.get("mode")),
            stream_port=int(reply.get("stream", 0)),
            eyes=tuple(side for side in _SIDES if side in (reply.get("eyes") or ())),
            pc=str(reply.get("pc") or ""),
        )
    except (ValueError, TypeError, AttributeError):
        return None


class SwitchOffer(NamedTuple):
    device: QuestDevice
    left: object  # the capture sources to change to
    right: object


def switch_offer(device: QuestDevice, name: str, left, right) -> SwitchOffer | None:
    """The capture sources this PC should change to now that *device* is in its
    mode, or None when there is nothing to change. A tracking Quest is only
    followed once its user chose this PC (*name*) on it; a streaming one only
    takes over from its own tracking, so it never claims a PC that was not using it."""
    if not device.eyes:
        return None
    if device.mode == MODE_TRACK:
        if not device.pc or device.pc != name[:40]:
            return None
        prefix = QUEST_SOURCE_PREFIX
    elif device.mode == MODE_STREAM:
        if not (is_quest_source(left) or is_quest_source(right)):
            return None
        prefix = STREAM_SOURCE_PREFIX
    else:
        return None

    def text(source) -> str:
        return "" if source is None else str(source).strip().lower()

    def target(side: str, current):
        if side in device.eyes:
            return prefix + side
        # An eye the Quest has no camera for keeps a camera of this PC, not a Quest one.
        return None if text(current).startswith((QUEST_SOURCE_PREFIX, STREAM_SOURCE_PREFIX)) else current

    offer = SwitchOffer(device, target("left", left), target("right", right))
    if text(offer.left) == text(left) and text(offer.right) == text(right):
        return None
    return offer


class QuestPass(NamedTuple):
    seq: int
    raw: np.ndarray  # float32[12], straight from the model
    pupil: np.ndarray | None  # float32[2] raw pupil head (left, right), None without one
    valid: dict  # {EyeId: the eye had a fresh camera frame in this pass}
    ts: float  # perf_counter of the camera frames, as near as the PC can tell
    model: str  # file name of the model the Quest ran


def parse_pass(data: bytes) -> QuestPass | None:
    """A PASS_ADDRESS datagram: int seq, int valid (bit 0 left, bit 1 right),
    int frame age in ms, string model, 12 floats model output, 2 floats pupil
    (NaN without a pupil head). None for anything else."""
    try:
        message = OscMessage(data)
    except Exception:  # python-osc raises its own ParseError types
        return None
    params = message.params
    if message.address != PASS_ADDRESS or len(params) != 4 + PASS_OUTPUTS + 2:
        return None
    try:
        seq, valid, age_ms, model = int(params[0]), int(params[1]), int(params[2]), str(params[3])
        raw = np.array([float(v) for v in params[4 : 4 + PASS_OUTPUTS]], dtype=np.float32)
        pupil = np.array([float(v) for v in params[4 + PASS_OUTPUTS :]], dtype=np.float32)
    except (TypeError, ValueError):
        return None
    if not np.all(np.isfinite(raw)):
        return None
    return QuestPass(
        seq,
        raw,
        pupil if np.all(np.isfinite(pupil)) else None,
        {eye: bool(valid & (1 << bit)) for bit, eye in enumerate(_SIDES.values())},
        time.perf_counter() - max(0, min(age_ms, 1000)) / 1000.0,
        model[:80],
    )


def local_addresses() -> list[str]:
    """This PC's IPv4 addresses. A broadcast goes out of one adapter only, so
    each gets its own socket (VPN and virtual adapters often rank first)."""
    found = []
    try:
        found += socket.gethostbyname_ex(socket.gethostname())[2]
    except OSError:
        pass
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("10.255.255.255", 1))
            found.append(s.getsockname()[0])
    except OSError:
        pass
    return sorted({a for a in found if not a.startswith("127.")})


class QuestLink:
    def __init__(self, config, name: str | None = None):
        self.config = config
        self.name = name or socket.gethostname()
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._sockets: dict[str, socket.socket] = {}
        self._devices: dict[str, tuple[QuestDevice, float]] = {}
        self._heard_on: dict[str, str] = {}  # Quest address -> our adapter that hears it
        self._next_adapters = 0.0
        self._lock = threading.Lock()
        self._pass: QuestPass | None = None
        self._pass_at = float("-inf")
        self._new_pass = threading.Condition()
        self._probe_now = threading.Event()
        self.stream = None  # the camera stream client (quest_stream), once started

    def start(self) -> None:
        if self._thread is None:
            from quest_stream import QuestStream

            self._thread = threading.Thread(target=self.run, name="QuestLink", daemon=True)
            self._thread.start()
            self.stream = QuestStream(self)
            self.stream.start()

    def stop(self) -> None:
        self._stop.set()
        if self.stream is not None:
            self.stream.stop()

    def devices(self) -> list[QuestDevice]:
        now = time.monotonic()
        with self._lock:
            return [device for device, seen in self._devices.values() if now - seen <= _DEVICE_TTL_S]

    def tracking(self) -> bool:
        """True while a Quest is sending passes."""
        return time.monotonic() - self._pass_at <= _TRACKING_TTL_S

    def latest_pass(self) -> QuestPass | None:
        return self._pass

    def wait_pass(self, after_seq, timeout: float) -> QuestPass | None:
        """The newest pass once it is not *after_seq*, or None after *timeout*."""
        with self._new_pass:
            self._new_pass.wait_for(lambda: self._pass is not None and self._pass.seq != after_seq, timeout)
            newest = self._pass
        return newest if newest is not None and newest.seq != after_seq else None

    def switch_offer(self) -> SwitchOffer | None:
        """What to change the capture sources to, when a Quest changed what it does (see switch_offer)."""
        left, right = self.config.left_eye.capture_source, self.config.right_eye.capture_source
        for device in self.devices():
            offer = switch_offer(device, self.name, left, right)
            if offer is not None:
                return offer
        return None

    def scan(self, wait_s: float = 1.0) -> list[str]:
        """Probe now and return every Quest's capture sources."""
        self._probe_now.set()
        self._stop.wait(wait_s)
        return [source for device in self.devices() for source in device.sources()]

    def wanted_sides(self) -> dict:
        eyes = {"left": self.config.left_eye, "right": self.config.right_eye}
        return {side: _SIDES[side] for side, eye in eyes.items() if quest_source_side(eye.capture_source) == side}

    def _sync_sockets(self) -> None:
        now = time.monotonic()
        if self._sockets and now < self._next_adapters:
            return
        self._next_adapters = now + _ADAPTERS_S
        addresses = local_addresses() or [""]
        for address in set(self._sockets) - set(addresses):
            self._sockets.pop(address).close()
        for address in addresses:
            if address in self._sockets:
                continue
            try:
                s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
                s.bind((address, 0))
                self._sockets[address] = s
            except OSError:
                logger.debug("Quest link: cannot use %s", address or "the default adapter", exc_info=True)

    def _send(self, kind: str, target: str, only: str | None = None) -> None:
        packet = control_packet(kind, self.name)
        for address, s in self._sockets.items():
            if only is not None and address != only:
                continue
            try:
                s.sendto(packet, (target, PORT))
            except OSError:
                pass

    def handle(self, data: bytes, address: str, wanted: dict, adapter: str | None = None) -> None:
        """One datagram from *address*, received on *adapter*: a probe reply or a pass."""
        if data[:1] == b"{":
            device = parse_reply(data, address)
            if device is not None:
                with self._lock:
                    self._devices[address] = (device, time.monotonic())
                    if adapter is not None:
                        self._heard_on.setdefault(address, adapter)
            return
        if not wanted:
            return
        quest_pass = parse_pass(data)
        if quest_pass is None:
            return
        now = time.monotonic()
        with self._new_pass:
            last = self._pass
            # UDP may reorder; a Quest app restart counts from 0 again.
            stale = last is not None and 0 < last.seq - quest_pass.seq < 1000 and now - self._pass_at < _TRACKING_TTL_S
            if stale:
                return
            self._pass = quest_pass
            self._pass_at = now
            self._new_pass.notify_all()

    def run(self) -> None:
        next_probe = next_subscribe = 0.0
        while not self._stop.is_set():
            now = time.monotonic()
            wanted = self.wanted_sides()
            if now >= next_probe or self._probe_now.is_set():
                self._probe_now.clear()
                next_probe = now + _PROBE_S
                self._sync_sockets()
                self._send("probe", "255.255.255.255")
            if wanted and now >= next_subscribe:
                next_subscribe = now + _SUBSCRIBE_S
                for device in self.devices():
                    if device.mode == MODE_TRACK:
                        # One adapter only: two would mean every pass twice.
                        heard = self._heard_on.get(device.address)
                        self._send("sub", device.address, only=heard if heard in self._sockets else None)
            sockets = {s: address for address, s in self._sockets.items()}
            if not sockets:
                self._stop.wait(0.5)
                continue
            try:
                readable, _, _ = select.select(list(sockets), [], [], 0.1)
            except (OSError, ValueError):
                self._stop.wait(0.1)
                continue
            for s in readable:
                try:
                    data, (address, _port) = s.recvfrom(2048)
                except OSError:
                    continue  # e.g. Windows reports an unreachable port on the next recv
                self.handle(data, address, wanted, sockets[s])
        for s in self._sockets.values():
            s.close()
        self._sockets.clear()


_link: QuestLink | None = None


def start(config) -> QuestLink:
    """Start the app's one link (idempotent)."""
    global _link
    if _link is None:
        _link = QuestLink(config)
        _link.start()
    return _link


def tracking() -> bool:
    return _link is not None and _link.tracking()


def latest_pass() -> QuestPass | None:
    return _link.latest_pass() if _link is not None else None


def wait_pass(after_seq, timeout: float) -> QuestPass | None:
    if _link is None:
        time.sleep(timeout)
        return None
    return _link.wait_pass(after_seq, timeout)


def current_switch_offer() -> SwitchOffer | None:
    return _link.switch_offer() if _link is not None else None


def discover_quest_sources() -> list[str]:
    """Capture sources of the Quests on the LAN. Blocks ~1 s: call off the UI thread."""
    return _link.scan() if _link is not None else []
