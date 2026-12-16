"""VRCFTClient sends face and eye tracking to VRChat using VRCFT's
Unified Expressions parameter namespace, without the VRCFT app.

    ft = VRCFTClient()
    ft.start()
    ft.set("EyeLeftX", -0.2)   # resolves to e.g. /avatar/parameters/FT/v2/EyeLeftX
    ft.set("JawOpen", 0.4)     # float / bool / binary bits, per the avatar
    ...
    ft.stop()

Behavior mirrors VRCFT:
  * sends only changed values, packed into OSC bundles, to :9000 as soon as
    new tracking arrives, at most ~100 Hz
  * listens on :9001 for /avatar/change and re-resolves parameters
  * avatar params come from VRChat's OSCQuery endpoint (mDNS-discovered)
    or, failing that, VRChat's avatar config JSON on disk
  * honors /vrcft/settings/forceRelevant
  * also sends VRChat's native /tracking/face/v1 payload to avatars that
    report /avatar/avatarfullfacetracking (SDK face tracking, no FT params)
"""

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

# Minimum seconds between repeats of the same background-thread error. The send
# loop ticks at ~100 Hz, so a persistent sendto failure would otherwise log
# a full traceback every ~10 ms.
LOG_THROTTLE_S = 5.0

# With nothing new to send, the send loop still ticks this often so values
# re-resolved for a new avatar (or toggled forceRelevant) go out.
IDLE_TICK_S = 0.1

# Without a receive socket there is no /avatar/change; poll OSCQuery's
# /avatar/change node this often instead (one small local HTTP GET).
AVATAR_POLL_S = 3.0


class _DirectSlot(OutputSlot):
    """Fixed-address, always-relevant message (VRChat native endpoints
    like /tracking/eye/LeftRightPitchYaw). Value may be a tuple."""

    __slots__ = ("pending",)

    def __init__(self, address: str):
        super().__init__(address)
        self.pending = None

    def encode(self, value):
        return value


