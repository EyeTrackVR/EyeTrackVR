"""Start a fresh copy of the app, for Clear settings.

The running app keeps references to its settings objects in every module, so
defaults can't be swapped in place: it starts a new copy and exits. The new
copy is passed RELAUNCH_ARG and waits for the old one to free the
single-instance lock (see eyetrackapp.main)."""

import logging
import os
from pathlib import Path
import subprocess
import sys
import time

logger = logging.getLogger(__name__)

RELAUNCH_ARG = "--relaunch"
# Added by Clear settings: the new copy starts on blank settings (no cameras)
# and opens the setup wizard, even if a settings file could not be deleted.
CLEARED_ARG = "--settings-cleared"
# The old copy's shutdown watchdog ends it within 8 s; leave room on top.
LOCK_WAIT_S = 20.0


def relaunch_args(extra_args=()) -> list[str]:
    binary = os.path.abspath(sys.executable)
    if getattr(sys, "frozen", False):
        return [binary, RELAUNCH_ARG, *extra_args]
    entry = os.path.abspath(sys.argv[0]) if sys.argv and sys.argv[0] else ""
    if not entry or not os.path.isfile(entry):
        entry = str(Path(__file__).resolve().parents[1] / "eyetrackapp.py")
    return [binary, entry, RELAUNCH_ARG, *extra_args]


def spawn(extra_args=()) -> bool:
    """Start the new copy, detached from this one. False if it could not start."""
    env = dict(os.environ)
    # A frozen (PyInstaller) child must unpack/set up as a new app, not reuse ours.
    env["PYINSTALLER_RESET_ENVIRONMENT"] = "1"
    kwargs = {"cwd": os.getcwd(), "env": env, "close_fds": True}
    if os.name == "nt":
        kwargs["creationflags"] = subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP
    else:
        kwargs["start_new_session"] = True
    try:
        subprocess.Popen(
            relaunch_args(extra_args),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            **kwargs,
        )
        return True
    except OSError:
        logger.exception("Could not start EyeTrackVR again")
        return False


def acquire_after_relaunch(acquire, timeout_s: float = LOCK_WAIT_S) -> bool:
    """acquire() until the copy that started us has exited, or the time runs out."""
    deadline = time.monotonic() + timeout_s
    while True:
        if acquire():
            return True
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.25)


def restart_app(widget, extra_args=()) -> None:
    """Start a new copy, then close this one through the main window's shutdown
    (AppUI.shutdown, bound to WM_DELETE_WINDOW): it stops the camera threads and
    OSC and ends with os._exit(0). sys.exit() would hang on those threads."""
    if spawn(extra_args):
        logger.info("Restarting EyeTrackVR")
    root = None
    try:
        root = widget.winfo_toplevel() if widget is not None else None
    except Exception:
        root = None
    if root is not None:
        try:
            shutdown_cb = root.protocol("WM_DELETE_WINDOW")
            if shutdown_cb:
                root.tk.call(shutdown_cb)
                return
            root.destroy()
        except Exception:
            logger.debug("Closing the window for the restart failed", exc_info=True)
    os._exit(0)
