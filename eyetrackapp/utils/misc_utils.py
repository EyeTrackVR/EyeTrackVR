import os
import sys
from pathlib import Path
from typing import Union

is_nt = os.name == "nt"
# os.name is "posix" on both macOS and Linux, so the platform has to be read from sys.platform
is_macos = sys.platform == "darwin"
is_linux = sys.platform.startswith("linux")


SND_FILENAME = SND_ASYNC = 1


def host_env():
    # Environment for running a system program (a TTS engine, a sound player)
    env = dict(os.environ)
    bundle = getattr(sys, "_MEIPASS", None)
    if not (is_linux and getattr(sys, "frozen", False) and bundle):
        return env
    # PyInstaller saves the launch value as LD_LIBRARY_PATH_ORIG; fall back to the current one, and filter both
    original = env.pop("LD_LIBRARY_PATH_ORIG", None)
    paths = (original if original is not None else env.get("LD_LIBRARY_PATH", "")).split(os.pathsep)
    bundle = os.path.realpath(bundle)
    kept = [p for p in paths if p and not (os.path.realpath(p) + os.sep).startswith(bundle + os.sep)]
    if kept:
        env["LD_LIBRARY_PATH"] = os.pathsep.join(kept)
    else:
        env.pop("LD_LIBRARY_PATH", None)
    return env


if is_nt:
    import winsound

    PlaySound = winsound.PlaySound
    SND_FILENAME = winsound.SND_FILENAME
    SND_ASYNC = winsound.SND_ASYNC
else:
    import shutil
    import subprocess

    # First available CLI player wins. paplay covers PulseAudio/PipeWire, aplay is the ALSA fallback, afplay is macOS
    _PLAYER = next((p for p in ("paplay", "aplay", "afplay") if shutil.which(p)), None)

    def PlaySound(sound, flags=0):
        # winsound.PlaySound-compatible shim
        if not sound or _PLAYER is None:
            return
        try:
            subprocess.Popen(
                [_PLAYER, str(sound)],
                env=host_env(),
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        except OSError:
            pass  # No audio stack (headless session); sounds are best-effort


def clamp(x, low, high):
    return max(low, min(x, high))


def resource_path(relative_path: Union[str, Path]) -> str:
    # Get absolute path to resource, works for dev and for PyInstaller
    try:
        # PyInstaller creates a temp folder and stores path in _MEIPASS
        base_path = Path(sys._MEIPASS)
    except AttributeError:
        # In development, use the directory where this file is located (eyetrackapp/)
        base_path = Path(__file__).parent.parent

    return str(base_path / relative_path)
