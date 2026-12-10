"""
Where "Foveated rendering support" can do anything, so the app only offers it there.

- Windows: everything. SteamVR games through the SteamVR driver and PimaxMagic4All,
  OpenXR games on any runtime through the OpenXR layer and Quad-Views-Foveated. Without
  SteamVR on the PC, PimaxMagic4All has no games to work in and is left out.
- Linux PC: the SteamVR driver and the OpenXR layer. No PimaxMagic4All, no
  Quad-Views-Foveated.
- Steam Frame: nothing. Its eye tracking belongs to SteamVR on the headset, and that
  build ships neither the driver nor the layer (packaging/steamframe/build.sh). The
  setting, its settings section and its setup step are left out, and no gaze is published.
- macOS: nothing (no VR runtime).
"""

import sys

_supported: bool | None = None


def _check() -> bool:
    if sys.platform == "win32":
        return True
    if not sys.platform.startswith("linux"):
        return False
    from frame_eye import is_steam_frame

    if is_steam_frame():
        return False
    if getattr(sys, "frozen", False):
        # A build without either integration has nothing to hand the gaze to.
        from ovr import openxr_layer_registration, steamvr_driver_registration

        return (
            steamvr_driver_registration.bundled_driver_dir() is not None
            or openxr_layer_registration.bundled_layer_dir() is not None
        )
    return True


def supported() -> bool:
    """EyeTrackVR's gaze can reach foveated rendering on this machine."""
    global _supported
    if _supported is None:
        _supported = _check()
    return _supported


def enabled(settings) -> bool:
    """The "Foveated rendering support" setting is on, where it can do something."""
    return bool(getattr(settings, "gui_foveation_gaze", False)) and supported()


def steamvr_installed() -> bool:
    """SteamVR has run for this user (its openvrpaths.vrpath exists). Without it there are
    no OpenVR games, so nothing for PimaxMagic4All or the SteamVR driver to do."""
    from ovr import steamvr_driver_registration

    return steamvr_driver_registration.openvrpaths_file() is not None


def other_openxr_runtime() -> str:
    """The active OpenXR runtime's name when it is not SteamVR's (VDXR, Meta, WMR, Pimax,
    Monado, WiVRn...), else ""."""
    from ovr import xr_runtime

    try:
        runtime = xr_runtime.active_runtime()
    except Exception:
        return ""
    if runtime is None or not runtime.exists or runtime.kind == xr_runtime.STEAMVR:
        return ""
    return runtime.name
