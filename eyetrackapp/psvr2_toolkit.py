"""The PSVR2's eye cameras through the PSVR2 Toolkit (capture source ``psvr2://``).

The PSVR2 Toolkit (https://github.com/BnuuySolutions/PSVR2Toolkit, MIT) is a
SteamVR driver add-on for Windows. With a jailbroken headset it puts every eye
camera picture into a named shared memory, which this module reads. One picture
holds both eyes side by side, so the source runs in Bigscreen mode with one
camera for both eyes.

Everything that depends on the Toolkit's version is in this file. Written against
v1.0.0-experimental-4 (5ae6934); the layout is the same in experimental-1 to -3
and on main at 07867b4. Releases before 1.0.0 have no picture feed.

  projects/libcustomshare/custom_share_manager.h:11-42   memory layout
  projects/libcustomshare/custom_share_manager.cpp:18    ring write: copy, then counter + 1
  projects/libcustomshare/custom_share_manager.cpp:102   memory name
  projects/psvr2_openvr_driver_ex/driver_hooks/usb_thread_hooks.cpp:16,152   picture header, type 6
  projects/psvr2_toolkit_capi_test/main.cpp:143-189      400x200, 8-bit grey, after a 0x100 header

The memory is read directly and not through the Toolkit's psvr2_toolkit_capi.dll:
that one waits without a timeout on locks the SteamVR driver also takes, creates
the memory when the driver isn't running, can't be closed again, and would have to
be loaded from a path found in a temp file. This reader only opens the memory,
read-only, and takes no lock. It lets go when pictures stop: a handle kept open
would keep the old memory alive for a restarted (perhaps updated) driver.

Nothing in the memory is trusted: offsets come from the constants below, checked
against the mapping's real size, and never from the memory itself.
"""

from __future__ import annotations

import ctypes
import logging
import os
import re
import struct
import sys
import time

import numpy as np

logger = logging.getLogger(__name__)

SOURCE = "psvr2://"
LABEL = "PSVR2 (PSVR2 Toolkit)"  # in the camera lists: product names, not translated

SHARE_NAME = "CUSTOM_SHARE_VRT2_WIN"
GAZE_COUNTER = 0x148  # int after hmd2_gaze_status_t: goes up with each gaze reading
IMAGE_COUNTER = 0x150  # int: pictures written so far
IMAGES = 0x154
SLOTS = 8
SLOT_BYTES = 0x200100
IMAGES_END = IMAGES + SLOTS * SLOT_BYTES

WIDTH, HEIGHT = 400, 200  # both eyes, left eye on the left
HEADER_BYTES = 0x100
PICTURE_BYTES = HEADER_BYTES + WIDTH * HEIGHT
# magic, version, total size, headset time (microseconds), unknown, picture type
HEADER = struct.Struct("<2sHIIIH")
EYE_PICTURE_TYPE = 6

# Why there is no picture; camera_widget has a text for each.
NOT_SUPPORTED = "not_supported"  # not Windows
NO_TOOLKIT = "no_toolkit"
NOT_RUNNING = "not_running"  # SteamVR or the headset is off
BLOCKED = "blocked"
NO_PICTURES = "no_pictures"
INCOMPATIBLE = "incompatible"

_POLL_S = 0.002
_RETRY_S = 1.0
_QUIET_S = 3.0  # no new picture for this long: let go of the memory and start over


def supported() -> bool:
    return sys.platform == "win32"


def is_psvr2_source(source) -> bool:
    return str(source).strip().lower().startswith(SOURCE)


# ---------------------------------------------------------------------------
# Filling the source in for PSVR2 mode
# ---------------------------------------------------------------------------

# Addresses that can't be a PSVR2's camera: the defaults of EyeTrackVR's own Wi-Fi
# trackers, and this PC without a port or path (Baballonia's example address).
_PLACEHOLDER = re.compile(r"(?:https?://)?(?:etvr[\w-]*\.local|127\.0\.0\.1|localhost)/?", re.IGNORECASE)


def is_psvr2_mode(settings) -> bool:
    """The setup wizard's PSVR2 choice: Bigscreen mode with the PSVR model."""
    variant = str(getattr(settings, "gui_model_variant", "") or "").upper()
    return getattr(settings, "gui_setup_mode", None) == "bigscreen" and variant.startswith("PSVR")


def replaceable(source) -> bool:
    """No source, or one nobody chose for a PSVR2. Anything else stays: other
    headsets with both eyes in one picture also use PSVR2 mode."""
    text = "" if source is None else str(source).strip()
    return not text or _PLACEHOLDER.fullmatch(text) is not None


def dropdown_sources() -> dict[str, str]:
    """{label: source} for the camera lists. Always known, so nothing is searched for."""
    return {LABEL: SOURCE} if supported() else {}


def dropdown_labels(settings) -> list[str]:
    """The entries the Tracking page offers: only in PSVR2 mode."""
    return list(dropdown_sources()) if is_psvr2_mode(settings) else []


