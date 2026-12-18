# Keeps EyeTrackVR's OpenXR layer out of Easy Anti-Cheat games: they refuse to start with an unsigned DLL loaded

import logging
import math
import sys
import threading
import time

logger = logging.getLogger(__name__)

# Easy Anti-Cheat's launcher and service start before the game does
EAC_LAUNCHER = "start_protected_game.exe"
EAC_PREFIXES = ("easyanticheat", "eac_launcher")
POLL_S = 0.5
# The launcher can exit a moment before the service is up
RELEASE_S = 10.0


def supported() -> bool:
    return sys.platform == "win32"


def is_eac(name: str) -> bool:
    name = name.lower()
    return name == EAC_LAUNCHER or name.startswith(EAC_PREFIXES)


def process_names() -> list[str]:
    from ctypes import byref, sizeof, wintypes

    from ovr import openvr_service as ovs

    snapshot = ovs._kernel32.CreateToolhelp32Snapshot(0x00000002, 0)  # TH32CS_SNAPPROCESS
    if snapshot in (None, wintypes.HANDLE(-1).value):
        return []
    names = []
    try:
        entry = ovs._PROCESSENTRY32W()
        entry.dwSize = sizeof(entry)
        ok = ovs._kernel32.Process32FirstW(snapshot, byref(entry))
        while ok:
            names.append(entry.szExeFile)
            ok = ovs._kernel32.Process32NextW(snapshot, byref(entry))
    finally:
        ovs._kernel32.CloseHandle(snapshot)
    return names


def eac_running() -> bool:
    if not supported():
        return False
    try:
        return any(is_eac(name) for name in process_names())
    except Exception:
        logger.debug("Could not look for Easy Anti-Cheat", exc_info=True)
        return False


class LayerGuard:
    # Installs the layer while it is wanted and no Easy Anti-Cheat game is starting or running

    def __init__(self):
        self._lock = threading.Lock()
        self._wanted = False
        self._blocked = False
        self._seen_at = -math.inf
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None

    @property
    def blocked(self) -> bool:
        return self._blocked

    def _seen(self) -> bool:
        now = time.monotonic()
        if eac_running():
            self._seen_at = now
        return now - self._seen_at < RELEASE_S

    def _apply(self) -> None:
        from ovr import openxr_layer_registration

        openxr_layer_registration.sync_quietly(self._wanted and not self._blocked)

    def set_wanted(self, wanted: bool) -> None:
        with self._lock:
            self._wanted = wanted
            self._blocked = wanted and self._seen()
            if self._blocked:
                logger.info("Easy Anti-Cheat is running: the OpenXR eye gaze layer stays off until it closes")
            self._apply()
            if wanted and supported() and self._thread is None and not self._stop.is_set():
                self._thread = threading.Thread(target=self._run, name="anticheat-guard", daemon=True)
                self._thread.start()

    def poll(self) -> None:
        with self._lock:
            if not self._wanted:
                return
            blocked = self._seen()
            if blocked == self._blocked:
                return
            self._blocked = blocked
            if blocked:
                logger.info("Easy Anti-Cheat game starting: OpenXR eye gaze layer off until it closes")
            else:
                logger.info("Easy Anti-Cheat closed: OpenXR eye gaze layer back on")
            self._apply()

    def _run(self) -> None:
        while not self._stop.wait(POLL_S):
            try:
                self.poll()
            except Exception:
                logger.exception("Easy Anti-Cheat check failed")

    def close(self) -> None:
        # App exit. On Windows the layer goes too: with the app closed nothing could take it out of the way
        self._stop.set()
        thread = self._thread
        if thread is not None:
            thread.join(2.0)
        with self._lock:
            if supported() and self._wanted:
                self._wanted = False
                self._apply()
