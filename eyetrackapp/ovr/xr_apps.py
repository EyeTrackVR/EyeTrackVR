"""
OpenXR apps as EyeTrackVR's OpenXR layer sees them (native/openxr_layer/src/status.h).

The layer is implicit, so it loads into every OpenXR app on any runtime (SteamVR, VDXR, WMR,
Pimax, Monado, WiVRn...). Each instance leaves a small JSON report:

- the app, engine, executable, runtime, headset and graphics API;
- whether the layer serves EyeTrackVR's gaze to it ("etvr"), the runtime's own eye tracking is in
  use ("runtime"), or the app doesn't use eye gaze ("none");
- the support flag it last reported, and whether Quad-Views-Foveated set up its eye tracker
  (it only does for games that asked for quad views);
- how often gaze was located, for QVF and for the game itself, and when last.

A report is a claim, not proof: an app that crashed leaves its file behind, and a process id
can be reused. A report only counts while its process is alive with the same executable.
On Windows the others are deleted. On Linux a game can run in another PID namespace
(Flatpak Steam, a container started with PRESSURE_VESSEL_SHARE_PID=0; Steam's default
container shares the host's), where its pid means nothing here: such reports are ignored,
and only deleted once a day old. Everything here only reads, except that cleanup.
"""

from __future__ import annotations

import json
import logging
import ntpath
import os
import sys
import time
from dataclasses import dataclass, field, fields
from pathlib import Path
from typing import Callable

logger = logging.getLogger(__name__)

GAZE_RECENT_MS = 3000  # the layer reports gaze reads at most once a second while they happen
MAX_FILES = 64
MAX_FILE_BYTES = 16 * 1024
UNSEEN_DELETE_S = 24 * 3600  # Linux: reports for pids not visible here are deleted after this

GAZE_ETVR = "etvr"
GAZE_RUNTIME = "runtime"
GAZE_NONE = "none"


@dataclass
class XrApp:
    pid: int = 0
    key: str = ""  # report file name, "<pid>-<n>"
    exe: str = ""
    app: str = ""
    engine: str = ""
    runtime: str = ""
    system: str = ""
    graphics: str = ""
    eye_gaze_enabled: bool = False
    quad_views_requested: bool = False
    gaze_source: str = GAZE_NONE
    gaze_published: bool = False
    supports_reported: bool | None = None  # supportsEyeGazeInteraction the layer last answered
    qvf: bool = False
    qvf_gaze_reads: int = 0
    app_gaze_reads: int = 0
    last_gaze_unix_ms: int = 0
    updated_unix_ms: int = 0
    extra: dict = field(default_factory=dict, repr=False)

    @property
    def name(self) -> str:
        return self.app or ntpath.basename(self.exe) or f"pid {self.pid}"

    @property
    def exe_name(self) -> str:
        return ntpath.basename(self.exe).lower()

    def gaze_recent(self, now_ms: int | None = None) -> bool:
        """Gaze was located for this app within the last few seconds."""
        now_ms = int(time.time() * 1000) if now_ms is None else now_ms
        return bool(self.last_gaze_unix_ms) and now_ms - self.last_gaze_unix_ms <= GAZE_RECENT_MS


def status_dir() -> Path | None:
    """Where the layer writes its reports (status.h), or None on an OS without the layer."""
    overridden = os.environ.get("ETVR_XR_STATUS_DIR")
    if overridden:
        return Path(overridden)
    if sys.platform == "win32":
        local = os.environ.get("LOCALAPPDATA")
        return Path(local) / "EyeTrackVR" / "openxr_apps" if local else None
    if sys.platform.startswith("linux"):
        return Path(f"/dev/shm/eyetrackvr_openxr_apps_{os.getuid()}")
    return None