def wants_autofill(config) -> bool:
    # Bigscreen mode runs on the left source alone.
    return supported() and is_psvr2_mode(config.settings) and replaceable(config.left_eye.capture_source)


def fix_saved_source(config) -> bool:
    """At startup: point a saved PSVR2 setup with no usable source at the Toolkit."""
    source = config.left_eye.capture_source
    if not wants_autofill(config):
        return False
    if source in (None, "") and not getattr(config.settings, "gui_setup_wizard_done", False):
        return False  # the setup wizard opens and fills it in
    logger.info("PSVR2 mode: using the PSVR2 Toolkit's eye cameras instead of %r", source)
    config.left_eye.capture_source = config.right_eye.capture_source = SOURCE
    try:
        config.save()
    except Exception:
        logger.warning("Could not save the PSVR2 camera source", exc_info=True)
    return True


# ---------------------------------------------------------------------------
# The shared memory
# ---------------------------------------------------------------------------

_FILE_MAP_READ = 0x0004
_MEM_COMMIT = 0x1000


class _MemoryInfo(ctypes.Structure):  # MEMORY_BASIC_INFORMATION
    _fields_ = [
        ("BaseAddress", ctypes.c_void_p),
        ("AllocationBase", ctypes.c_void_p),
        ("AllocationProtect", ctypes.c_uint32),
        ("PartitionId", ctypes.c_uint16),
        ("RegionSize", ctypes.c_size_t),
        ("State", ctypes.c_uint32),
        ("Protect", ctypes.c_uint32),
        ("Type", ctypes.c_uint32),
    ]


def _kernel32():
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    k.OpenFileMappingW.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_wchar_p]
    k.OpenFileMappingW.restype = ctypes.c_void_p
    k.MapViewOfFile.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_size_t]
    k.MapViewOfFile.restype = ctypes.c_void_p
    k.VirtualQuery.argtypes = [ctypes.c_void_p, ctypes.POINTER(_MemoryInfo), ctypes.c_size_t]
    k.VirtualQuery.restype = ctypes.c_size_t
    k.UnmapViewOfFile.argtypes = [ctypes.c_void_p]
    k.CloseHandle.argtypes = [ctypes.c_void_p]
    return k


class SharedMemory:
    """Read-only view of an existing named mapping. FileNotFoundError when there
    is none, PermissionError when Windows refuses it, else OSError."""

    def __init__(self, name: str = SHARE_NAME):
        self._address = None
        self._k = _kernel32()
        handle = self._k.OpenFileMappingW(_FILE_MAP_READ, False, name)
        if not handle:
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            self._address = self._k.MapViewOfFile(handle, _FILE_MAP_READ, 0, 0, 0)
            if not self._address:
                raise ctypes.WinError(ctypes.get_last_error())
        finally:
            self._k.CloseHandle(handle)  # the view keeps the memory
        info = _MemoryInfo()
        if (
            not self._k.VirtualQuery(self._address, ctypes.byref(info), ctypes.sizeof(info))
            or info.State != _MEM_COMMIT
        ):
            self.close()
            raise OSError("could not read the size of the shared memory")
        self.size = int(info.RegionSize)

    def read(self, offset: int, count: int) -> bytes:
        if self._address is None or offset < 0 or count < 0 or offset + count > self.size:
            raise ValueError("read outside the shared memory")
        return ctypes.string_at(self._address + offset, count)

    def close(self) -> None:
        if self._address is not None:
            self._k.UnmapViewOfFile(self._address)
            self._address = None

    def __del__(self):
        self.close()


def toolkit_installed() -> bool:
    """The Toolkit's driver writes its folder to a temp file whenever SteamVR
    loads it. Only tells "not installed" from "not running"; nothing is loaded
    from that folder."""
    for temp in {os.environ.get("TMP"), os.environ.get("TEMP")} - {None, ""}:
        try:
            with open(os.path.join(temp, "psvr2tk_capi_path.txt"), "rb") as file:
                folder = os.fsdecode(file.read(1024)).strip()
            # A folder on this PC only: looking at \\server\share would sign in to it.
            if re.match(r"[A-Za-z]:[\\/]", folder) and os.path.isdir(folder):
                return True
        except (OSError, ValueError):
            continue
    return False


def header_problem(raw: bytes) -> str:
    """What is wrong with a picture's header, or ""."""
    magic, version, _total, _time, _unknown, kind = HEADER.unpack_from(raw)
    if magic != b"VI" or kind != EYE_PICTURE_TYPE:
        return f"unknown picture header (magic {magic!r}, version {version}, type {kind})"
    return ""


