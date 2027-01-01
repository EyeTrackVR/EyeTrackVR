# VRCFTClient sends face and eye tracking to VRChat using VRCFT's Unified Expressions parameter namespace

from __future__ import annotations

import logging
import math
import socket
import threading
import time

from . import mdns, osc
from .avatar import AvatarInfo, fetch_avatar_id_oscquery, fetch_avatar_oscquery, load_avatar_config
from .expressions import (
    LEGACY_NO_BINARY,
    UnifiedTrackingData,
    compute_legacy_lid_bits,
    compute_legacy_outputs,
    compute_outputs,
    eye_channel,
    is_eye_param,
    native_eyelids_relevant,
    native_gaze_relevant,
)
from .params import (
    DEFAULT_PREFIX,
    FloatSlot,
    OutputSlot,
    is_finite_value,
    resolve_slots,
    suffix_regex,
)

logger = logging.getLogger("pyvrcft")

V2_PREFIX = "v2/"
FACE_V1_ADDRESS = "/tracking/face/v1"
FULL_FACE_ADDRESS = "/avatar/avatarfullfacetracking"

# Minimum seconds between repeats of the same background-thread error
LOG_THROTTLE_S = 5.0

# With nothing new to send, the send loop still ticks this often so values re-resolved for a new avatar go out
IDLE_TICK_S = 0.1

# Without a receive socket there is no /avatar/change; poll OSCQuery's /avatar/change node this often instead
AVATAR_POLL_S = 3.0
HEARTBEAT_S = 30.0
DISCOVERY_RETRY_S = 15.0
DISCOVERY_MAX_S = 120.0

# Without a VRChat avatar, both tracking tables go to default addresses for ChilloutVR and Resonite.
# Head pose is left out: nothing here tracks it, and zeros would hold the head still.
_LEGACY_FLOATS = frozenset(compute_legacy_outputs(UnifiedTrackingData()))
_V2_FLOATS = frozenset(
    name for name in compute_outputs(UnifiedTrackingData(), face_v1=False)[0] if not name.startswith("v2/Head/")
)
# ChilloutVR reads v2/<name>, Resonite's EyeTrackVR mod FT/v2/<name>
_V2_PREFIXES = (DEFAULT_PREFIX, DEFAULT_PREFIX + "FT/")
_DEFAULT_BOOLS = frozenset(compute_legacy_lid_bits(UnifiedTrackingData())[1]) | {
    "EyeTrackingActive",
    "ExpressionTrackingActive",
    "LipTrackingActive",
}
_NATIVE_EYES = ("/tracking/eye/LeftRightPitchYaw", "/tracking/eye/EyesClosedAmount")


class _DirectSlot(OutputSlot):
    # Fixed-address, always-relevant message (VRChat native endpoints like /tracking/eye/LeftRightPitchYaw)

    __slots__ = ("pending", "tracking")

    def __init__(self, address: str):
        super().__init__(address)
        self.pending = None
        self.tracking = False

    def encode(self, value):
        return value


class _RawBoolSlot(OutputSlot):
    # Bool sent as-is

    def encode(self, value):
        return bool(value)


