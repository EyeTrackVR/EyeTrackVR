"""
------------------------------------------------------------------------------------------------------

                                               ,@@@@@@
                                            @@@@@@@@@@@            @@@
                                          @@@@@@@@@@@@      @@@@@@@@@@@
                                        @@@@@@@@@@@@@   @@@@@@@@@@@@@@
                                      @@@@@@@/         ,@@@@@@@@@@@@@
                                         /@@@@@@@@@@@@@@@  @@@@@@@@
                                    @@@@@@@@@@@@@@@@@@@@@@@@ @@@@@
                                @@@@@@@@                @@@@@
                              ,@@@                        @@@@&
                                             @@@@@@.       @@@@
                                   @@@     @@@@@@@@@/      @@@@@
                                   ,@@@.     @@@@@@((@     @@@@(
                                   //@@@        ,,  @@@@  @@@@@
                                   @@@(                @@@@@@@
                                   @@@  @          @@@@@@@@#
                                       @@@@@@@@@@@@@@@@@
                                      @@@@@@@@@@@@@(

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
------------------------------------------------------------------------------------------------------
"""

import logging
import cv2
import numpy as np
import queue
import serial
import serial.tools.list_ports
import threading
import time
from config import EyeTrackCameraConfig, EyeTrackSettingsConfig
from enum import Enum
import sys
from camera_enum import (
    is_uvc_named_source,
    parse_uvc_named_source,
    format_uvc_named_source,
    resolve_uvc_address_to_index,
    invalidate_uvc_camera_cache,
    claim_uvc_address,
    release_uvc_claim,
    serial_port_key,
    uvc_source_present,
)
from frame_eye import frame_eye_service, frame_source_eye, is_frame_capture_source
import quest_link
from quest_link import is_quest_source
import quest_stream
from quest_stream import is_quest_stream_source
from http_mjpeg import open_mjpeg
from psvr2_toolkit import Psvr2Reader, is_psvr2_source

WAIT_TIME = 0.1
# Wireless trackers that lose power or Wi-Fi send no TCP reset: give up after these.
_NETWORK_CAPTURE_TIMEOUTS = [cv2.CAP_PROP_OPEN_TIMEOUT_MSEC, 5000, cv2.CAP_PROP_READ_TIMEOUT_MSEC, 5000]
logger = logging.getLogger(__name__)


class CameraState(Enum):
    CONNECTING = 0
    CONNECTED = 1
    DISCONNECTED = 2


def is_serial_capture_source(addr: str) -> bool:
    """
    Returns True if the capture source address is a serial port. udev's
    /dev/serial/by-id/... links count even while unplugged (the link is gone
    then), and other /dev paths count when they resolve to one, e.g. a custom
    /dev/eyeleft rule.
    """
    prefixes = ("COM", "/dev/cu", "/dev/tty", "/dev/serial/")  # Windows, macOS, Linux
    if addr.startswith(prefixes):
        return True
    return addr.startswith("/dev/") and serial_port_key(addr).startswith(prefixes)


def is_http_capture_source(addr: str) -> bool:
    """Returns True if the capture source is an http(s) URL. HTTP sources go through
    cv2.VideoCapture (which has a battle-tested FFmpeg-backed MJPEG parser) but we
    flag them here so get_cv2_camera_picture can pick a compressed-byte proxy for
    the bandwidth readout instead of the decoded pixel rate."""
    s = addr.strip().lower()
    return s.startswith("http://") or s.startswith("https://")


# Cap local-file decode rate so files do not run faster than real time.
_FAST_CAPTURE_MAX_FPS = 120.0
_FAST_CAPTURE_MIN_INTERVAL = 1.0 / _FAST_CAPTURE_MAX_FPS
# Reconnect backoff for network sources (seconds). Each failed reopen blocks the
# capture thread in native cv2 for up to the open-timeout, so retries are spaced with
# an exponential backoff (min..max) instead of hammering a dead host every loop tick,
# which would peg the thread and starve the UI of the GIL.
_NETWORK_RECONNECT_BACKOFF_MIN = 0.5
_NETWORK_RECONNECT_BACKOFF_MAX = 5.0
# Failed HTTP opens in a row before http_mjpeg tries the address, and how often after.
_HTTP_FALLBACK_AFTER = 2
_HTTP_FALLBACK_EVERY = 6
# A USB camera "won't open next to the other one" only after this many failed
# opens in a row over this long, each with the other camera streaming throughout.
_USB_CONFLICT_FAILURES = 3
_USB_CONFLICT_SECONDS = 10.0
# A camera with no frame for this long does not count as streaming.
_USB_STREAM_FRESH_S = 2.0
# Cameras delivering USB frames right now, by id(camera).
_uvc_streams: "dict[int, Camera]" = {}
_uvc_streams_lock = threading.Lock()
# If no JPEG EOI arrives within this many buffered bytes, assume a desync and
# discard the buffer. Prevents unbounded memory growth when the firmware
# sends malformed or truncated frames (cable noise, firmware hang).
_SERIAL_MAX_BUFFER_BYTES = 256 * 1024  # 256 KB ≈ 6 × 40 KB frames
_CV_FILE_VIDEO_EXTENSIONS = (
    ".mp4",
    ".avi",
    ".mkv",
    ".mov",
    ".webm",
    ".m4v",
    ".wmv",
    ".flv",
    ".mpeg",
    ".mpg",
    ".m2v",
    ".3gp",
)


def is_local_file_video_capture_source(capture_source) -> bool:
    """True for local video file paths (by extension). UVC indices, HTTP URLs,
    serial ports, and empty/None are all False."""
    if capture_source is None:
        return False
    if isinstance(capture_source, int):
        return False
    s = str(capture_source).strip()
    if not s:
        return False
    sl = s.lower()
    return any(sl.endswith(ext) for ext in _CV_FILE_VIDEO_EXTENSIONS)


