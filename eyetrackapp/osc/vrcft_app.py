# The VRCFaceTracking app on this PC: whether it runs, and whether it has the ETVR module

import logging
import os
import sys
from pathlib import Path

logger = logging.getLogger(__name__)

CHECK_INTERVAL_S = 5.0
PROCESS_NAME = "VRCFaceTracking"
MODULE_DLL = "ETVRTrackingModule.dll"

# The "VRCFaceTracking" output: v2 params to the ETVR module, which hands them to VRCFaceTracking
OUTPUT_SETTINGS = {
    "gui_pyvrcft": False,
    "gui_vrc_native": False,
    "gui_osc_vrcft_v1": False,
    "gui_osc_vrcft_v2": True,
    "gui_use_module": True,
}


def process_running(name: str) -> bool:
    # name without .exe; False when it can't be told
    try:
        from ovr import openvr_service

        if sys.platform == "win32":
            return openvr_service._windows_process_running(f"{name}.exe".lower())
        if sys.platform.startswith("linux"):
            return openvr_service._linux_process_running(name[:15])  # all the kernel keeps
    except Exception:
        logger.debug("Could not check whether %s is running", name, exc_info=True)
    return False


def running() -> bool:
    return process_running(PROCESS_NAME)


def should_offer(settings) -> bool:
    # Both apps would send to VRChat, and the user has not said to leave it that way
    return bool(settings.gui_pyvrcft and settings.gui_vrcft_offer) and running()


def module_missing() -> bool:
    # True only when VRCFaceTracking's module folder is there without our module in it
    libs = Path(os.environ.get("APPDATA") or "", PROCESS_NAME, "CustomLibs")
    if not os.environ.get("APPDATA") or not libs.is_dir():
        return False
    # Installed by hand: in the folder itself; from VRCFaceTracking's list: in a folder of its own
    return not any(libs.glob(MODULE_DLL)) and not any(libs.glob(f"*/{MODULE_DLL}"))
