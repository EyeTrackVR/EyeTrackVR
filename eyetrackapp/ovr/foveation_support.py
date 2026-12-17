# Where "Foveated rendering support" can do anything, so the app only offers it there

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
        # A build without either integration has nothing to hand the gaze to
        from ovr import openxr_layer_registration, steamvr_driver_registration

        return (
            steamvr_driver_registration.bundled_driver_dir() is not None
            or openxr_layer_registration.bundled_layer_dir() is not None
        )
    return True


def supported() -> bool:
    # EyeTrackVR's gaze can reach foveated rendering on this machine
    global _supported
    if _supported is None:
        _supported = _check()
    return _supported


def enabled(settings) -> bool:
    # The "Foveated rendering support" setting is on, where it can do something
    return bool(getattr(settings, "gui_foveation_gaze", False)) and supported()


def steamvr_installed() -> bool:
    # SteamVR has run for this user (its openvrpaths.vrpath exists)
    from ovr import steamvr_driver_registration

    return steamvr_driver_registration.openvrpaths_file() is not None


def other_openxr_runtime() -> str:
    # The active OpenXR runtime's name when it is not SteamVR's (VDXR, Meta, WMR, Pimax, Monado, WiVRn...), else ""
    from ovr import xr_runtime

    try:
        runtime = xr_runtime.active_runtime()
    except Exception:
        return ""
    if runtime is None or not runtime.exists or runtime.kind == xr_runtime.STEAMVR:
        return ""
    return runtime.name