class VRCFTClient:
    def __init__(
        self,
        send_host: str = "127.0.0.1",
        send_port: int = 9000,
        recv_port: int = 9001,
        rate: float = 100.0,
        use_oscquery: bool = True,
        force_relevant: bool = False,
        bool_threshold: float = 0.5,
        native_face: bool = True,
        send_eyes: bool = True,
        send_face: bool = True,
    ):
        self.send_host = send_host
        self.send_port = send_port
        self.recv_port = recv_port
        self.interval = 1.0 / rate
        self.use_oscquery = use_oscquery
        self.force_relevant = force_relevant
        self.bool_threshold = bool_threshold
        # Send /tracking/face/v1 to avatars that accept it
        self.native_face = native_face
        # What update_tracking() sends: eyes and brows, and the rest of the face. Off leaves it to another app
        # (/tracking/face/v1 is one packet for the whole face and stays whole)
        self.send_eyes = send_eyes
        self.send_face = send_face

        # Callbacks (assign your own)
        self.on_avatar_change = None  # fn(AvatarInfo)
        self.on_message = None  # fn(address, args) for every received OSC message

        self.avatar: AvatarInfo | None = None

        self._values: dict[str, float] = {}  # logical name -> value
        self._slots: dict[str, list[OutputSlot]] = {}  # logical name -> outputs
        # Names whose bit params encode another value than their float param
        self._binary_values: dict[str, float] = {}
        self._bool_values: dict[str, bool] = {}  # raw-bool params (see set_bool)
        self._bool_slots: dict[str, list[OutputSlot]] = {}
        self._force_slots: dict[str, OutputSlot] = {}  # forceRelevant defaults
        self._direct: dict[str, _DirectSlot] = {}  # raw address -> slot
        self._active_slots: list[tuple[str, list[OutputSlot]]] = []
        self._active_bool_slots: list[tuple[str, list[OutputSlot]]] = []
        self._active_dirty = False
        self._avatar_generation = 0
        # Native /tracking/eye/* endpoints default to relevant
        self._native_gaze_ok = True
        self._native_lids_ok = True
        # /tracking/face/v1 stays off until VRChat says the avatar takes it
        self._native_face_ok = False
        self._full_face_osc: bool | None = None
        self._lock = threading.Lock()
        # Latest frame from update_tracking(), computed once per send tick (None = nothing new)
        self._pending_tracking: UnifiedTrackingData | None = None
        self._last_tracking: UnifiedTrackingData | None = None
        self._wake = threading.Event()
        # start sets this when nothing receives /avatar/change here: the port could not be bound, or recv_port 0
        self._poll_avatar = False
        # Avatar id a forwarded /avatar/change is resolving right now
        self._pending_change_id: str | None = None

        self._oscquery_endpoint = None  # (host, port) of VRChat's HTTP server
        self._running = False
        # Wakes the discovery thread's waits on stop(); a new one per start()
        self._stop_event = threading.Event()
        self._threads: list[threading.Thread] = []
        self._send_sock: socket.socket | None = None
        self._recv_sock: socket.socket | None = None
        self._log_state: dict[str, tuple[float, int]] = {}  # key -> (last, suppressed)

    # ------------------------------------------------------------- public API

    def set(self, name: str, value: float, v2: bool = True) -> None:
        # Set a VRCFT parameter by its Unified Expressions name
        key = name if (not v2 or name.startswith(V2_PREFIX)) else V2_PREFIX + name
        value = float(value)
        with self._lock:
            if math.isfinite(value):
                self._binary_values.pop(key, None)  # an explicit value drives every form
            self._store_value(key, value)
        self._wake.set()

    def _store_value(self, key: str, value: float) -> None:
        # Hold one logical value (caller holds the lock)
        if not math.isfinite(value):
            # Hold the last good value rather than forwarding NaN/inf
            return
        new = key not in self._values
        self._values[key] = value
        if new:
            self._resolve_one(key)

    def set_many(self, values: dict, v2: bool = True) -> None:
        # Set several UE params at once: ft.set_many({"JawOpen": 0.3, ...})
        for name, value in values.items():
            self.set(name, value, v2=v2)

    def set_bool(self, name: str, value: bool) -> None:
        # Set a plain bool param sent as-is (e.g. "EyeTrackingActive")
        with self._lock:
            self._store_bool(name, value)
        self._wake.set()

    def _store_bool(self, name: str, value: bool) -> None:
        # Caller holds the lock
        new = name not in self._bool_values
        self._bool_values[name] = bool(value)
        if new:
            self._resolve_one_bool(name)

    def update_tracking(self, data: UnifiedTrackingData) -> None:
        # Feed one frame of raw tracking data through VRCFT's full expression pipeline
        snapshot = data.snapshot()
        with self._lock:
            self._pending_tracking = self._last_tracking = snapshot
        self._wake.set()

    def _compute_tracking(self, data: UnifiedTrackingData):
        # Run the expression pipeline for one frame (no lock held)
        data.mask_eye_channels()
        params, native = compute_outputs(data, face_v1=self.native_face and self._native_face_ok)
        send_eyes, send_face = self.send_eyes, self.send_face
        if not (send_eyes and send_face):
            params = {name: value for name, value in params.items() if (send_eyes if is_eye_param(name) else send_face)}
        if send_eyes:
            # Legacy v1 eye params (bare names, no "v2/" prefix) for older avatars
            legacy = compute_legacy_outputs(data)
            # The bits and toggles of its packed eyelids; bools are sent as-is
            lid_bits, bools = compute_legacy_lid_bits(data)
            if data.eye_tracking_active is not None:
                bools["EyeTrackingActive"] = data.eye_tracking_active
        else:
            legacy, lid_bits, bools = {}, {}, {}
            native = {address: value for address, value in native.items() if address == FACE_V1_ADDRESS}
        if data.expression_tracking_active is not None:
            bools["ExpressionTrackingActive"] = data.expression_tracking_active
            bools["LipTrackingActive"] = data.expression_tracking_active
        return params, legacy, lid_bits, native, bools

    def _apply_tracking(self, frame, channels) -> set[str]:
        # Store a computed frame (caller holds the lock)
        params, legacy, lid_bits, native, bools = frame
        release = set()
        if channels is not None:
            # Send a final neutral value only for channels we already drove. Then forget their
            # slots, so an avatar switch or another sender cannot revive a disabled parameter.
            for outputs, held in (
                (params, self._values),
                (legacy, self._values),
                (lid_bits, self._binary_values),
                (bools, self._bool_values),
                (native, self._direct),
            ):
                for key in tuple(outputs):
                    channel = eye_channel(key)
                    if channel and channel not in channels:
                        if key in held and (held is not self._direct or held[key].tracking):
                            release.add(key)
                        else:
                            del outputs[key]
        for key, value in params.items():
            self._store_value(key, float(value))
        for key, value in legacy.items():
            self._store_value(key, float(value))
        self._binary_values.update(lid_bits)
        for address, relevant in (
            # Resonite's EyeTrackVR mod takes its gaze from this one, so it is sent without an avatar too
            ("/tracking/eye/LeftRightPitchYaw", self._native_gaze_ok),
            (
                "/tracking/eye/EyesClosedAmount",
                self._native_lids_ok and (self.avatar is not None or self.force_relevant),
            ),
        ):
            if relevant and address in native:
                self._store_direct(address, native[address], tracking=True)
        # The gate may have opened since _compute_tracking skipped the payload
        if self.native_face and self._native_face_ok and FACE_V1_ADDRESS in native:
            self._store_direct(FACE_V1_ADDRESS, native[FACE_V1_ADDRESS], tracking=True)
        for name, value in bools.items():
            self._store_bool(name, value)
        return release

    def _release_channels(self, names) -> None:
        for name in names:
            self._values.pop(name, None)
            self._binary_values.pop(name, None)
            self._slots.pop(name, None)
            self._bool_values.pop(name, None)
            self._bool_slots.pop(name, None)
            self._force_slots.pop(name, None)
            self._direct.pop(name, None)
        self._active_dirty = True

    def send_direct(self, address: str, *values) -> None:
        # Queue a message to an absolute OSC address, always sent. e.g. ft.send_direct
        with self._lock:
            self._store_direct(address, tuple(values))
        self._wake.set()

    def _store_direct(self, address: str, values: tuple, *, tracking=False) -> None:
        # Caller holds the lock
        if not is_finite_value(values):
            return  # keep the previous pending value; see set()
        slot = self._direct.get(address)
        if slot is None:
            slot = self._direct[address] = _DirectSlot(address)
        slot.tracking = tracking
        slot.pending = values if len(values) != 1 else values[0]

    def start(self) -> None:
        if self._running:
            return
        self._running = True
        self._send_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

        recv_sock = None
        try:
            recv_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            recv_sock.bind(("127.0.0.1", self.recv_port))
            recv_sock.settimeout(0.5)
        except (OSError, OverflowError):  # OverflowError: port out of range
            logger.warning(
                "Could not bind OSC receive port %d (is VRCFT or another OSC app "
                "running?). Avatar-change detection is disabled; relying on "
                "OSCQuery polling / force_relevant.",
                self.recv_port,
            )
            if recv_sock is not None:
                recv_sock.close()
            recv_sock = None
        self._recv_sock = recv_sock
        # The discovery thread polls for avatar changes in these cases
        self._poll_avatar = self._recv_sock is None or self.recv_port == 0

        self._threads = [threading.Thread(target=self._send_loop, daemon=True, name="pyvrcft-send")]
        if self._recv_sock is not None:
            self._threads.append(threading.Thread(target=self._recv_loop, daemon=True, name="pyvrcft-recv"))
        self._stop_event = threading.Event()
        if self.use_oscquery:
            self._threads.append(
                threading.Thread(
                    target=self._discover_loop,
                    args=(self._stop_event,),
                    daemon=True,
                    name="pyvrcft-mdns",
                )
            )
        for t in self._threads:
            t.start()

    def stop(self) -> None:
        self._running = False
        self._stop_event.set()
        self._wake.set()  # end the send loop's wait now
        if self._recv_sock is not None and self._send_sock is not None:
            # Wake the receive thread now rather than at its 0.5 s timeout
            try:
                self._send_sock.sendto(b"", self._recv_sock.getsockname())
            except OSError:
                pass
        for t in self._threads:
            # The mDNS thread may be inside a query that cannot be cut short
            t.join(timeout=0.05 if t.name == "pyvrcft-mdns" else 2.0)
        self._threads = []
        for sock in (self._send_sock, self._recv_sock):
            if sock is not None:
                sock.close()
        self._send_sock = self._recv_sock = None

    def __enter__(self):
        self.start()
        return self

    def __exit__(self, *exc):
        self.stop()

    # ---------------------------------------------------------- avatar config

    def _avatar_incomplete(self) -> bool:
        # No avatar yet, or one resolved without any parameters
        avatar = self.avatar
        return avatar is None or not avatar.parameters

    def _next_avatar_generation(self) -> int:
        with self._lock:
            self._avatar_generation += 1
            return self._avatar_generation

    def _set_avatar(self, info: AvatarInfo | None) -> None:
        # Rebuild both directions of the switch, including a return to the default addresses after VRChat exits.
        # Caller holds the lock. The latest frame also supplies any newly relevant native endpoints.
        self.avatar = info
        if self._last_tracking is not None and self._last_tracking.eye_channels is not None:
            # A preset may have changed since the last send tick. The new avatar never received
            # those channels, so skip their final neutral message, too.
            channels = self._last_tracking.eye_channels
            self._release_channels(
                name
                for name in (*self._values, *self._bool_values)
                if (channel := eye_channel(name)) and channel not in channels
            )
        self._slots.clear()
        for name in self._values:
            self._resolve_one(name)
        self._bool_slots.clear()
        for name in self._bool_values:
            self._resolve_one_bool(name)
        for address in (*_NATIVE_EYES, FACE_V1_ADDRESS):
            slot = self._direct.get(address)
            if slot is not None and slot.tracking:
                del self._direct[address]
        self._native_gaze_ok = info is None or native_gaze_relevant(info.parameters)
        self._native_lids_ok = info is None or native_eyelids_relevant(info.parameters)
        if info is None:
            self._full_face_osc = None
        self._set_full_face(
            self._full_face_osc if self._full_face_osc is not None else bool(info and info.full_face_tracking)
        )
        self._pending_tracking = self._last_tracking
        self._wake.set()

    def _disconnect(self, endpoint, generation: int) -> None:
        with self._lock:
            if self._oscquery_endpoint != endpoint or self._avatar_generation != generation:
                return
            self._oscquery_endpoint = None
            if self.avatar is not None:
                self._set_avatar(None)
                logger.info("VRChat OSCQuery disconnected. Sending VRCFT v1 and v2 parameters.")

    def _resolve_avatar(
        self, avatar_id: str = "", retry: bool = False, generation: int | None = None, *, candidate=None
    ) -> None:
        # Fetch the current avatar's parameter list and rebuild all slots
        if generation is None:
            generation = self._avatar_generation
        info = None
        endpoint = candidate or self._oscquery_endpoint
        if endpoint is not None:
            info = fetch_avatar_oscquery(*endpoint)
            if info is not None and not (info.id or info.parameters or info.full_face_tracking is not None):
                info = None  # A stale service advertisement or an unrelated HTTP response is not an avatar.
            if info is None:
                if candidate is not None:
                    # A stale mDNS advertisement cannot displace an avatar resolved from live OSC and disk.
                    return
                self._disconnect(endpoint, generation)
            elif avatar_id and info.id and avatar_id != info.id:
                # A just-received /avatar/change can beat the OSCQuery tree update.
                info = AvatarInfo(avatar_id)
        # The OSCQuery tree names the avatar even when it lists no parameters
        lookup_id = avatar_id or (info.id if info is not None else "")
        if (info is None or not info.parameters) and lookup_id:
            disk = load_avatar_config(lookup_id)
            if disk is not None:
                if info is not None and disk.full_face_tracking is None:
                    disk.full_face_tracking = info.full_face_tracking
                info = disk
        if info is None:
            # An unknown change must not keep driving the last avatar's addresses.
            if avatar_id:
                self._disconnect(None, generation)
            return
        if avatar_id and not info.id:
            info.id = avatar_id
        if retry and not info.parameters:
            current = self.avatar
            if current is not None and current.id == info.id:
                return  # still nothing to resolve; the next retry looks again

        with self._lock:
            if generation != self._avatar_generation:
                return
            if candidate is not None:
                self._oscquery_endpoint = candidate
            self._set_avatar(info)
            resolved = sum(1 for s in self._slots.values() if s)
            native = [name for name, on in (("gaze", self._native_gaze_ok), ("eyelids", self._native_lids_ok)) if on]

        # Which route the eyes take is the first thing to know when an avatar does not move: its own parameters
        logger.info(
            "Avatar %s (%s): %d avatar params, %d/%d VRCFT params matched; VRChat native eye tracking (/tracking/eye/*) %s",
            info.id or "?",
            info.name or "?",
            len(info.parameters),
            resolved,
            len(self._values),
            f"sent for {' and '.join(native)}: the avatar has no parameters for them"
            if native
            else "not sent: the avatar has its own eye parameters",
        )
        if self.on_avatar_change:
            try:
                self.on_avatar_change(info)
            except Exception:
                logger.exception("on_avatar_change callback failed")

    def _resolve_one(self, name: str) -> None:
        # Build output slots for one logical param (caller holds the lock)
        self._active_dirty = True
        if self.avatar is not None:
            slots = resolve_slots(name, self.avatar.parameters, self.bool_threshold)
            if name in LEGACY_NO_BINARY:
                slots = [s for s in slots if not s.binary]
            self._slots[name] = slots
        elif name in _LEGACY_FLOATS:
            self._slots[name] = [FloatSlot(DEFAULT_PREFIX + name)]
        elif name in _V2_FLOATS:
            self._slots[name] = [FloatSlot(prefix + name) for prefix in _V2_PREFIXES]
        else:
            self._slots[name] = []

    def _resolve_one_bool(self, name: str) -> None:
        # Build slots for one raw-bool param (caller holds the lock)
        self._active_dirty = True
        slots = []
        if self.avatar is not None:
            pattern = suffix_regex(name)
            slots = [
                _RawBoolSlot(p.address) for p in self.avatar.parameters if p.type is bool and pattern.search(p.address)
            ]
        elif name in _DEFAULT_BOOLS:
            slots = [_RawBoolSlot(DEFAULT_PREFIX + name)]
        self._bool_slots[name] = slots

    # ---------------------------------------------------------------- threads

    def _log_throttled(self, key: str, msg: str, *args, exc_info=False) -> None:
        # logger.error at most once per LOG_THROTTLE_S per key
        now = time.monotonic()
        last, suppressed = self._log_state.get(key, (None, 0))
        if last is not None and now - last < LOG_THROTTLE_S:
            self._log_state[key] = (last, suppressed + 1)
            return
        if suppressed:
            msg += " (%d similar suppressed)"
            args = (*args, suppressed)
        logger.error(msg, *args, exc_info=exc_info)
        self._log_state[key] = (now, 0)

    def _emit(self, messages: list, slot: OutputSlot, value) -> None:
        # Encode one slot's value if changed
        try:
            wire = slot.update(value)
            if wire is not None:
                args = wire if isinstance(wire, tuple) else (wire,)
                messages.append(osc.encode_message(slot.address, args, slot.encoded_address))
        except Exception:
            self._log_throttled("encode", "Failed to encode %s=%r", slot.address, value, exc_info=True)

    def _collect_messages(self) -> list:
        messages = []
        with self._lock:
            data, self._pending_tracking = self._pending_tracking, None
        # The pipeline runs outside the lock
        frame = self._compute_tracking(data) if data is not None else None
        with self._lock:
            release = self._apply_tracking(frame, data.eye_channels) if frame is not None else None
            if self.force_relevant:
                for name, value in self._values.items():
                    # VRCFT's forceRelevant: default address, raw float
                    slot = self._force_slots.get(name)
                    if slot is None:
                        slot = self._force_slots[name] = FloatSlot(DEFAULT_PREFIX + name)
                    self._emit(messages, slot, value)
                for name, value in self._bool_values.items():
                    slot = self._force_slots.get(name)
                    if slot is None:
                        slot = self._force_slots[name] = _RawBoolSlot(DEFAULT_PREFIX + name)
                    self._emit(messages, slot, value)
            else:
                if self._active_dirty:
                    self._active_slots = [(name, slots) for name, slots in self._slots.items() if slots]
                    self._active_bool_slots = [(name, slots) for name, slots in self._bool_slots.items() if slots]
                    self._active_dirty = False
                values = self._values
                for name, slots in self._active_slots:
                    value = values[name]
                    bits = self._binary_values.get(name, value)
                    for slot in slots:
                        self._emit(messages, slot, bits if slot.binary else value)
                bool_values = self._bool_values
                for name, slots in self._active_bool_slots:
                    value = bool_values[name]
                    for slot in slots:
                        self._emit(messages, slot, value)
            for slot in self._direct.values():
                if slot.pending is None:
                    continue
                self._emit(messages, slot, slot.pending)
            if release:
                self._release_channels(release)
        return messages

    def _send_loop(self) -> None:
        last_tick = float("-inf")
        while self._running:
            # Send as soon as a frame arrives instead of on a fixed timer
            woke = self._wake.wait(IDLE_TICK_S)
            delay = last_tick + self.interval - time.monotonic()
            if delay > 0:
                time.sleep(delay)
            if not self._running:
                return
            # Clear before collecting: a frame arriving mid-collect wakes the next tick
            self._wake.clear()
            if woke:
                last_tick = time.monotonic()
            try:
                messages = self._collect_messages()
                sock = self._send_sock
                if messages and sock is not None:
                    last_tick = time.monotonic()
                    try:
                        for bundle in osc.pack_bundles(messages):
                            sock.sendto(bundle, (self.send_host, self.send_port))
                    except OSError as exc:
                        if self._running:  # not just stop() closing the socket
                            self._log_throttled(
                                "sendto",
                                "OSC send to %s:%s failed: %s",
                                self.send_host,
                                self.send_port,
                                exc,
                            )
            except Exception:
                # Never let one bad frame end avatar output for the session
                self._log_throttled("send-loop", "pyvrcft send loop error", exc_info=True)

    def _recv_loop(self) -> None:
        while self._running:
            try:
                data, _ = self._recv_sock.recvfrom(4096)
            except socket.timeout:
                continue
            except OSError:
                return
            if not self._running:
                return  # stop()'s wake-up packet
            try:
                for address, args in osc.parse(data):
                    self._dispatch(address, args)
            except Exception:
                # Malformed packets or a failing avatar lookup must not end avatar-change detection
                self._log_throttled("recv", "Failed to handle OSC packet", exc_info=True)

    def notify_avatar_change(self, avatar_id: str) -> None:
        # /avatar/change caught by EyeTrackVR's own OSC receiver
        # Forget the old avatar's face flag now, not in the thread
        self._reset_full_face()
        # Set before the thread starts, so a poll that sees the new id now skips it
        self._pending_change_id = avatar_id
        generation = self._next_avatar_generation()
        threading.Thread(
            target=self._forwarded_avatar_change,
            args=(avatar_id, generation),
            daemon=True,
            name="pyvrcft-avatar",
        ).start()

    def _forwarded_avatar_change(self, avatar_id: str, generation: int) -> None:
        try:
            self._dispatch("/avatar/change", [avatar_id], reset_face=False, generation=generation)
        finally:
            if self._pending_change_id == avatar_id:
                self._pending_change_id = None

    def notify_full_face_tracking(self, value: bool) -> None:
        # /avatar/avatarfullfacetracking caught by EyeTrackVR's own receiver
        self._dispatch(FULL_FACE_ADDRESS, [value])

    def _set_full_face(self, value: bool) -> None:
        # Gate /tracking/face/v1 (caller holds the lock)
        if value != self._native_face_ok:
            # Drop the slot either way: closing stops the stale payload
            self._direct.pop(FACE_V1_ADDRESS, None)
        self._native_face_ok = value

    def _reset_full_face(self) -> None:
        with self._lock:
            self._full_face_osc = None
            self._set_full_face(False)

    def _dispatch(self, address: str, args: list, reset_face: bool = True, generation: int | None = None) -> None:
        if address == "/avatar/change" and args and isinstance(args[0], str):
            if reset_face:
                self._reset_full_face()
            if generation is None:
                generation = self._next_avatar_generation()
            self._resolve_avatar(args[0], generation=generation)
        elif address == FULL_FACE_ADDRESS and args and isinstance(args[0], bool):
            with self._lock:
                if self._full_face_osc != args[0]:
                    logger.info("Avatar native face tracking: %s", args[0])
                self._full_face_osc = args[0]
                if self.avatar is None:
                    # This VRChat-specific OSC signal can arrive before avatar discovery.
                    self._set_avatar(AvatarInfo())
                else:
                    self._set_full_face(args[0])
        elif address == "/vrcft/settings/forceRelevant" and args and isinstance(args[0], bool):
            self.force_relevant = args[0]
        if self.on_message:
            try:
                self.on_message(address, args)
            except Exception:
                logger.exception("on_message callback failed")

    def _discover_loop(self, stop: threading.Event) -> None:
        # Find VRChat's OSCQuery server so we can resolve the avatar even if we started after it loaded
        polled_id = None  # last avatar id seen by polling
        retry = DISCOVERY_RETRY_S
        while not stop.is_set():
            endpoint = self._oscquery_endpoint
            if endpoint is not None:
                if self._avatar_incomplete():
                    # Nothing resolved yet, or VRChat listed the avatar without parameters
                    self._resolve_avatar(retry=True)
                    stop.wait(AVATAR_POLL_S)
                else:
                    # With a fixed receive port, only check occasionally that VRChat is still there.
                    if stop.wait(AVATAR_POLL_S if self._poll_avatar else HEARTBEAT_S):
                        return
                    if self._oscquery_endpoint == endpoint:
                        polled_id = self._poll_avatar_change(endpoint, polled_id, stop)
                continue
            endpoint = mdns.discover_vrchat_oscquery(timeout=1.0)
            if stop.is_set():
                return
            if endpoint is not None:
                self._resolve_avatar(candidate=endpoint)
                if self._oscquery_endpoint is not None:
                    polled_id = None
                    retry = DISCOVERY_RETRY_S
            if self._oscquery_endpoint is None:
                # No VRChat is a normal use case. An incoming /avatar/change still works during backoff.
                stop.wait(retry)
                retry = min(retry * 2, DISCOVERY_MAX_S)

    def _poll_avatar_change(self, endpoint, polled_id, stop: threading.Event):
        # One OSCQuery avatar-id poll; re-resolves when the id changed
        generation = self._avatar_generation
        avatar_id = fetch_avatar_id_oscquery(*endpoint)
        if stop.is_set() or generation != self._avatar_generation:
            return polled_id
        if avatar_id is None:
            self._disconnect(endpoint, generation)
            return None
        if not avatar_id or (avatar_id == polled_id and self.avatar is not None and self.avatar.id == avatar_id):
            return polled_id
        if avatar_id == self._pending_change_id:
            # A forwarded /avatar/change is resolving this one; look again next poll in case that fails
            return polled_id
        current = self.avatar
        if current is None or getattr(current, "id", None) != avatar_id:
            # Same path as a received /avatar/change (resets the face flag too)
            self._dispatch("/avatar/change", [avatar_id])
        return avatar_id