class _RawBoolSlot(OutputSlot):
    """Bool sent as-is (VRCFT's plain BaseParam<bool>, e.g. EyeTrackingActive
    unlike the EParam bool variant, with no threshold inversion)."""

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
    ):
        self.send_host = send_host
        self.send_port = send_port
        self.recv_port = recv_port
        self.interval = 1.0 / rate
        self.use_oscquery = use_oscquery
        self.force_relevant = force_relevant
        self.bool_threshold = bool_threshold
        # Send /tracking/face/v1 to avatars that accept it. Every payload
        # carries all keys, so turn this off when another app (e.g. a lip
        # tracker) already sends it, or the two overwrite each other.
        self.native_face = native_face

        # Callbacks (assign your own)
        self.on_avatar_change = None  # fn(AvatarInfo)
        self.on_message = None  # fn(address, args) for every received OSC message

        self.avatar: AvatarInfo | None = None

        self._values: dict[str, float] = {}  # logical name -> value
        self._slots: dict[str, list[OutputSlot]] = {}  # logical name -> outputs
        # Names whose bit params encode another value than their float param
        # (legacy *EyeLidExpanded*, see compute_legacy_lid_bits).
        self._binary_values: dict[str, float] = {}
        self._bool_values: dict[str, bool] = {}  # raw-bool params (see set_bool)
        self._bool_slots: dict[str, list[OutputSlot]] = {}
        self._force_slots: dict[str, OutputSlot] = {}  # forceRelevant defaults
        self._direct: dict[str, _DirectSlot] = {}  # raw address -> slot
        self._active_slots: list[tuple[str, list[OutputSlot]]] = []
        self._active_bool_slots: list[tuple[str, list[OutputSlot]]] = []
        self._active_dirty = False
        self._avatar_generation = 0
        # Native /tracking/eye/* endpoints default to relevant until an
        # avatar config says the avatar has its own FT eye params.
        self._native_gaze_ok = True
        self._native_lids_ok = True
        # /tracking/face/v1 stays off until VRChat says the avatar takes it.
        # _full_face_osc is the OSC-reported value for the current avatar,
        # which wins over the (possibly stale) OSCQuery snapshot.
        self._native_face_ok = False
        self._full_face_osc: bool | None = None
        self._lock = threading.Lock()
        # Latest frame from update_tracking(), computed once per send tick
        # (None = nothing new). _wake starts a tick early; see _send_loop.
        self._pending_tracking: UnifiedTrackingData | None = None
        self._wake = threading.Event()
        # start() sets this when nothing receives /avatar/change here: the
        # port could not be bound, or recv_port 0 (another receiver owns it).
        self._poll_avatar = False
        # Avatar id a forwarded /avatar/change is resolving right now; polling
        # leaves it alone so one switch is not fetched twice.
        self._pending_change_id: str | None = None

        self._oscquery_endpoint = None  # (host, port) of VRChat's HTTP server
        self._running = False
        # Wakes the discovery thread's waits on stop(); a new one per start().
        self._stop_event = threading.Event()
        self._threads: list[threading.Thread] = []
        self._send_sock: socket.socket | None = None
        self._recv_sock: socket.socket | None = None
        self._log_state: dict[str, tuple[float, int]] = {}  # key -> (last, suppressed)

    # ------------------------------------------------------------- public API

    def set(self, name: str, value: float, v2: bool = True) -> None:
        """Set a VRCFT parameter by its Unified Expressions name.

        "JawOpen" -> logical param "v2/JawOpen" (pass v2=False for legacy
        v1 names like "LeftEyeLidExpandedSqueeze"). The library resolves the
        avatar's actual address/encoding; unsupported params are just held.
        """
        key = name if (not v2 or name.startswith(V2_PREFIX)) else V2_PREFIX + name
        value = float(value)
        with self._lock:
            if math.isfinite(value):
                self._binary_values.pop(key, None)  # an explicit value drives every form
            self._store_value(key, value)
        self._wake.set()

    def _store_value(self, key: str, value: float) -> None:
        """Hold one logical value (caller holds the lock)."""
        if not math.isfinite(value):
            # Hold the last good value rather than forwarding NaN/inf (one bad
            # tracking frame should not glitch or wedge the avatar).
            return
        new = key not in self._values
        self._values[key] = value
        if new:
            self._resolve_one(key)

    def set_many(self, values: dict, v2: bool = True) -> None:
        """Set several UE params at once: ft.set_many({"JawOpen": 0.3, ...})"""
        for name, value in values.items():
            self.set(name, value, v2=v2)

    def set_bool(self, name: str, value: bool) -> None:
        """Set a plain bool param sent as-is (e.g. "EyeTrackingActive").
        Unlike set(), no v2/ prefix and no threshold conversion."""
        with self._lock:
            self._store_bool(name, value)
        self._wake.set()

    def _store_bool(self, name: str, value: bool) -> None:
        """Caller holds the lock."""
        new = name not in self._bool_values
        self._bool_values[name] = bool(value)
        if new:
            self._resolve_one_bool(name)

    def update_tracking(self, data: UnifiedTrackingData) -> None:
        """Feed one frame of raw tracking data through VRCFT's full
        expression pipeline: computes every v2 base/simple/combined/head
        parameter, the legacy v1 (SRanipal-era) eye parameters for older
        avatars, the native /tracking/eye/* endpoints (only when the avatar
        has no FT eye params, like VRCFT), VRChat's native /tracking/face/v1
        payload (only when the avatar reports full face tracking), and the
        *TrackingActive status bools.

        The v2, v1, and native outputs are all emitted every frame; the client
        resolves each against the current avatar and only what the avatar
        declares reaches the wire, so a v2 avatar, a legacy v1 avatar, and an
        avatar with no FT params at all (native eye tracking) are each driven
        correctly from the same tracking frame.

        Only the latest frame is kept: the pipeline runs once per send tick
        (_collect_messages), not once per call. EyeTrackVR calls this for every
        eye and brow message, several times per send tick."""
        snapshot = data.snapshot()
        with self._lock:
            self._pending_tracking = snapshot
        self._wake.set()

    def _compute_tracking(self, data: UnifiedTrackingData):
        """Run the expression pipeline for one frame (no lock held)."""
        params, native = compute_outputs(data, face_v1=self.native_face and self._native_face_ok)
        # Legacy v1 eye params (bare names, no "v2/" prefix) for older avatars.
        legacy = compute_legacy_outputs(data)
        # The bits and toggles of its packed eyelids; bools are sent as-is.
        lid_bits, bools = compute_legacy_lid_bits(data)
        if data.eye_tracking_active is not None:
            bools["EyeTrackingActive"] = data.eye_tracking_active
        if data.expression_tracking_active is not None:
            bools["ExpressionTrackingActive"] = data.expression_tracking_active
            bools["LipTrackingActive"] = data.expression_tracking_active
        return params, legacy, lid_bits, native, bools

    def _apply_tracking(self, frame) -> None:
        """Store a computed frame (caller holds the lock)."""
        params, legacy, lid_bits, native, bools = frame
        for key, value in params.items():
            self._store_value(key, float(value))
        for key, value in legacy.items():
            self._store_value(key, float(value))
        self._binary_values.update(lid_bits)
        if self._native_gaze_ok:
            self._store_direct("/tracking/eye/LeftRightPitchYaw", native["/tracking/eye/LeftRightPitchYaw"])
        if self._native_lids_ok:
            self._store_direct("/tracking/eye/EyesClosedAmount", native["/tracking/eye/EyesClosedAmount"])
        # The gate may have opened since _compute_tracking skipped the payload.
        if self.native_face and self._native_face_ok and FACE_V1_ADDRESS in native:
            self._store_direct(FACE_V1_ADDRESS, native[FACE_V1_ADDRESS])
        for name, value in bools.items():
            self._store_bool(name, value)

    def send_direct(self, address: str, *values) -> None:
        """Queue a message to an absolute OSC address, always sent (deduped).
        e.g. ft.send_direct("/tracking/eye/EyesClosedAmount", 0.1)"""
        with self._lock:
            self._store_direct(address, tuple(values))
        self._wake.set()

    def _store_direct(self, address: str, values: tuple) -> None:
        """Caller holds the lock."""
        if not is_finite_value(values):
            return  # keep the previous pending value; see set()
        slot = self._direct.get(address)
        if slot is None:
            slot = self._direct[address] = _DirectSlot(address)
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
        # The discovery thread polls for avatar changes in these cases. Port 0
        # binds fine but nobody sends to it: EyeTrackVR's own receiver owns the
        # real port and forwards /avatar/change (notify_avatar_change), and
        # polling covers any switch that forwarding misses.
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
            # Wake the receive thread now rather than at its 0.5 s timeout.
            try:
                self._send_sock.sendto(b"", self._recv_sock.getsockname())
            except OSError:
                pass
        for t in self._threads:
            # The mDNS thread may be inside a query (up to 3 s) that cannot be cut
            # short; it is a daemon that exits once that returns, so do not wait on it.
            # stop() runs on the GUI thread when OSC settings change.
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
        """No avatar yet, or one resolved without any parameters."""
        avatar = self.avatar
        return avatar is None or not avatar.parameters

    def _next_avatar_generation(self) -> int:
        with self._lock:
            self._avatar_generation += 1
            return self._avatar_generation

    def _resolve_avatar(self, avatar_id: str = "", retry: bool = False, generation: int | None = None) -> None:
        """Fetch the current avatar's parameter list and rebuild all slots.

        retry: a periodic re-fetch for an incomplete avatar; when it still finds
        the same avatar without parameters nothing is rebuilt or logged."""
        if generation is None:
            generation = self._avatar_generation
        info = None
        endpoint = self._oscquery_endpoint
        if endpoint is not None:
            info = fetch_avatar_oscquery(*endpoint)
            if info is None and self._oscquery_endpoint == endpoint:
                # VRChat quit or restarted on a new port: let discovery find it again.
                logger.info("VRChat OSCQuery at http://%s:%d stopped answering", *endpoint)
                self._oscquery_endpoint = None
        # The OSCQuery tree names the avatar even when it lists no parameters
        # (e.g. VRChat still loading it), so the disk config is tried for that
        # id too, not only for an id from /avatar/change.
        lookup_id = avatar_id or (info.id if info is not None else "")
        if (info is None or not info.parameters) and lookup_id:
            disk = load_avatar_config(lookup_id)
            if disk is not None:
                if info is not None and disk.full_face_tracking is None:
                    disk.full_face_tracking = info.full_face_tracking
                info = disk
        if info is None:
            logger.warning(
                "Could not resolve avatar config for %r (no OSCQuery endpoint "
                "and no disk config). Parameters stay unresolved.",
                avatar_id or "<unknown>",
            )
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
            self.avatar = info
            self._slots.clear()
            for name in self._values:
                self._resolve_one(name)
            self._bool_slots.clear()
            for name in self._bool_values:
                self._resolve_one_bool(name)
            self._native_gaze_ok = native_gaze_relevant(info.parameters)
            self._native_lids_ok = native_eyelids_relevant(info.parameters)
            if self._full_face_osc is None and info.full_face_tracking is not None:
                self._set_full_face(info.full_face_tracking)
            resolved = sum(1 for s in self._slots.values() if s)
            native = [name for name, on in (("gaze", self._native_gaze_ok), ("eyelids", self._native_lids_ok)) if on]
        self._wake.set()  # new slots: send the held values now

        # Which route the eyes take is the first thing to know when an avatar
        # does not move: its own parameters, or VRChat's native eye tracking.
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
        """Build output slots for one logical param (caller holds the lock)."""
        self._active_dirty = True
        if self.avatar is not None:
            slots = resolve_slots(name, self.avatar.parameters, self.bool_threshold)
            if name in LEGACY_NO_BINARY:
                slots = [s for s in slots if not s.binary]
            self._slots[name] = slots
        else:
            self._slots[name] = []

    def _resolve_one_bool(self, name: str) -> None:
        """Build slots for one raw-bool param (caller holds the lock)."""
        self._active_dirty = True
        slots = []
        if self.avatar is not None:
            pattern = suffix_regex(name)
            slots = [
                _RawBoolSlot(p.address) for p in self.avatar.parameters if p.type is bool and pattern.search(p.address)
            ]
        self._bool_slots[name] = slots

    # ---------------------------------------------------------------- threads

    def _log_throttled(self, key: str, msg: str, *args, exc_info=False) -> None:
        """logger.error at most once per LOG_THROTTLE_S per key."""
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
        """Encode one slot's value if changed. A bad value only skips this
        slot; it never escapes into (and kills) the send thread."""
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
        # The pipeline runs outside the lock, then everything it produced is
        # stored and emitted under a single acquisition.
        frame = self._compute_tracking(data) if data is not None else None
        with self._lock:
            if frame is not None:
                self._apply_tracking(frame)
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
        return messages

    def _send_loop(self) -> None:
        last_tick = float("-inf")
        while self._running:
            # Send as soon as a frame arrives instead of on a fixed timer (which
            # added ~half an interval of latency), but never sooner than
            # `interval` after the last woken tick, so a burst of updates
            # (even ones that dedupe to nothing) cannot exceed the old fixed
            # rate. The timeout keeps idle ticks going.
            woke = self._wake.wait(IDLE_TICK_S)
            delay = last_tick + self.interval - time.monotonic()
            if delay > 0:
                time.sleep(delay)
            if not self._running:
                return
            # Clear before collecting: a frame arriving mid-collect wakes the next tick.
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
                # Never let one bad frame end avatar output for the session.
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
                # Malformed packets or a failing avatar lookup must not end
                # avatar-change detection.
                self._log_throttled("recv", "Failed to handle OSC packet", exc_info=True)

    def notify_avatar_change(self, avatar_id: str) -> None:
        """/avatar/change caught by EyeTrackVR's own OSC receiver. Resolving
        fetches the avatar over HTTP, so keep it off the caller's thread."""
        # Forget the old avatar's face flag now, not in the thread: VRChat sends
        # avatarfullfacetracking right after /avatar/change, and it may be
        # notified before the thread gets to run.
        self._reset_full_face()
        # Set before the thread starts, so a poll that sees the new id now skips it.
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
        """/avatar/avatarfullfacetracking caught by EyeTrackVR's own receiver."""
        self._dispatch(FULL_FACE_ADDRESS, [value])

    def _set_full_face(self, value: bool) -> None:
        """Gate /tracking/face/v1 (caller holds the lock)."""
        if value != self._native_face_ok:
            # Drop the slot either way: closing stops the stale payload, and
            # reopening resends the next frame even if it is unchanged.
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
                self._full_face_osc = args[0]
                self._set_full_face(args[0])
            logger.info("Avatar native face tracking: %s", args[0])
        elif address == "/vrcft/settings/forceRelevant" and args and isinstance(args[0], bool):
            self.force_relevant = args[0]
        if self.on_message:
            try:
                self.on_message(address, args)
            except Exception:
                logger.exception("on_message callback failed")

    def _discover_loop(self, stop: threading.Event) -> None:
        """Find VRChat's OSCQuery server so we can resolve the avatar even if
        we started after it loaded (no /avatar/change to catch). Runs until
        stop: a failed avatar fetch forgets the endpoint, and it is found again.

        Without a receive socket (port taken by another app) it also polls the
        endpoint for avatar changes, which would otherwise go unnoticed."""
        polled_id = None  # last avatar id seen by polling
        reported_missing = False  # the "not found" warning goes out once per start
        while not stop.is_set():
            endpoint = self._oscquery_endpoint
            if endpoint is not None:
                if self._avatar_incomplete():
                    # Nothing resolved yet, or VRChat listed the avatar without
                    # parameters: fetch again instead of latching an empty avatar.
                    # This also picks up an avatar switch, so no poll is needed.
                    self._resolve_avatar(retry=True)
                    stop.wait(AVATAR_POLL_S)
                elif self._poll_avatar:
                    polled_id = self._poll_avatar_change(endpoint, polled_id, stop)
                    stop.wait(AVATAR_POLL_S)
                else:
                    stop.wait(1.0)
                continue
            endpoint = mdns.discover_vrchat_oscquery(timeout=3.0)
            if stop.is_set():
                return
            if endpoint is not None:
                self._oscquery_endpoint = endpoint
                logger.info("Found VRChat OSCQuery at http://%s:%d", *endpoint)
                if self.avatar is None:
                    self._resolve_avatar()
            if self._oscquery_endpoint is None:
                if not reported_missing and self.avatar is None:
                    # Without an avatar no Unified Expressions param resolves, so
                    # only the native /tracking/eye/* endpoints reach VRChat. Say
                    # so once: this state used to be silent in the log.
                    reported_missing = True
                    logger.warning(
                        "VRChat OSCQuery not found over mDNS (VRChat not running yet, OSC off, "
                        "or mDNS blocked). Avatar parameters stay unknown until it is found or "
                        "VRChat reports an avatar change; until then only VRChat native eye "
                        "tracking (/tracking/eye/*) is sent, no face tracking parameters."
                    )
                # VRChat may not be running yet; keep retrying.
                stop.wait(10.0)

    def _poll_avatar_change(self, endpoint, polled_id, stop: threading.Event):
        """One OSCQuery avatar-id poll; re-resolves when the id changed.
        Returns the id to compare the next poll against."""
        avatar_id = fetch_avatar_id_oscquery(*endpoint)
        if stop.is_set():
            return polled_id
        if avatar_id is None:
            if self._oscquery_endpoint == endpoint:
                # Same as a failed full fetch: let discovery find VRChat again.
                logger.info("VRChat OSCQuery at http://%s:%d stopped answering", *endpoint)
                self._oscquery_endpoint = None
            return None
        if not avatar_id or avatar_id == polled_id:
            return polled_id
        if avatar_id == self._pending_change_id:
            # A forwarded /avatar/change is resolving this one; look again next
            # poll in case that fails.
            return polled_id
        current = self.avatar
        if current is None or getattr(current, "id", None) != avatar_id:
            # Same path as a received /avatar/change (resets the face flag too).
            self._dispatch("/avatar/change", [avatar_id])
        return avatar_id