class Camera:
    def __init__(
        self,
        config: EyeTrackCameraConfig,
        settings: EyeTrackSettingsConfig,
        camera_index: int,
        cancellation_event: "threading.Event",
        capture_event: "threading.Event",
        camera_status_outgoing: "queue.Queue[CameraState]",
        camera_output_outgoing: "queue.Queue(maxsize=20)",
    ):

        self.camera_status = CameraState.CONNECTING
        self.config = config
        self.settings = settings
        self.camera_index = camera_index
        self.camera_address = config.capture_source
        self.camera_status_outgoing = camera_status_outgoing
        self.camera_output_outgoing = camera_output_outgoing
        self._extra_output_queues: tuple[queue.Queue, ...] = ()
        self._extra_output_lock = threading.Lock()
        self.capture_event = capture_event
        self.cancellation_event = cancellation_event
        self.current_capture_source = config.capture_source
        self.cv2_camera: "cv2.VideoCapture" = None
        self._file_video_source_cache: tuple[object, bool] | None = None

        self.serial_connection = None
        self.frame_number = 0
        self.fps = 0.0
        self.bps = 0.0
        self.buffer = b""
        # last_frame_time == 0.0 is a "no prior frame" sentinel: the next frame seeds
        # timing without contributing a delta. Keeps the first frame after connect /
        # reconnect / source-change from feeding a multi-second gap into the fps MA.
        self.last_frame_time = 0.0
        self.fl: list[float] = []
        self._last_cv_cap_frame_time = 0.0
        self.error_message = "Capture source {} not found, retrying..."
        # monotonic deadline: don't call resolve_uvc_address_to_index until after this time.
        # Set when the camera is confirmed absent from the enum list; cleared on read failure
        # so a glitch → reconnect cycle doesn't wait unnecessarily.
        self._uvc_not_found_backoff = 0.0
        # Resolved device address currently claimed in the sibling-exclusion registry.
        self._claimed_uvc_address: str | None = None
        # True when the resolver rebound this camera's uvc:name@address source to a
        # fresh device address (replug / new USB port) and rewrote config.capture_source
        # in place. The GUI widget polls this, persists the config to disk once frames
        # are flowing, and clears it; no user re-selection needed.
        self.uvc_rebind_pending = False
        # Monotonic deadline for the "not found, retrying" log; throttled to once per 5 s
        # so the log isn't flooded during the 3-second UVC backoff window.
        self._retry_log_backoff: float = 0.0
        # Monotonic deadline for the serial "Failed to connect" log (same 5 s throttle).
        self._serial_fail_log_backoff: float = 0.0
        # Network (HTTP) reconnect backoff: monotonic deadline before the next reopen
        # attempt, and the current (exponentially growing) delay used to set it.
        self._network_reconnect_backoff: float = 0.0
        self._network_reconnect_delay: float = 0.0
        # HTTP attempts in a row that gave no picture (see _try_http_fallback).
        self._http_failures = 0
        self._http_awaiting_first = False
        # This USB camera keeps failing to open while the other one streams. Read by
        # the GUI for its status text; see _track_uvc_attempt.
        self.usb_conflict = False
        self._uvc_attempt_started: float | None = None
        self._uvc_open_source = None
        self._uvc_stream_since = 0.0
        self._uvc_failures = 0
        self._uvc_failing_since = 0.0
        self._uvc_frame_size: tuple[int, int] | None = None
        self._uvc_try_mjpg = False
        # Steam Frame built-in eye camera (frame://left|right): which eye this
        # thread is subscribed to on the shared frame_eye_service, and the last
        # frame sequence number it consumed.
        self._frame_eye: str | None = None
        self._frame_eye_seq = 0
        # PSVR2 Toolkit source (psvr2://): this thread's reader while it is in use.
        self._psvr2: Psvr2Reader | None = None

    def __del__(self):
        if self.serial_connection is not None:
            self.serial_connection.close()

    def set_output_queue(self, camera_output_outgoing: "queue.Queue"):
        self.camera_output_outgoing = camera_output_outgoing

    def set_extra_output_queues(self, queues: list["queue.Queue"] | None) -> None:
        """Duplicate each captured frame into these queues (BGR numpy frames). Used for dual-eye same physical camera."""
        with self._extra_output_lock:
            self._extra_output_queues = tuple(queues) if queues else ()

    def add_extra_output_queue(self, q: "queue.Queue") -> None:
        with self._extra_output_lock:
            if q not in self._extra_output_queues:
                self._extra_output_queues = (*self._extra_output_queues, q)

    def remove_extra_output_queue(self, q: "queue.Queue") -> None:
        with self._extra_output_lock:
            if q in self._extra_output_queues:
                self._extra_output_queues = tuple(x for x in self._extra_output_queues if x is not q)

    def _is_local_file_video_cached(self, capture_source) -> bool:
        key = capture_source
        if self._file_video_source_cache is not None and self._file_video_source_cache[0] == key:
            return self._file_video_source_cache[1]
        v = is_local_file_video_capture_source(capture_source)
        self._file_video_source_cache = (key, v)
        return v

    def _release_cv2_camera(self) -> None:
        with _uvc_streams_lock:
            _uvc_streams.pop(id(self), None)
        cam = self.cv2_camera
        if cam is not None:
            try:
                cam.release()
            except Exception:
                logger.debug("Releasing the camera failed", exc_info=True)
            self.cv2_camera = None
        if self._claimed_uvc_address is not None:
            release_uvc_claim(id(self))
            self._claimed_uvc_address = None

    def _close_serial_connection(self) -> None:
        conn = self.serial_connection
        if conn is None:
            return
        try:
            if conn.is_open:
                conn.close()
        except Exception:
            logger.debug("Closing the serial connection failed", exc_info=True)
        self.serial_connection = None
        self.buffer = b""

    def _close_frame_eye(self) -> None:
        if self._frame_eye is not None:
            self._frame_eye = None
            frame_eye_service.unsubscribe()

    def _close_psvr2(self) -> None:
        reader, self._psvr2 = self._psvr2, None
        if reader is not None:
            reader.close()

    @property
    def psvr2_problem(self) -> str:
        """Why the PSVR2 source has no picture (psvr2_toolkit), else ""."""
        reader = self._psvr2
        return reader.problem if reader is not None else ""

    def _open_frame_eye(self, source) -> None:
        self._close_frame_eye()
        self.current_capture_source = source
        eye = frame_source_eye(str(source))
        if eye is None:
            logger.warning("Unknown Steam Frame eye camera source %r (use frame://left or frame://right)", source)
            self.camera_status = CameraState.DISCONNECTED
            return
        frame_eye_service.subscribe()
        self._frame_eye = eye
        self._frame_eye_seq = 0
        self.camera_status = CameraState.CONNECTING

    def _reset_frame_stats(self) -> None:
        """Clear fps / bps moving-average state. Called on source change so the readouts
        don't blend the old source's rate with the new source's frame timing."""
        self.fl = []
        self.last_frame_time = 0.0
        self.fps = 0.0
        self.bps = 0.0
        self.frame_number = 0

    def _reset_network_reconnect_backoff(self) -> None:
        """Clear the network reconnect backoff. Called on a successful connect and on
        source change so a fresh source starts retrying immediately."""
        self._network_reconnect_backoff = 0.0
        self._network_reconnect_delay = 0.0

    @staticmethod
    def _fourcc_name(value: float) -> str:
        """Turn OpenCV's numeric FOURCC property into a readable log value."""
        try:
            code = int(value)
            name = "".join(chr((code >> (8 * i)) & 0xFF) for i in range(4))
            return name if all(32 <= ord(c) < 127 for c in name) else str(code)
        except (TypeError, ValueError, OverflowError):
            return str(value)

    def _negotiate_uvc_profile(self, cam) -> None:
        """Ask for MJPG: compressed, it needs far less USB bandwidth than the YUY2
        DirectShow commonly picks. A driver may reject it; capture then stays
        usable in the driver's own format.

        Do not set CAP_PROP_FPS: on DirectShow that restarts the stream in the
        first format OpenCV knows, which undoes MJPG on a camera that also has
        YUY2. The camera runs at the driver's default rate for the format.
        """
        try:
            requested_fourcc = cv2.VideoWriter_fourcc(*"MJPG")
            fourcc_ok = cam.set(cv2.CAP_PROP_FOURCC, requested_fourcc)
            actual_fourcc = Camera._fourcc_name(cam.get(cv2.CAP_PROP_FOURCC))
            actual_width = cam.get(cv2.CAP_PROP_FRAME_WIDTH)
            actual_height = cam.get(cv2.CAP_PROP_FRAME_HEIGHT)
            actual_fps = cam.get(cv2.CAP_PROP_FPS)
            logger.info(
                "UVC profile: %sx%s @ %s fps, format=%s (MJPG accepted=%s)",
                int(actual_width),
                int(actual_height),
                actual_fps,
                actual_fourcc,
                fourcc_ok,
            )
        except Exception as exc:
            # Profile negotiation is an optimization, never a reason to reject
            # a camera that the backend already opened successfully.
            logger.warning("Could not request MJPG from the USB camera: %s", exc)

    def _open_uvc_as_mjpg(self, cam, index: int) -> None:
        """Open a Windows camera in compressed MJPG from the start, so it asks for
        less USB bandwidth. The normal open starts in the driver's default format
        first, which is the part that fails beside a busy camera. Keeps the
        driver's frame rate: changing it would restart the stream as YUY2."""
        width, height = self._uvc_frame_size or self._sibling_frame_size() or (640, 480)
        cam.open(
            index,
            cv2.CAP_DSHOW,
            [
                cv2.CAP_PROP_FRAME_WIDTH,
                width,
                cv2.CAP_PROP_FRAME_HEIGHT,
                height,
                cv2.CAP_PROP_FOURCC,
                cv2.VideoWriter_fourcc(*"MJPG"),
            ],
        )
        if cam.isOpened():
            logger.info(
                "Opened USB camera %s beside the other one: %sx%s, format=%s",
                index,
                int(cam.get(cv2.CAP_PROP_FRAME_WIDTH)),
                int(cam.get(cv2.CAP_PROP_FRAME_HEIGHT)),
                self._fourcc_name(cam.get(cv2.CAP_PROP_FOURCC)),
            )

    def _streaming_siblings(self) -> "list[Camera]":
        now = time.monotonic()
        with _uvc_streams_lock:
            others = [c for c in _uvc_streams.values() if c is not self]
        return [
            c
            for c in others
            if now - c.last_frame_time < _USB_STREAM_FRESH_S and c._uvc_open_source != self._uvc_open_source
        ]

    def _sibling_frame_size(self) -> tuple[int, int] | None:
        return next((c._uvc_frame_size for c in self._streaming_siblings() if c._uvc_frame_size), None)

    def _reset_usb_conflict(self) -> None:
        self.usb_conflict = False
        self._uvc_attempt_started = None
        self._uvc_failures = 0
        self._uvc_try_mjpg = False

    def _track_uvc_attempt(self) -> None:
        """Judge the USB open made in this loop, once its first read is done.

        Sets usb_conflict only for a connected camera that failed several times
        in a row while the other camera streamed through every attempt. Two
        cameras that both work never get here with a failure."""
        started = self._uvc_attempt_started
        if started is None:
            return
        self._uvc_attempt_started = None
        now = time.monotonic()
        if self.camera_status != CameraState.DISCONNECTED:
            self._reset_usb_conflict()
            self._uvc_stream_since = now
            with _uvc_streams_lock:
                _uvc_streams[id(self)] = self
            return
        if not any(c._uvc_stream_since <= started for c in self._streaming_siblings()):
            self._reset_usb_conflict()
            return
        if self._uvc_failures == 0:
            self._uvc_failing_since = started
        self._uvc_failures += 1
        if self._uvc_failures < _USB_CONFLICT_FAILURES or now - self._uvc_failing_since < _USB_CONFLICT_SECONDS:
            return
        # Listing devices can disturb a running camera: check at 3, 6, 12... failures.
        rounds, rest = divmod(self._uvc_failures, _USB_CONFLICT_FAILURES)
        if rest == 0 and rounds & (rounds - 1) == 0:
            present = uvc_source_present(self._uvc_open_source)
            if present and not self.usb_conflict:
                logger.warning(
                    "USB camera %s is connected but failed to open %s times while the other camera was running. "
                    "The USB connection may not have room for both, or another app may be using it.",
                    self._uvc_open_source,
                    self._uvc_failures,
                )
            self.usb_conflict = present
        # Every other attempt asks for MJPG; the rest stay normal opens.
        self._uvc_try_mjpg = self.usb_conflict and not self._uvc_try_mjpg

    def _try_http_fallback(self, source) -> bool:
        """Count a failed HTTP attempt. Now and then, try the address with the plain
        reader: True when that works and is now the open camera, else log why not."""
        self._http_failures += 1
        since = self._http_failures - _HTTP_FALLBACK_AFTER
        if since < 0 or since % _HTTP_FALLBACK_EVERY or self.cancellation_event.is_set():
            return False
        # A server with room for one client must see the failed connection close first.
        self._release_cv2_camera()
        capture, problem = open_mjpeg(str(source))
        if capture is None:
            logger.warning("Could not open %s: %s", source, problem)
            return False
        logger.info("FFmpeg could not read %s; using the plain MJPEG reader", source)
        self.cv2_camera = capture
        self.camera_status = CameraState.CONNECTING
        return True

    def _bump_network_reconnect_backoff(self) -> None:
        """Grow the network reconnect backoff (exponential, capped at
        _NETWORK_RECONNECT_BACKOFF_MAX) after a failed HTTP open so a permanently
        offline cam doesn't peg the capture thread in back-to-back blocking opens."""
        if self._network_reconnect_delay <= 0.0:
            self._network_reconnect_delay = _NETWORK_RECONNECT_BACKOFF_MIN
        else:
            self._network_reconnect_delay = min(self._network_reconnect_delay * 2.0, _NETWORK_RECONNECT_BACKOFF_MAX)
        self._network_reconnect_backoff = time.monotonic() + self._network_reconnect_delay

    def _update_frame_rate(self, frame_bytes: int) -> None:
        """Update fps / bps moving averages for the most recently received frame.

        ``frame_bytes`` is the best available byte-count for this frame:
          - Serial path: ``len(jpeg)``, true compressed bytes on the UART wire.
          - cv2 sources: ``image.nbytes`` pre-resize, decoded pixel bytes, since
                         OpenCV does not expose the compressed source size.

        The first call after a reset / reconnect only seeds ``last_frame_time`` and
        does NOT contribute an fps sample, which avoids polluting the MA with a
        multi-second gap between camera init and the first frame.
        """
        current_time = time.monotonic()
        if self.last_frame_time > 0.0:
            delta = current_time - self.last_frame_time
            if delta > 0:
                current_fps = 1.0 / delta
                if len(self.fl) < 60:
                    self.fl.append(current_fps)
                else:
                    self.fl.pop(0)
                    self.fl.append(current_fps)
                self.fps = sum(self.fl) / len(self.fl)
                self.bps = frame_bytes * self.fps
        self.last_frame_time = current_time

    def run(self):
        while True:
            if self.cancellation_event.is_set():
                logger.info("Exiting capture thread")
                # Release ALL backends regardless of which one is active, since we may be mid-
                # transition between them. Guarded against None so early shutdown doesn't crash.
                # The reconnect waits below never return directly: they continue here, so a
                # stop during one still releases the capture handle and the UVC claim.
                self._release_cv2_camera()
                self._close_serial_connection()
                self._close_frame_eye()
                self._close_psvr2()
                self._reset_usb_conflict()
                return
            # If things aren't open, retry until they are. Don't let read requests come in any earlier
            # than this, otherwise we can deadlock ourselves.
            new_source = self.config.capture_source
            if new_source is not None and new_source != "":
                source_changed = new_source != self.current_capture_source
                addr = str(new_source)
                if source_changed:
                    self._reset_usb_conflict()
                    self._uvc_frame_size = None
                    self._http_failures = 0
                if is_psvr2_source(addr):
                    # One picture with both eyes; Bigscreen mode gives each eye its half.
                    if source_changed or self._psvr2 is None:
                        self._release_cv2_camera()
                        self._close_serial_connection()
                        self._close_frame_eye()
                        self._close_psvr2()
                        self._reset_frame_stats()
                        self.current_capture_source = new_source
                        self.camera_status = CameraState.CONNECTING
                        self._psvr2 = Psvr2Reader()
                    item = self._psvr2.read(0.25, self.cancellation_event)
                    if item is None:
                        if self._psvr2.problem:
                            self.camera_status = CameraState.DISCONNECTED
                            self.last_frame_time = 0.0
                        continue
                    gray, capture_ts = item
                    self.camera_status = CameraState.CONNECTED
                    self._update_frame_rate(gray.nbytes)
                    self.frame_number += 1
                    self.push_image_to_queue(
                        cv2.cvtColor(gray, cv2.COLOR_GRAY2BGR), self.frame_number, self.fps, capture_ts
                    )
                    continue
                self._close_psvr2()
                if is_quest_source(addr):
                    # The Quest runs the model and sends its passes (quest_link): no pictures here.
                    if source_changed:
                        self._release_cv2_camera()
                        self._close_serial_connection()
                        self._close_frame_eye()
                        self._reset_frame_stats()
                        self.current_capture_source = new_source
                        self._quest_seq = None
                    # One blank frame per pass ticks the tracker, which takes the
                    # pass itself from quest_next.
                    quest_pass = quest_link.wait_pass(getattr(self, "_quest_seq", None), 0.25)
                    if quest_pass is None:
                        self.camera_status = CameraState.CONNECTING
                        continue
                    self._quest_seq = quest_pass.seq
                    self.camera_status = CameraState.CONNECTED
                    self._update_frame_rate(0)
                    self.frame_number += 1
                    self.push_image_to_queue(quest_link.BLANK_FRAME, self.frame_number, self.fps, quest_pass.ts)
                    continue
                if is_quest_stream_source(addr):
                    # The Quest's own cameras, over quest_stream's one connection for both eyes.
                    if source_changed:
                        self._release_cv2_camera()
                        self._close_serial_connection()
                        self._close_frame_eye()
                        self._reset_frame_stats()
                        self.current_capture_source = new_source
                        self._quest_stream_count = None
                    item = quest_stream.latest(
                        quest_stream.stream_side(addr), getattr(self, "_quest_stream_count", None), 0.25
                    )
                    if item is None:
                        self.camera_status = CameraState.CONNECTING
                        continue
                    jpeg, self._quest_stream_count, capture_ts = item
                    gray = cv2.imdecode(np.frombuffer(jpeg, dtype=np.uint8), cv2.IMREAD_GRAYSCALE)
                    if gray is None:
                        continue
                    self.camera_status = CameraState.CONNECTED
                    self._update_frame_rate(len(jpeg))
                    self.frame_number += 1
                    # The Quest's capture time: both eyes keep their real spacing (see quest_stream).
                    self.push_image_to_queue(
                        cv2.cvtColor(gray, cv2.COLOR_GRAY2BGR), self.frame_number, self.fps, capture_ts
                    )
                    continue
                if is_frame_capture_source(addr):
                    # The shared Frame eye service reconnects on its own; this
                    # thread only (re)subscribes when the source changes.
                    if source_changed or (self._frame_eye is None and frame_source_eye(addr) is not None):
                        self._release_cv2_camera()
                        self._close_serial_connection()
                        self._reset_frame_stats()
                        self._open_frame_eye(new_source)
                elif is_serial_capture_source(addr):
                    # Switching to serial from any other backend: release their handles.
                    if source_changed:
                        self._release_cv2_camera()
                        self._close_frame_eye()
                        self._reset_frame_stats()
                    if (
                        self.serial_connection is None
                        or self.camera_status == CameraState.DISCONNECTED
                        or source_changed
                    ):
                        self.current_capture_source = new_source
                        self.start_serial_connection(new_source)
                        if self.camera_status == CameraState.DISCONNECTED:
                            # Port absent or busy: without this wait the loop re-scans
                            # comports() thousands of times a second and pegs a core.
                            self.cancellation_event.wait(WAIT_TIME)
                            continue
                else:
                    # Switching to cv2 (local UVC / HTTP MJPEG / file) from any other backend.
                    if source_changed:
                        self._close_serial_connection()
                        self._close_frame_eye()
                        self._reset_frame_stats()
                        self._reset_network_reconnect_backoff()
                    if (
                        self.cv2_camera is None
                        or not self.cv2_camera.isOpened()
                        or self.camera_status == CameraState.DISCONNECTED
                        or source_changed
                    ):
                        _is_network_source = is_http_capture_source(addr)
                        # Space out reconnect attempts to a dropped network cam. Each
                        # failed reopen blocks this thread in native cv2 (open-timeout +
                        # a possible mDNS lookup), so without a backoff a permanently
                        # offline ETVR.local pegs the thread in back-to-back multi-second
                        # opens and starves the Tk UI of the GIL: the lag/hang users see.
                        if (
                            _is_network_source
                            and not source_changed
                            and time.monotonic() < self._network_reconnect_backoff
                        ):
                            self.camera_status = CameraState.DISCONNECTED
                            self.cancellation_event.wait(WAIT_TIME)
                            continue
                        _now_log = time.monotonic()
                        if source_changed or _now_log >= self._retry_log_backoff:
                            logger.info(self.error_message.format(new_source))
                            self._retry_log_backoff = _now_log + 5.0
                        # Give camera firmware time to settle before retrying the backend open.
                        if self.cancellation_event.wait(WAIT_TIME):
                            continue
                        # Release any previously opened handle before replacing it, otherwise we
                        # leak OS resources and can block the new open on busy backends (DSHOW/MSMF).
                        self._release_cv2_camera()
                        self._file_video_source_cache = None
                        self.current_capture_source = new_source
                        # Resolve uvc:Name@Address before opening: cv2.VideoCapture
                        # doesn't understand the uvc: prefix. Linux keeps the stable
                        # /dev path; Windows/macOS use the resolved integer index.
                        open_source = new_source
                        if isinstance(new_source, str) and is_uvc_named_source(new_source):
                            _name, _addr = parse_uvc_named_source(new_source)
                            # Skip the (potentially expensive) enumeration until the backoff
                            # expires. This prevents two camera threads from hammering
                            # DirectShow every ~100 ms when the device is absent, which
                            # competes with active cv2 DSHOW handles on the other camera.
                            if time.monotonic() < self._uvc_not_found_backoff:
                                self.camera_status = CameraState.DISCONNECTED
                                self.cancellation_event.wait(WAIT_TIME)
                                continue
                            _result = resolve_uvc_address_to_index(_name, _addr, owner_id=id(self))
                            if _result is None:
                                logger.info(
                                    "UVC camera '%s' not found (not connected?), retrying...",
                                    _name,
                                )
                                self.camera_status = CameraState.DISCONNECTED
                                self._reset_usb_conflict()  # not connected: another problem
                                # Back off for the same duration as the enum cache TTL so
                                # we don't trigger a new pygrabber scan on every loop tick.
                                self._uvc_not_found_backoff = time.monotonic() + 3.0
                                # A stale list may be what missed it (camera replugged
                                # since the scan): let the retry re-enumerate.
                                invalidate_uvc_camera_cache()
                                self.cancellation_event.wait(WAIT_TIME)
                                continue
                            _idx, _resolved_addr = _result
                            # Claim this address immediately so that sibling camera threads
                            # (same name, different stored address) can exclude it when
                            # doing their own fallback resolution.
                            if self._claimed_uvc_address != _resolved_addr:
                                if self._claimed_uvc_address is not None:
                                    release_uvc_claim(id(self))
                                self._claimed_uvc_address = _resolved_addr
                                claim_uvc_address(id(self), _resolved_addr)
                            # The device moved (replug / new USB port): the resolver
                            # rebound by name to a fresh address. Rewrite the stored
                            # source in place so the fix survives restarts without the
                            # user re-selecting. Skip index:N fallback addresses (not
                            # stable, would discard a real DeviceID). current_capture_source
                            # is updated together with config so the next loop tick doesn't
                            # see a "source change" and needlessly reopen the camera. The
                            # equality check guards against clobbering a source the user
                            # changed in the GUI while we were resolving.
                            if (
                                _resolved_addr != _addr
                                and not _resolved_addr.startswith("index:")
                                and self.config.capture_source == new_source
                            ):
                                _canonical = format_uvc_named_source(_name, _resolved_addr)
                                self.config.capture_source = _canonical
                                self.current_capture_source = _canonical
                                self.uvc_rebind_pending = True
                                logger.info(
                                    "UVC '%s': updated stored address '%s' -> '%s' (will persist once frames arrive).",
                                    _name,
                                    _addr,
                                    _resolved_addr,
                                )
                            if sys.platform.startswith("linux") and _resolved_addr.startswith("/dev/"):
                                open_source = _resolved_addr
                            else:
                                open_source = _idx
                        cam = cv2.VideoCapture()
                        self.cv2_camera = cam
                        # On Windows, use DSHOW explicitly for integer UVC indices.
                        # CAP_ANY tries obsensor/MSMF first, which probes all indices
                        # (causing log spam and ~1 s delay) and is less stable for plain
                        # UVC cams than DSHOW. CAP_ANY is kept for HTTP and file sources.
                        if sys.platform == "win32" and isinstance(open_source, int):
                            _backend = cv2.CAP_DSHOW
                        elif (
                            sys.platform.startswith("linux")
                            and isinstance(open_source, str)
                            and open_source.startswith("/dev/")
                        ):
                            _backend = cv2.CAP_V4L2
                        else:
                            _backend = cv2.CAP_ANY
                        is_uvc = isinstance(open_source, int) or (
                            sys.platform.startswith("linux")
                            and isinstance(open_source, str)
                            and open_source.startswith("/dev/")
                        )
                        use_mjpg = is_uvc and self._uvc_try_mjpg and _backend == cv2.CAP_DSHOW
                        if is_uvc:
                            self._uvc_open_source = open_source
                            self._uvc_attempt_started = time.monotonic()
                        # https://github.com/opencv/opencv/blob/4.8.0/modules/videoio/include/opencv2/videoio.hpp#L803
                        try:
                            opened, open_started = False, time.monotonic()
                            if _is_network_source:
                                self._http_awaiting_first = True
                                # Bounded connect and read: OpenCV's default is 30 s, during
                                # which this thread can't see a cancel or start its backoff.
                                opened = cam.open(open_source, cv2.CAP_FFMPEG, _NETWORK_CAPTURE_TIMEOUTS)
                            if use_mjpg:
                                self._open_uvc_as_mjpg(cam, open_source)
                            # Not for a network open that timed out: that would wait again.
                            elif not opened and time.monotonic() - open_started < 1.0:
                                cam.open(open_source, _backend)
                        except cv2.error as e:
                            logger.warning("Failed to open capture source %s: %s", new_source, e)
                            self.camera_status = CameraState.DISCONNECTED
                            self._release_cv2_camera()
                            if _is_network_source:
                                self._bump_network_reconnect_backoff()
                            self.cancellation_event.wait(WAIT_TIME)
                            continue
                        if is_uvc and cam.isOpened() and not use_mjpg:
                            self._negotiate_uvc_profile(cam)
                        # A network open can return without raising yet still not be
                        # connected (dead host / timed-out mDNS). Treat that as a failed
                        # attempt so the backoff applies instead of spinning on reopen.
                        if _is_network_source and not cam.isOpened() and self._try_http_fallback(new_source):
                            cam = self.cv2_camera
                        if _is_network_source and not cam.isOpened():
                            self.camera_status = CameraState.DISCONNECTED
                            self._release_cv2_camera()
                            self._bump_network_reconnect_backoff()
                            self.cancellation_event.wait(WAIT_TIME)
                            continue
                        # A failed UVC open may mean the cached list is stale (device
                        # moved): re-enumerate on the next try. Not after a successful
                        # open, which would make the other eye's resolve run the slow
                        # OS enumeration (PowerShell / system_profiler) a second time.
                        if cam.isOpened():
                            # Leave DISCONNECTED now that the open succeeded. The Camera
                            # outlives restarts and source changes, so it can still carry
                            # DISCONNECTED from an earlier source (e.g. the default
                            # ETVR-*.local URLs before switching to a Bigscreen UVC cam).
                            # The read below only promotes a non-DISCONNECTED status to
                            # CONNECTED, so without this every loop reopened the camera
                            # after one frame: very low fps and endless "reconnecting".
                            self.camera_status = CameraState.CONNECTING
                        else:
                            invalidate_uvc_camera_cache()
            else:
                # We don't have a capture source to try yet, wait for one to show up in the GUI.
                # Release any lingering handles so swapping "no source" then "new source" works cleanly.
                self._release_cv2_camera()
                self._close_serial_connection()
                self._close_frame_eye()
                self._close_psvr2()
                self.current_capture_source = None
                self.camera_status = CameraState.DISCONNECTED
                self.cancellation_event.wait(WAIT_TIME)
                continue
            if self.config.capture_source is not None:
                addr = str(self.current_capture_source)
                owns_status = False
                if self._frame_eye is not None:
                    self.get_frame_eye_picture(True)
                    owns_status = True
                elif is_frame_capture_source(addr):
                    # Bad frame:// address; already logged, wait for a fix in the GUI.
                    self.cancellation_event.wait(WAIT_TIME)
                    continue
                elif is_serial_capture_source(addr):
                    self.get_serial_camera_picture(True)
                else:
                    self.get_cv2_camera_picture(True)
                    self._track_uvc_attempt()
                if self.camera_status != CameraState.DISCONNECTED:
                    if not owns_status:
                        self.camera_status = CameraState.CONNECTED
                    self._retry_log_backoff = 0.0
                    self._reset_network_reconnect_backoff()

    def get_cv2_camera_picture(self, should_push):
        if self.cv2_camera is None or not self.cv2_camera.isOpened():
            self.camera_status = CameraState.DISCONNECTED
            return
        try:
            is_file_video = self._is_local_file_video_cached(self.current_capture_source)
            is_http = is_http_capture_source(str(self.current_capture_source))
            # Live HTTP and UVC cameras are paced entirely by OpenCV/the source.
            throttle_source = is_file_video
            if should_push and throttle_source:
                # Local files still need a fast-path cap.
                now = time.monotonic()
                last = self._last_cv_cap_frame_time
                if last > 0.0:
                    wait = _FAST_CAPTURE_MIN_INTERVAL - (now - last)
                    if wait > 0:
                        time.sleep(wait)

            ret, image = self.cv2_camera.read()
            if not ret or image is None:
                # Rewinding is useful only for local video files. Seeking a live
                # UVC/V4L2 stream during recovery can itself stall the device.
                if is_file_video:
                    self.cv2_camera.set(cv2.CAP_PROP_POS_FRAMES, 0)
                raise RuntimeError("Problem while getting frame")
            frame_bytes = image.nbytes
            height, width = image.shape[:2]
            self._uvc_frame_size = (int(width), int(height))
            self._http_failures = 0
            self._http_awaiting_first = False
            if int(width) > 680:
                aspect_ratio = float(width) / float(height)
                new_height = int(680 / aspect_ratio)
                image = cv2.resize(image, (680, new_height))
            if should_push and throttle_source:
                self._last_cv_cap_frame_time = time.monotonic()
            if is_http or not is_file_video:
                # Live streams have no meaningful seek position. Avoid asking
                # their backend for CAP_PROP_POS_FRAMES on every frame and
                # maintain a lightweight local sequence number instead.
                self.frame_number += 1
                frame_number = self.frame_number
            else:
                frame_number = self.cv2_camera.get(cv2.CAP_PROP_POS_FRAMES)
            self._update_frame_rate(frame_bytes)

            if should_push:
                self.push_image_to_queue(image, frame_number, self.fps)
        except Exception as exc:
            is_http = is_http_capture_source(str(self.current_capture_source))
            if is_http:
                logger.warning(
                    "HTTP capture source problem; reconnecting: %s",
                    exc,
                )
            else:
                logger.warning(
                    "Capture source problem, assuming camera disconnected and waiting for reconnect: %s",
                    exc,
                )
            self.camera_status = CameraState.DISCONNECTED
            if is_http and self._http_awaiting_first and self._try_http_fallback(self.current_capture_source):
                return
            # Clear the not-found backoff so we immediately attempt a reconnect rather
            # than waiting up to 3 s: the camera was working moments ago, so it's
            # very likely still present in the DirectShow enum list.
            self._uvc_not_found_backoff = 0.0
            self._last_cv_cap_frame_time = 0.0
            pass

    def get_frame_eye_picture(self, should_push):
        """Next Steam Frame eye image from the shared dsp_service reader. Waits
        briefly so this thread neither spins nor stalls cancellation."""
        item = frame_eye_service.latest(self._frame_eye, self._frame_eye_seq, timeout=0.25)
        if item is None:
            # Connected but quiet is normal while the headset is off the face:
            # SteamVR only runs the eye cameras while it is worn.
            if not frame_eye_service.streaming:
                self.camera_status = CameraState.DISCONNECTED
            elif frame_eye_service.waiting:
                self.camera_status = CameraState.CONNECTING
            return
        gray, seq, capture_ts = item
        self._frame_eye_seq = seq
        self.camera_status = CameraState.CONNECTED
        self._update_frame_rate(gray.nbytes)
        self.frame_number += 1
        if should_push:
            # The rest of the pipeline expects 3-channel BGR like every cv2 source.
            # Pass the reader's capture time: both eyes of a camera pair share it
            # closely, which lets the stereo model run one pass per pair.
            self.push_image_to_queue(cv2.cvtColor(gray, cv2.COLOR_GRAY2BGR), self.frame_number, self.fps, capture_ts)

    def get_next_packet_bounds(self):
        # Non-blocking SOI scan: read only bytes already in the OS buffer.
        # Blocking here lets the hardware buffer fill up and overflow, which
        # corrupts the very frame we're waiting for.
        try:
            waiting = self.serial_connection.in_waiting
        except Exception:
            waiting = 0
        if not isinstance(self.buffer, bytearray):
            self.buffer = bytearray(self.buffer)
        if waiting > 0:
            self.buffer += self.serial_connection.read(min(waiting, 4096))

        beg = self.buffer.find(b"\xff\xd8\xff")
        if beg == -1:
            if len(self.buffer) > _SERIAL_MAX_BUFFER_BYTES:
                logger.warning("Serial buffer overrun without JPEG SOI; discarding.")
                self.buffer = bytearray()
            return -1, -1
        if beg > 0:
            del self.buffer[:beg]
            beg = 0

        # SOI is in hand – now block for the rest of the frame (EOI).
        # A complete frame arrives in well under 100 ms; 2 s is a safety net.
        end = self.buffer.find(b"\xff\xd9")
        deadline = time.monotonic() + 2.0
        while end == -1:
            if self.cancellation_event.is_set() or self.serial_connection is None:
                return -1, -1
            if self.config.capture_source != self.current_capture_source:
                return -1, -1
            if time.monotonic() > deadline:
                logger.warning("Serial: timed out waiting for JPEG EOI; resyncing.")
                self.buffer = bytearray()
                return -1, -1
            try:
                waiting = self.serial_connection.in_waiting
            except Exception:
                waiting = 0
            prev_len = len(self.buffer)
            self.buffer += self.serial_connection.read(max(1, min(waiting, 4096)))
            end = self.buffer.find(b"\xff\xd9", max(0, prev_len - 1))
            if len(self.buffer) > _SERIAL_MAX_BUFFER_BYTES:
                logger.warning("Serial buffer overrun without JPEG EOI; discarding.")
                self.buffer = bytearray()
                return -1, -1
        return beg, end

    def get_next_jpeg_frame(self):
        beg, end = self.get_next_packet_bounds()
        if beg < 0 or end < 0:
            return None
        jpeg = bytes(self.buffer[beg : end + 2])
        del self.buffer[: end + 2]
        return jpeg

    def get_serial_camera_picture(self, should_push):
        conn = self.serial_connection
        if conn is None:
            return
        try:
            waiting = conn.in_waiting
            # Drain stale frames BEFORE parsing so the OS hardware buffer never
            # overflows mid-frame. Half the buffer size (16 KB) is the trigger:
            # at that point we're already ~1 frame behind and catching up is
            # cheaper than corrupting the one we're assembling.
            if waiting >= 16384:
                logger.info("Discarding the serial buffer (%s bytes)", waiting)
                conn.reset_input_buffer()
                self.buffer = b""
                return
            if not waiting and not self.buffer:
                # No serial data yet. Yield for 1 ms instead of spinning:
                # without this the outer run() loop calls in_waiting tens of
                # thousands of times per second between frames, saturating a CPU
                # core and starving the UI event loop via GIL contention.
                self.cancellation_event.wait(0.001)
                return
            jpeg = self.get_next_jpeg_frame()
            if jpeg is None:
                # Partial header or stray bytes buffered with no new data yet:
                # yield briefly instead of spinning on the unchanged buffer.
                if not getattr(conn, "in_waiting", 0):
                    self.cancellation_event.wait(0.001)
                return
            if should_push:
                # cv2.imdecode always returns a 3-channel BGR array (even for
                # grayscale IR cameras), which is exactly what the rest of the
                # pipeline expects. No PIL mode gymnastics needed.
                nparr = np.frombuffer(jpeg, dtype=np.uint8)
                image = cv2.imdecode(nparr, cv2.IMREAD_COLOR)
                if image is None:
                    logger.warning("Frame drop. Corrupted JPEG.")
                    self.buffer = b""
                    return
                # True wire bytes: len(jpeg) is the compressed payload the tracker
                # pushed over UART, so the Mbps readout matches physical link
                # bandwidth instead of decoded-pixel throughput.
                self._update_frame_rate(len(jpeg))
                self.frame_number += 1
                self.push_image_to_queue(image, self.frame_number, self.fps)
        except Exception:
            logger.warning("Serial capture source problem, assuming camera disconnected and waiting for reconnect.")
            self._close_serial_connection()
            self.camera_status = CameraState.DISCONNECTED

    def start_serial_connection(self, port):
        if self.serial_connection is not None and self.serial_connection.is_open:
            if self.serial_connection.port == port:
                self.camera_status = CameraState.CONNECTED
                return
            try:
                self.serial_connection.close()
            except Exception:
                logger.debug("Closing the serial connection failed", exc_info=True)
            self.serial_connection = None
        # Always discard the buffer when opening a fresh connection so stale bytes
        # from a previous session can't produce false JPEG boundaries.
        self.buffer = b""
        # Do not try connecting if no such port i.e. device was unplugged.
        # comports() lists real devices only, so compare symlink-resolved paths.
        key = serial_port_key(port)
        if not any(serial_port_key(p.device) == key for p in serial.tools.list_ports.comports()):
            self.camera_status = CameraState.DISCONNECTED
            return
        try:
            rate = 115200 if sys.platform == "darwin" else 3000000  # Higher baud rate not working on macOS
            # timeout=0.25: read() returns every 250 ms so get_next_packet_bounds()
            # can check cancellation/source-change promptly without blocking forever.
            conn = serial.Serial(
                baudrate=rate,
                port=port,
                xonxoff=False,
                dsrdtr=False,
                rtscts=False,
                timeout=0.25,
            )
            # Flush any garbage queued before we opened the port.
            conn.reset_input_buffer()
            if sys.platform == "win32":
                buffer_size = 32768
                conn.set_buffer_size(rx_size=buffer_size, tx_size=buffer_size)

            logger.info("ETVR Serial Tracker device connected on %s", port)
            self.serial_connection = conn
            self.camera_status = CameraState.CONNECTED
        except Exception:
            # run() retries every WAIT_TIME while the port stays busy: log once per 5 s.
            now = time.monotonic()
            if now >= self._serial_fail_log_backoff:
                logger.info("Failed to connect on %s", port)
                self._serial_fail_log_backoff = now + 5.0
            self.camera_status = CameraState.DISCONNECTED

    def _put_frame_drop_oldest(self, q: "queue.Queue", item: tuple) -> None:
        try:
            q.put_nowait(item)
        except queue.Full:
            try:
                q.get_nowait()
            except queue.Empty:
                pass
            try:
                q.put_nowait(item)
            except queue.Full:
                pass

    def push_image_to_queue(self, image, frame_number, fps, ts=None):
        # If there's backpressure, just yell. We really shouldn't have this unless we start getting
        # some sort of capture event conflict though.
        qsize = self.camera_output_outgoing.qsize()
        if qsize > 1:
            # Once every few seconds: this holds on every frame while the tracker waits
            # for a crop, and per-frame lines push everything else out of the log.
            now = time.monotonic()
            self._backpressure_frames = getattr(self, "_backpressure_frames", 0) + 1
            if now - getattr(self, "_backpressure_logged", -1e9) >= 5.0:
                logger.warning(
                    "Capture queue backpressure of %s (%s frames since last report). "
                    "Check for crash or timing issues in algorithm.",
                    qsize,
                    self._backpressure_frames,
                )
                self._backpressure_logged = now
                self._backpressure_frames = 0
        if ts is None:
            ts = time.perf_counter()
        self._put_frame_drop_oldest(self.camera_output_outgoing, (image, frame_number, fps, ts))
        for extra_q in self._extra_output_queues:
            self._put_frame_drop_oldest(extra_q, (image.copy(), frame_number, fps, ts))
