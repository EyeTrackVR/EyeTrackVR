"""
The active OpenXR runtime, found the way the Khronos loader finds it
(OpenXR-SDK-Source src/loader/manifest_file.cpp, RuntimeManifestFile::FindManifestFiles):

1. XR_RUNTIME_JSON, if set (it applies to processes started with it, so this only sees
   EyeTrackVR's own environment);
2. Windows: HKLM\\SOFTWARE\\Khronos\\OpenXR\\1, value ActiveRuntime (64-bit view);
   Linux: openxr/1/active_runtime.<arch>.json, else active_runtime.json, in
   $XDG_CONFIG_HOME (~/.config), each $XDG_CONFIG_DIRS entry (/etc/xdg), then /etc.

Read only. Used by the setup wizard and the gaze self-test to say what EyeTrackVR's gaze
reaches, and which method fits.
"""

from __future__ import annotations

import json
import ntpath
import os
import platform
import posixpath
import sys
from dataclasses import dataclass
from pathlib import Path

# Runtime kinds, by what EyeTrackVR does for them.
STEAMVR = "steamvr"  # the SteamVR driver feeds its eye tracking
VDXR = "vdxr"  # Virtual Desktop: the OpenXR layer (eye gaze listed, no tracker unless Quest Pro)
WMR = "wmr"
OCULUS = "oculus"
PIMAX = "pimax"
VARJO = "varjo"
MONADO = "monado"
WIVRN = "wivrn"
OTHER = "other"

# Lower-case substrings of the manifest path or runtime name, first match wins.
_KINDS = (
    ("steamxr", STEAMVR),
    ("steamvr", STEAMVR),
    ("virtualdesktop", VDXR),
    ("virtual desktop", VDXR),
    ("vdxr", VDXR),
    ("mixedrealityruntime", WMR),
    ("windows mixed reality", WMR),
    ("oculus", OCULUS),
    ("pimax", PIMAX),
    ("varjo", VARJO),
    ("wivrn", WIVRN),
    ("monado", MONADO),
)
_NAMES = {
    STEAMVR: "SteamVR",
    VDXR: "Virtual Desktop (VDXR)",
    WMR: "Windows Mixed Reality",
    OCULUS: "Meta Quest Link",
    PIMAX: "PimaxXR",
    VARJO: "Varjo",
    MONADO: "Monado",
    WIVRN: "WiVRn",
}


@dataclass
class Runtime:
    manifest: str  # path of the runtime's JSON manifest
    name: str  # display name
    kind: str  # one of the kinds above
    exists: bool = True  # the manifest is on disk


def kind_of(text: str) -> str:
    text = text.lower()
    return next((kind for marker, kind in _KINDS if marker in text), OTHER)


def describe(manifest: str, read=None) -> Runtime:
    """Name and kind of the runtime a manifest points at."""
    read = read or (lambda p: Path(p).read_text(encoding="utf-8", errors="replace"))
    name, exists = "", True
    try:
        data = json.loads(read(manifest))
        runtime = data.get("runtime") if isinstance(data, dict) else None
        if isinstance(runtime, dict):
            name = str(runtime.get("name") or "")
            library = str(runtime.get("library_path") or "")
        else:
            library = ""
    except OSError:
        exists, library = False, ""
    except ValueError:
        library = ""
    kind = kind_of(f"{manifest} {name} {library}")
    base = (ntpath if "\\" in manifest else posixpath).basename(manifest)
    return Runtime(manifest, name or _NAMES.get(kind) or base, kind, exists)


def _registry_runtime() -> str:
    import winreg

    try:
        with winreg.OpenKey(
            winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Khronos\OpenXR\1", 0, winreg.KEY_READ | winreg.KEY_WOW64_64KEY
        ) as key:
            value, _ = winreg.QueryValueEx(key, "ActiveRuntime")
            return str(value or "")
    except OSError:
        return ""


def linux_candidates(env=None, arch: str | None = None) -> list[str]:
    """active_runtime manifest paths in the loader's order."""
    env = os.environ if env is None else env
    arch = arch or platform.machine() or "x86_64"
    home = env.get("XDG_CONFIG_HOME") or (posixpath.join(env["HOME"], ".config") if env.get("HOME") else "")
    dirs = [home] if home else []
    dirs += [d for d in (env.get("XDG_CONFIG_DIRS") or "/etc/xdg").split(":") if d]
    dirs.append("/etc")
    out = []
    for d in dirs:
        out.append(f"{d}/openxr/1/active_runtime.{arch}.json")
        out.append(f"{d}/openxr/1/active_runtime.json")
    return out


def active_runtime(env=None, exists=os.path.isfile, registry=None) -> Runtime | None:
    """The active runtime, or None when there is none (or on macOS)."""
    env = os.environ if env is None else env
    override = env.get("XR_RUNTIME_JSON")
    if override:
        return describe(override)
    if sys.platform == "win32":
        manifest = (registry or _registry_runtime)()
        return describe(manifest) if manifest else None
    if sys.platform.startswith("linux"):
        for path in linux_candidates(env):
            if exists(path):
                return describe(os.path.realpath(path))
    return None
