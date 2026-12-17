# Project Babble's mouth tracking, taken straight from the Babble app and sent to VRChat with the eyes

# Both Babble apps send one OSC message per shape to 127.0.0.1:8888, where VRCFaceTracking's Babble module listens.
# Listening there instead needs no change in Babble

from __future__ import annotations

import logging
import math
import socket
import threading
import time

from osc import vrcft_app
from pyvrcft import osc as pyosc

logger = logging.getLogger(__name__)

PROCESS_NAMES = ("Baballonia.Desktop", "Babble_App")

OFF, WAITING, RECEIVING, BLOCKED = "off", "waiting", "receiving", "blocked"

# One camera frame is 45 packets: let them arrive, then take them together
BURST_S = 0.003
MAX_BURST = 512
POLL_S = 0.25
# Time for pyVRCFT to send the last frame before it is stopped
SEND_S = 0.05
# Babble stopped sending for this long: the mouth goes back to neutral
SILENCE_S = 2.0
# How often a port in use (VRCFaceTracking's Babble module) is tried again
RETRY_S = 2.0


def _sides(*names: str) -> tuple[str, ...]:
    return tuple(name + side for name in names for side in ("Left", "Right"))


# Babble's name -> Unified Expressions shapes, as its VRCFaceTracking module maps them
_SHAPES = {
    "mouthFunnel": _sides("LipFunnelUpper", "LipFunnelLower"),
    "mouthPucker": _sides("LipPuckerUpper", "LipPuckerLower"),
    "mouthLeft": ("MouthUpperLeft", "MouthLowerLeft"),
    "mouthRight": ("MouthUpperRight", "MouthLowerRight"),
    "mouthRollUpper": _sides("LipSuckUpper"),
    "mouthRollLower": _sides("LipSuckLower"),
    "mouthShrugUpper": ("MouthRaiserUpper",),
    "mouthShrugLower": ("MouthRaiserLower",),
    "mouthClose": ("MouthClosed",),
    "mouthSmileLeft": ("MouthCornerPullLeft",),
    "mouthSmileRight": ("MouthCornerPullRight",),
}
# The rest differ in their first letter only
for _shape in (
    *_sides("CheekPuff", "CheekSuck", "Jaw", "NoseSneer", "MouthFrown", "MouthDimple", "MouthUpperUp"),
    *_sides("MouthLowerDown", "MouthPress", "MouthStretch", "Tongue", "TongueTwist"),
    *("JawOpen", "JawForward", "TongueOut", "TongueUp", "TongueDown", "TongueRoll"),
    *("TongueBendDown", "TongueCurlUp", "TongueSquish", "TongueFlat"),
):
    _SHAPES[_shape[0].lower() + _shape[1:]] = (_shape,)

NEUTRAL = {shape: 0.0 for shapes in _SHAPES.values() for shape in shapes}


def read_shapes(packet: bytes) -> dict[str, float]:
    # Shape weights in one OSC packet; anything else (Babble's eyes, bad values) is left out
    out = {}
    for address, args in pyosc.parse(packet):
        # Babble can put a prefix in front of the name
        shapes = _SHAPES.get(address.rsplit("/", 1)[-1])
        if shapes is None or not args or not isinstance(args[0], float) or not math.isfinite(args[0]):
            continue
        out.update(dict.fromkeys(shapes, min(max(args[0], 0.0), 1.0)))
    return out


_current: BabbleInput | None = None


def status() -> str:
    # What the running input is doing, for the settings page
    current = _current
    return current.state if current is not None else OFF


class BabbleInput:
    def __init__(self, port, on_face):
        self.port = port
        self.on_face = on_face  # fn(shapes, active)
        self.state = WAITING
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True, name="babble-input")

    def start(self) -> None:
        global _current
        _current = self
        self._thread.start()

    def stop(self) -> None:
        global _current
        self._stop.set()
        self._thread.join(timeout=2.0)
        if _current is self:
            _current = None

    def _run(self) -> None:
        while not self._stop.is_set():
            try:
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
                    sock.bind(("127.0.0.1", int(self.port)))
                    self.state = WAITING
                    logger.info("Babble input: listening on port %s", self.port)
                    self._listen(sock)
            except (OSError, OverflowError, ValueError) as exc:
                if self.state != BLOCKED:
                    self.state = BLOCKED
                    logger.warning("Babble input: cannot use port %s (is VRCFaceTracking running?): %s", self.port, exc)
                self._stop.wait(RETRY_S)
            except Exception:
                logger.exception("Babble input failed; trying again")
                self._stop.wait(RETRY_S)

    def _listen(self, sock: socket.socket) -> None:
        last = 0.0
        while not self._stop.is_set():
            shapes = self._next_burst(sock)
            if not shapes:
                if self.state == RECEIVING and time.monotonic() - last > SILENCE_S:
                    self.state = WAITING
                    logger.info("Babble input: Babble stopped sending")
                    self.on_face(NEUTRAL, False)
                continue
            last = time.monotonic()
            if self.state != RECEIVING:
                self.state = RECEIVING
                logger.info("Babble input: receiving mouth tracking")
            self.on_face(shapes, True)
        if self.state == RECEIVING:
            # Turned off mid-expression: don't leave the avatar's mouth that way
            self.on_face(NEUTRAL, False)
            time.sleep(SEND_S)

    @staticmethod
    def _next_burst(sock: socket.socket) -> dict[str, float]:
        sock.settimeout(POLL_S)
        try:
            packet = sock.recv(4096)
        except TimeoutError:
            return {}
        time.sleep(BURST_S)
        shapes = read_shapes(packet)
        sock.setblocking(False)
        try:
            for _ in range(MAX_BURST):
                shapes.update(read_shapes(sock.recv(4096)))
        except BlockingIOError:
            pass
        return shapes


def app_running() -> bool:
    return any(map(vrcft_app.process_running, PROCESS_NAMES))


def should_offer(settings) -> bool:
    # Babble runs, nothing sends its mouth to VRChat, and the user has not said to leave it that way
    return (
        bool(settings.gui_pyvrcft and settings.gui_babble_offer and not settings.gui_babble)
        and app_running()
        and not vrcft_app.running()
    )
