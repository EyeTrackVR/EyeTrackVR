"""
Start EyeTrackVR when the user signs in, minimized (``--background``).

Windows: a value under HKCU\\...\\CurrentVersion\\Run. Linux: an XDG autostart entry.
Only EyeTrackVR's own entry is ever written or removed. The uninstaller removes it
(``--unregister-integrations``).
"""

from __future__ import annotations

import logging
import os
import subprocess
import sys
from pathlib import Path

logger = logging.getLogger(__name__)

BACKGROUND_ARG = "--background"
RUN_KEY = r"Software\Microsoft\Windows\CurrentVersion\Run"
VALUE_NAME = "EyeTrackVR"
DESKTOP_NAME = "eyetrackvr-background.desktop"


def supported() -> bool:
    return sys.platform == "win32" or sys.platform.startswith("linux")


def launch_args() -> list[str]:
    """How to start this copy of the app minimized: the executable, or the
    interpreter (windowless pythonw.exe on Windows) with the entry script."""
    binary = os.path.abspath(sys.executable)
    if getattr(sys, "frozen", False):
        return [binary, BACKGROUND_ARG]
    if sys.platform == "win32":
        windowless = os.path.join(os.path.dirname(binary), "pythonw.exe")
        if os.path.isfile(windowless):
            binary = windowless
    entry = os.path.abspath(sys.argv[0]) if sys.argv and sys.argv[0] else ""
    if not entry or not os.path.isfile(entry):
        entry = str(Path(__file__).resolve().parents[1] / "eyetrackapp.py")
    return [binary, entry, BACKGROUND_ARG]


def windows_command(args: list[str] | None = None) -> str:
    return subprocess.list2cmdline(args or launch_args())


def _desktop_quote(arg: str) -> str:
    """Quote one argument for a .desktop Exec line (the XDG Desktop Entry spec)."""
    if arg and not any(c in arg for c in ' \t\n"\'\\><~|&;$*?#()`'):
        return arg.replace("%", "%%")
    escaped = arg
    for c in ("\\", '"', "`", "$"):
        escaped = escaped.replace(c, "\\" + c)
    return '"' + escaped.replace("%", "%%") + '"'


def desktop_entry(args: list[str] | None = None) -> str:
    args = args or launch_args()
    lines = [
        "[Desktop Entry]",
        "Type=Application",
        "Name=EyeTrackVR",
        "Comment=Start EyeTrackVR in the background; it tracks while a VR game runs",
        "Exec=" + " ".join(_desktop_quote(a) for a in args),
    ]
    if getattr(sys, "frozen", False):
        lines.append("Path=" + os.path.dirname(args[0]))  # Path is a plain string, not an Exec line
    lines += ["Terminal=false", "X-GNOME-Autostart-enabled=true"]
    return "\n".join(lines) + "\n"


def _desktop_path() -> Path:
    base = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(base) / "autostart" / DESKTOP_NAME


# ---------------------------------------------------------------- Windows


def _windows_get() -> str | None:
    import winreg

    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_KEY) as key:
            return str(winreg.QueryValueEx(key, VALUE_NAME)[0])
    except OSError:
        return None


def _windows_set(command: str | None) -> None:
    import winreg

    with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, RUN_KEY, 0, winreg.KEY_SET_VALUE) as key:
        if command is None:
            try:
                winreg.DeleteValue(key, VALUE_NAME)
            except FileNotFoundError:
                pass
        else:
            winreg.SetValueEx(key, VALUE_NAME, 0, winreg.REG_SZ, command)


# ---------------------------------------------------------------- public


def is_enabled() -> bool:
    try:
        if sys.platform == "win32":
            return _windows_get() is not None
        if sys.platform.startswith("linux"):
            return _desktop_path().is_file()
    except Exception:
        logger.debug("Could not read the sign-in start entry", exc_info=True)
    return False


def set_enabled(enabled: bool) -> bool:
    """Add (pointing at this copy of the app) or remove the entry. True on success."""
    try:
        if sys.platform == "win32":
            if enabled:
                command = windows_command()
                if _windows_get() != command:
                    _windows_set(command)
            elif _windows_get() is not None:
                _windows_set(None)
            return True
        if sys.platform.startswith("linux"):
            path = _desktop_path()
            if enabled:
                text = desktop_entry()
                try:
                    current = path.read_text(encoding="utf-8")
                except OSError:
                    current = None
                if current != text:
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_text(text, encoding="utf-8")
            else:
                try:
                    path.unlink()
                except FileNotFoundError:
                    pass
            return True
    except Exception:
        logger.warning("Could not %s the sign-in start entry", "add" if enabled else "remove", exc_info=True)
        return False
    return False