class Psvr2Reader:
    """The newest eye picture, for one capture thread. Never raises: while there is
    no picture, ``problem`` says why (read by the window) and it keeps trying."""

    def __init__(self, open_memory=SharedMemory, installed=toolkit_installed, is_supported=supported):
        self._open_memory = open_memory
        self._installed = installed
        self._supported = is_supported
        self._memory = None
        self._retry_at = 0.0
        self._seen = 0  # picture counter last looked at
        self._gaze_seen = 0
        self._last_new = 0.0
        self._bad_header = ""
        self._size_noted = False
        self._arriving = False
        self.problem = ""

    def read(self, timeout: float, cancelled):
        """(grey 400x200 picture of both eyes, perf_counter time) or None after
        ``timeout`` seconds or once ``cancelled`` is set."""
        deadline = time.monotonic() + timeout
        while not cancelled.is_set():
            now = time.monotonic()
            if self._memory is None and now >= self._retry_at:
                self._attach(now)
            if self._memory is not None:
                picture = self._newest()
                if picture is not None:
                    return picture
                if time.monotonic() - self._last_new >= _QUIET_S:
                    self._give_up()
            now = time.monotonic()
            if now >= deadline:
                break
            if self._memory is not None:
                time.sleep(_POLL_S)
            else:
                cancelled.wait(max(_POLL_S, min(deadline, self._retry_at) - now))
        return None

    def close(self) -> None:
        memory, self._memory = self._memory, None
        if memory is not None:
            memory.close()

    def _attach(self, now: float) -> None:
        self._retry_at = now + _RETRY_S
        if not self._supported():
            self._report(NOT_SUPPORTED, "the PSVR2 Toolkit runs on Windows only")
            return
        try:
            memory = self._open_memory()
        except FileNotFoundError:
            if self._installed():
                self._report(NOT_RUNNING, "the Toolkit is installed, but its SteamVR driver is not running")
            else:
                self._report(NO_TOOLKIT, "no sign of the Toolkit (version 1.0.0 or newer) on this PC")
            return
        except PermissionError as e:
            self._report(BLOCKED, f"Windows refused its shared memory; is SteamVR running as administrator? ({e})")
            return
        except OSError as e:
            self._report(NOT_RUNNING, f"could not open its shared memory ({e})")
            return
        if memory.size < IMAGES_END:
            size = memory.size
            memory.close()
            self._report(INCOMPATIBLE, f"its shared memory has {size} bytes, at least {IMAGES_END} expected")
            return
        self._memory = memory
        # A picture already there may be old: another app can keep a stopped driver's memory.
        self._seen = self._counter(IMAGE_COUNTER)
        self._gaze_seen = self._counter(GAZE_COUNTER)
        self._last_new = now
        self._bad_header = ""

    def _counter(self, offset: int) -> int:
        return int.from_bytes(self._memory.read(offset, 4), "little")

    def _newest(self):
        count = self._counter(IMAGE_COUNTER)
        if count == self._seen:
            return None
        self._seen = count
        if count == 0:
            return None  # the driver restarted
        raw = self._memory.read(IMAGES + (count - 1) % SLOTS * SLOT_BYTES, PICTURE_BYTES)
        taken_at = time.perf_counter()
        # The driver writes picture N + 8 over picture N, and counts it afterwards.
        if (self._counter(IMAGE_COUNTER) - count) % 2**32 >= SLOTS - 1:
            return None
        self._bad_header = header_problem(raw)
        if self._bad_header:
            return None
        self._last_new = time.monotonic()
        self._gaze_seen = self._counter(GAZE_COUNTER)
        self._note_arriving(raw)
        picture = np.frombuffer(raw, np.uint8, WIDTH * HEIGHT, HEADER_BYTES).reshape(HEIGHT, WIDTH)
        return picture, taken_at

    def _note_arriving(self, raw: bytes) -> None:
        _magic, version, total, *_ = HEADER.unpack_from(raw)
        if not self._arriving:
            logger.info(
                "PSVR2 Toolkit: eye pictures arriving (%s bytes of shared memory, header version %s, picture size %s)",
                self._memory.size,
                version,
                total,
            )
        if total != PICTURE_BYTES and not self._size_noted:
            # The Toolkit's own viewer ignores this field, and its meaning isn't documented.
            self._size_noted = True
            logger.warning("PSVR2 Toolkit: the eye pictures say %s bytes, %s expected", total, PICTURE_BYTES)
        self._arriving = True
        self.problem = ""

    def _give_up(self) -> None:
        """No usable picture for a while: say why, let go and start over."""
        gaze_moves = self._counter(GAZE_COUNTER) != self._gaze_seen
        self.close()
        self._retry_at = time.monotonic() + _RETRY_S
        if self._bad_header:
            self._report(INCOMPATIBLE, self._bad_header)
        elif gaze_moves:
            self._report(
                NO_PICTURES, "gaze readings arrive but no eye pictures; the headset is probably not jailbroken"
            )
        else:
            self._report(
                NO_PICTURES, "neither gaze readings nor eye pictures arrive; the headset may be off or not worn"
            )

    def _report(self, problem: str, detail: str) -> None:
        self._arriving = False
        if problem != self.problem:
            logger.warning("No PSVR2 eye pictures: %s", detail)
            self.problem = problem