def parse(text: str, key: str = "") -> XrApp | None:
    """One report, or None if it isn't one."""
    try:
        data = json.loads(text)
    except ValueError:
        return None
    if not isinstance(data, dict) or data.get("version") != 1 or not isinstance(data.get("pid"), int):
        return None
    known = {f.name: f for f in fields(XrApp) if f.name not in ("key", "extra")}
    app = XrApp(key=key)
    for name, value in data.items():
        if name in ("version",):
            continue
        spec = known.get(name)
        if spec is None:
            app.extra[name] = value
            continue
        default = getattr(app, name)
        if isinstance(default, bool) or name == "supports_reported":
            if isinstance(value, bool):
                setattr(app, name, value)
        elif isinstance(default, int):
            if isinstance(value, int) and not isinstance(value, bool):
                setattr(app, name, value)
        elif isinstance(value, str):
            setattr(app, name, value)
    return app


# ------------------------------------------------------------------ process checks


def pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    if sys.platform == "win32":
        import ctypes
        from ctypes import wintypes

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.OpenProcess.restype = wintypes.HANDLE
        kernel32.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
        kernel32.GetExitCodeProcess.argtypes = (wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD))
        kernel32.CloseHandle.argtypes = (wintypes.HANDLE,)
        handle = kernel32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
        if not handle:
            return ctypes.get_last_error() == 5  # access denied: it exists
        try:
            code = wintypes.DWORD()
            return bool(kernel32.GetExitCodeProcess(handle, ctypes.byref(code))) and code.value == 259  # STILL_ACTIVE
        finally:
            kernel32.CloseHandle(handle)
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    except OSError:
        return False
    return True


def process_exe(pid: int) -> str:
    """The process's executable, or "" when it can't be read."""
    if sys.platform == "win32":
        from ovr.dfr_monitor import process_image_path

        return process_image_path(pid)
    try:
        return os.readlink(f"/proc/{pid}/exe")
    except OSError:
        return ""


def _same_exe(a: str, b: str) -> bool:
    if not a or not b:
        return True  # can't tell: trust the live pid
    if "\\" in a or "\\" in b:  # Windows paths: case-insensitive
        return ntpath.normcase(a) == ntpath.normcase(b)
    # Linux appends " (deleted)" to replaced executables.
    return a.removesuffix(" (deleted)") == b.removesuffix(" (deleted)")


# ------------------------------------------------------------------ reading


def read_apps(
    directory: Path | None = None,
    *,
    alive: Callable[[int], bool] = pid_alive,
    exe_of: Callable[[int], str] = process_exe,
    cleanup: bool = True,
) -> list[XrApp]:
    """Live OpenXR apps, most recently updated first."""
    directory = directory if directory is not None else status_dir()
    if directory is None:
        return []
    try:
        entries = sorted(directory.glob("*.json"))[:MAX_FILES]
    except OSError:
        return []
    apps = []
    for path in entries:
        try:
            if path.stat().st_size > MAX_FILE_BYTES:
                continue
            text = path.read_bytes().decode("utf-8", errors="replace")
        except OSError:
            continue  # being replaced right now
        app = parse(text, key=path.stem)
        if app is None:
            continue
        if not alive(app.pid) or not _same_exe(app.exe, exe_of(app.pid)):
            remove = cleanup
            if remove and sys.platform != "win32":
                try:
                    remove = time.time() - path.stat().st_mtime > UNSEEN_DELETE_S
                except OSError:
                    remove = False
            if remove:
                try:
                    path.unlink()
                except OSError:
                    pass
            continue
        apps.append(app)
    apps.sort(key=lambda a: a.updated_unix_ms, reverse=True)
    return apps


def for_pid(apps: list[XrApp], pid: int) -> XrApp | None:
    """The report that best describes this process: the one serving gaze, else the newest."""
    mine = [a for a in apps if a.pid == pid]
    if not mine:
        return None
    return next((a for a in mine if a.gaze_source != GAZE_NONE), mine[0])


def foreground(apps: list[XrApp]) -> XrApp | None:
    """The OpenXR app most likely in the headset: gaze being read, else served, else newest."""
    if not apps:
        return None
    now = int(time.time() * 1000)
    for test in (
        lambda a: a.gaze_recent(now),
        lambda a: a.gaze_source != GAZE_NONE,
        lambda a: True,
    ):
        hit = next((a for a in apps if test(a)), None)
        if hit:
            return hit
    return None
