# Copyright (c) 2026 EyeTrackVR <3
# LICENSE: Babble Software Distribution License 1.0

import json
import logging
import os.path
import tempfile
import threading
import time
import numpy as np
from pydantic import (
    BaseModel,
    Field,
    FiniteFloat,
    PrivateAttr,
    Strict,
    ValidationError,
    field_serializer,
    field_validator,
    model_validator,
)
from typing import Annotated, Any, Union, List
import os
from eye import EyeId
from next_eye_coupling import DEFAULT_SYNC
from utils.user_data import user_data_path

logger = logging.getLogger(__name__)

# Eye threads, LEAP, calibration workers and the Tk thread all call save()
_SAVE_LOCK = threading.Lock()

# The folder is decided in utils.user_data (shared with calibration files and the SteamVR manifest)
CONFIG_FILE_NAME: str = user_data_path("eyetrack_settings.json")
BACKUP_CONFIG_FILE_NAME: str = user_data_path("eyetrack_settings.backup")
DEFAULT_LID_CLOSE_THRESHOLD = 0.1
DEFAULT_LID_WIDEN_THRESHOLD = 0.9

# Bump this whenever a release changes the *semantics* of an existing field
CURRENT_CONFIG_VERSION: int = 9


def leap_lid_thresholds_for_eye(settings: "EyeTrackSettingsConfig", eye_id: EyeId) -> tuple[float, float]:
    if eye_id == EyeId.LEFT:
        return (
            float(getattr(settings, "leap_lid_close_threshold_left", DEFAULT_LID_CLOSE_THRESHOLD)),
            float(getattr(settings, "leap_lid_widen_threshold_left", DEFAULT_LID_WIDEN_THRESHOLD)),
        )
    return (
        float(getattr(settings, "leap_lid_close_threshold_right", DEFAULT_LID_CLOSE_THRESHOLD)),
        float(getattr(settings, "leap_lid_widen_threshold_right", DEFAULT_LID_WIDEN_THRESHOLD)),
    )


def next_eyelid_tuning_active(settings: "EyeTrackSettingsConfig", eye_id: EyeId) -> bool:
    close_t, widen_t = leap_lid_thresholds_for_eye(settings, eye_id)
    return abs(close_t - DEFAULT_LID_CLOSE_THRESHOLD) > 1e-9 or abs(widen_t - DEFAULT_LID_WIDEN_THRESHOLD) > 1e-9


def _migrate_config_dict(data: dict) -> dict:
    # Apply forward migrations to a raw config dict so it conforms to the current schema's semantic expectations
    if not isinstance(data, dict):
        return data
    stored = data.get("version", 1)
    try:
        stored = int(stored)
    except (TypeError, ValueError):
        stored = 1

    if stored < 2:
        # Reset leap lid calibration on every eye-config-shaped subtree
        for key in ("left_eye", "right_eye", "bsb2e"):
            eye = data.get(key)
            if isinstance(eye, dict):
                eye["leap_calibrated"] = False
                eye["leap_calibration_percentile_90"] = 0
                eye["leap_calibration_percentile_2"] = 0
                # Force the in-code metric-version guard to recognise this as pre-versioning data
                eye["leap_lid_metric_version"] = 0
        logger.info("Migrated config from v1: reset leap lid calibration")

    if stored < 3:
        settings = data.get("settings")
        legacy_next_cal = isinstance(settings, dict) and bool(settings.get("gui_NEXT_calibration", False))
        for key in ("left_eye", "right_eye", "bsb2e"):
            eye = data.get(key)
            if not isinstance(eye, dict):
                continue
            has_fit = (
                eye.get("calib_axes") is not None
                and eye.get("calib_evecs") is not None
                and eye.get("calib_XOFF") is not None
            )
            eye["next_classic_calibration_active"] = bool(legacy_next_cal and has_fit)
        logger.info("Migrated config from v2: recorded NEXT calibration ownership")

    if stored < 4:
        # "NEXT BSB" is no longer a separate tracker
        settings = data.get("settings")
        if isinstance(settings, dict) and settings.get("gui_NEXT_BSB"):
            settings["gui_NEXT_BSB"] = False
            settings["gui_NEXT"] = True
            logger.info("Migrated config from v3: NEXT BSB folded into NEXT")

    if stored < 5:
        # NEXT calibration moved to Smart Calib for good: gui_NEXT_calibration is dropped rather than carried forward
        settings = data.get("settings")
        if isinstance(settings, dict) and settings.pop("gui_NEXT_calibration", None) is not None:
            logger.info("Migrated config from v4: NEXT now always calibrates via Smart Calib")

    if stored < 6:
        settings = data.get("settings")
        if isinstance(settings, dict):
            parts = str(settings.get("gui_model_variant") or "ETVR").upper().split()
            if parts and parts[0] == "TOBII":
                parts[0] = "PSVR"
                settings["gui_model_variant"] = "PSVR"
                logger.info("Migrated config from v5: TOBII model folded into PSVR")
            if len(parts) > 1:
                settings["gui_model_variant"] = parts[0]
                settings["gui_model_size"] = parts[1]
                logger.info(
                    "Migrated config from v5: model %s split into headset + size",
                    " ".join(parts),
                )

    if stored < 7:
        # Auto port became the default receive mode; it used to be an opt-in
        settings = data.get("settings")
        if isinstance(settings, dict) and settings.get("gui_osc_oscquery") is False:
            settings["gui_osc_oscquery"] = True
            logger.info("Migrated config from v6: receive on an automatic port (OSCQuery)")

    if stored < 8:
        settings = data.get("settings")
        if isinstance(settings, dict):
            removed = any(settings.get(name) for name in ("gui_HSF", "gui_HSRAC", "gui_AHSF"))
            kept = ("gui_NEXT", "gui_LEAP", "gui_DADDY", "gui_AHRAC", "gui_RANSAC3D")
            if removed and not any(settings.get(name) for name in kept):
                settings["gui_AHRAC"] = True
                logger.info("Migrated config from v7: removed tracker replaced by AHRAC")

    if stored < 9:
        settings = data.get("settings")
        if isinstance(settings, dict):
            for name in ("gui_NEXT_lid_sync", "gui_NEXT_brow_sync"):
                if settings.get(name) == 50:
                    settings[name] = DEFAULT_SYNC
            logger.info("Migrated config from v8: L/R sync default 50 -> %s", DEFAULT_SYNC)

    data["version"] = CURRENT_CONFIG_VERSION
    return data


def http_source_url(address: str) -> str:
    # A typed camera address without a scheme, as a URL
    return f"http://{address}" if "/" in address else f"http://{address}/"


class EyeTrackCameraConfig(BaseModel):
    gui_rotation_ui_padding: bool = False
    rotation_angle: int = 0
    roi_window_x: int = 0
    roi_window_y: int = 0
    roi_window_w: int = 240
    roi_window_h: int = 240
    # Stamp set by the Bigscreen auto-crop so we know which (frame_w, frame_h) the current ROI was derived from
    bigscreen_auto_crop_frame: Union[List[int], None] = None
    # Mirror this camera's picture for NEXT, after the rotation (setup wizard)
    next_flip_h: bool = False
    # Optional crop and vertical flip for NEXT, used only while gui_next_crop_enabled is on
    next_crop: list[Annotated[FiniteFloat, Strict()]] | None = Field(default=None, min_length=4, max_length=4)
    next_flip_v: bool = False
    # focal_length is in PIXELS (pye3d's CameraModel expects pixel focal length, not millimeters)
    focal_length: int = 30
    capture_source: Union[int, str, None] = None
    calib_axes: Union[List[float], None] = None
    calib_evecs: Union[List[List[float]], None] = None
    calib_center: Union[List[float], None] = None
    calib_XOFF: Union[float, None] = None
    calib_YOFF: Union[float, None] = None
    calibration_points: List[List[Union[float, None]]] = []
    calibration_points_3d: List[List[Union[float, None]]] = []
    # Prevent a calibration fitted for LEAP/another pixel tracker from being applied to NEXT merely
    next_classic_calibration_active: bool = False
    leap_calibration_percentile_90: float = 0
    leap_calibration_percentile_2: float = 0
    leap_calibrated: bool = False
    leap_lid_metric_version: int = 1
    # Bumped by the "Redo Eyelid Calib" button
    leap_calib_request_seq: int = 0
    next_smartcal_w: Union[List[float], None] = None
    next_smartcal_b: Union[List[float], None] = None
    next_smartcal_warp: Union[str, None] = None
    next_smartcal_gaze_space: Union[str, None] = None
    next_smartcal_lid_neutral: Union[float, None] = None
    next_smartcal_brow_neutral: Union[float, None] = None
    next_smartcal_model: Union[str, None] = None

    @field_validator("calib_axes", "calib_evecs", "calib_center", mode="before")
    @classmethod
    def convert_numpy_to_list(cls, v):
        # Convert NumPy arrays to lists for JSON serialization and handle invalid values
        if v is None:
            return None
        # Handle invalid scalar values These should be treated as None
        if isinstance(v, int) and v == 0:
            return None
        if isinstance(v, np.ndarray):
            return v.tolist()
        if hasattr(v, "tolist") and callable(v.tolist):
            return v.tolist()
        return v

    @field_serializer("calib_axes", "calib_evecs", "calib_center")
    def serialize_arrays(self, value):
        # Serialize arrays to lists when saving
        if value is None:
            return None
        if isinstance(value, np.ndarray):
            return value.tolist()
        if hasattr(value, "tolist") and callable(value.tolist):
            return value.tolist()
        return value

    def get_calib_axes_array(self) -> Union[np.ndarray, None]:
        # Get calib_axes as a NumPy array
        if self.calib_axes is None:
            return None
        return np.array(self.calib_axes, dtype=float)

    def get_calib_evecs_array(self) -> Union[np.ndarray, None]:
        # Get calib_evecs as a NumPy array
        if self.calib_evecs is None:
            return None
        return np.array(self.calib_evecs, dtype=float)

    def get_calib_center_array(self) -> Union[np.ndarray, None]:
        # Get calib_center as a NumPy array
        if self.calib_center is None:
            return None
        return np.array(self.calib_center, dtype=float)

    def set_calibration_data(self, axes: np.ndarray, evecs: np.ndarray, center: np.ndarray):
        # Set all calibration data from NumPy arrays (auto-converts to lists)
        self.calib_axes = axes.tolist()
        self.calib_evecs = evecs.tolist()
        self.calib_center = center.tolist()

    def has_calibration_data(self) -> bool:
        # Check if calibration data is present
        return self.calib_axes is not None and self.calib_evecs is not None and self.calib_center is not None

    def update_capture_source(self, new_camera_address: str):
        # UVC index 0 is a valid source but falsy: test for it before "empty"
        if isinstance(new_camera_address, int) and not isinstance(new_camera_address, bool):
            self.capture_source = new_camera_address
            return

        if not new_camera_address:
            self.capture_source = None
            return

        new_camera_address = str(new_camera_address).strip()

        if new_camera_address.isnumeric():
            self.capture_source = int(new_camera_address)
            return

        if new_camera_address.startswith(("COM", "/dev", "uvc:")) or "://" in new_camera_address:
            self.capture_source = new_camera_address
            return

        if new_camera_address.endswith(".mp4"):
            self.capture_source = new_camera_address
            return

        # We were passed a host/IP camera address; normalize it to a URL once
        if len(new_camera_address) > 5:
            self.capture_source = http_source_url(new_camera_address)
            return

        self.capture_source = new_camera_address

    def update(self, data: dict[str, Any]) -> bool:
        # Updates the model one field at a time based on the provided data dict
        changed = False
        for key, value in data.items():
            update_attr = getattr(self, f"update_{key}", None)
            if not callable(update_attr) and key not in type(self).model_fields:
                logger.warning("Field %s does not exist on %s.", key, self)
                continue

            old_value = getattr(self, key, None)
            if old_value == value:
                continue

            if callable(update_attr):
                update_attr(value)
            else:
                setattr(self, key, value)

            changed = changed or old_value != getattr(self, key, None)

        return changed


class EyeTrackSettingsConfig(BaseModel):
    gui_flip_x_axis_left: bool = False
    gui_flip_x_axis_right: bool = False
    gui_flip_y_axis: bool = False
    gui_RANSAC3D: bool = False
    gui_AHRAC: bool = False
    gui_DADDY: bool = False
    gui_LEAP: bool = False
    # NEXT end-to-end model
    gui_NEXT: bool = True
    # Apply each camera's next_crop and next_flip_v before NEXT (next_flip_h always applies)
    gui_next_crop_enabled: bool = False
    # Retired: the separate "NEXT BSB (stereo)" tracker, folded into gui_NEXT by the v4 config migration
    gui_NEXT_BSB: bool = False
    # gui_NEXT_calibration is gone: Smart Calib is now tied to the tracker
    gui_NEXT_calib_lids_brows: bool = True
    # Keep each Smart Calib run in logs/smartcal: numbers only, the newest 20 runs
    gui_NEXT_smartcal_recording: bool = True
    next_refine_gaze: Union[str, None] = None
    next_refine_expression: Union[dict, None] = None
    gui_NEXT_refine_pupil: bool = False
    # Left/right sync on the shared NEXT model, 0..100 per channel
    gui_NEXT_lid_sync: int = DEFAULT_SYNC
    gui_NEXT_brow_sync: int = DEFAULT_SYNC
    # What the avatar's eyes get from the shared Hybrid model
    gui_NEXT_gaze_mode: str = "fused"
    gui_NEXT_dominant_eye: str = "left"
    gui_NEXT_output_preset: str = "all"
    # Hold vertical gaze while the lids hide the pupil, for users whose gaze goes wrong when they squint
    gui_NEXT_squint_y_hold: bool = False
    # Headset (HMD) the models were trained for: ETVR / BSB / PSVR (shown as PSVR/TOBII)
    gui_model_variant: str = "ETVR"
    # NEXT model size within that headset's family, lightest to best: LITE / NORMAL / LARGE / XL
    gui_model_size: str = "NORMAL"
    # True once the user has manually picked a model variant
    gui_model_variant_user_set: bool = False
    gui_max_tracking_speed: int = 60
    # Multipliers on the final gaze output (0..2), set in Advanced
    gui_gaze_scale_x: float = 1.0
    gui_gaze_scale_y: float = 1.0
    # Raw OneEuroFilter parameters
    gui_min_cutoff: str = "0.003162"
    # Advanced: the two filter values are typed in directly and the Smoothing Intensity slider no longer derives them
    gui_one_euro_manual: bool = False
    gui_speed_coefficient: str = "1.5250"
    gui_smoothing_intensity: int = 50
    # "auto" (the Steam Frame default) sends to the PC Steam streams from; see osc/streaming_target.py
    gui_osc_address: str = "127.0.0.1"
    gui_osc_auto_on_frame: bool = False  # the one-time switch to "auto" on a Frame is done
    gui_osc_port: int = 9000
    gui_osc_receiver_port: int = 9001
    # Look for the EyeTrackVR Quest app on the LAN (quest_link)
    gui_quest_link: bool = True
    gui_osc_recenter_address: str = "/avatar/parameters/etvr_recenter"
    gui_osc_recalibrate_address: str = "/avatar/parameters/etvr_recalibrate"
    gui_recenter_eyes: bool = False
    gui_3d_calibration: bool = False
    grab_3d_point: bool = False
    tracker_single_eye: int = 0
    gui_AHRACP: int = 1
    gui_DADDYP: int = 5
    gui_RANSAC3DP: int = 6
    gui_LEAPP: int = 8
    gui_thresh_add: int = 11
    gui_update_check: bool = True
    # Also offer pre-release (beta) versions
    gui_update_beta: bool = False
    gui_update_skip_version: str = ""
    # Receive OSC from VRChat (in-game recenter and recalibrate)
    gui_ROSC: bool = True
    # Receive on any free port and let VRChat find it via OSCQuery (mDNS) instead of gui_osc_receiver_port
    gui_osc_oscquery: bool = True
    ibo_average_output_samples: int = 0
    leap_lid_close_threshold: float = DEFAULT_LID_CLOSE_THRESHOLD
    leap_lid_widen_threshold: float = DEFAULT_LID_WIDEN_THRESHOLD
    leap_lid_close_threshold_left: float = DEFAULT_LID_CLOSE_THRESHOLD
    leap_lid_close_threshold_right: float = DEFAULT_LID_CLOSE_THRESHOLD
    leap_lid_widen_threshold_left: float = DEFAULT_LID_WIDEN_THRESHOLD
    leap_lid_widen_threshold_right: float = DEFAULT_LID_WIDEN_THRESHOLD
    leap_lid_min_calibration_span: float = 0.02
    leap_calibration_duration: int = 15
    calibration_duration: int = 15
    osc_right_eye_close_address: str = "/avatar/parameters/RightEyeLidExpandedSqueeze"
    osc_left_eye_close_address: str = "/avatar/parameters/LeftEyeLidExpandedSqueeze"
    osc_left_eye_x_address: str = "/avatar/parameters/LeftEyeX"
    osc_right_eye_x_address: str = "/avatar/parameters/RightEyeX"
    osc_eyes_y_address: str = "/avatar/parameters/EyesY"
    osc_eyes_pupil_dilation_address: str = "/avatar/parameters/EyesDilation"
    osc_invert_eye_close: bool = False
    # gui_disable_gui (the GUI OFF button) is gone; old configs may still carry the key and pydantic ignores it

    gui_right_eye_dominant: bool = False
    gui_left_eye_dominant: bool = False
    # Off by default: velocity-based falloff mirrors the cleaner eye when the two tracked positions diverge
    gui_outer_side_falloff: bool = False
    gui_eye_dominant_diff_thresh: float = 0.3

    # Eyelid openness from the NEXT model while DADDY, AHRAC or RANSAC 3D tracks the gaze
    gui_NEXT_lid: bool = False
    gui_osc_vrcft_v1: bool = False
    gui_osc_vrcft_v2: bool = False
    gui_vrc_native: bool = False
    # Default output mode: send Unified Expressions straight to VRChat via the embedded PY-VRCFT port, replacing VRCFT
    gui_pyvrcft: bool = True
    # In pyVRCFT mode, also send VRChat's native face tracking payload to avatars built with the SDK's face tracking
    gui_pyvrcft_native_face: bool = True
    # Also share gaze with foveated rendering tools on this PC, alongside any output mode above
    gui_foveation_gaze: bool = True
    # Per-game DFR for SteamVR games: the PimaxMagic4All folder, and each game's choice by SteamVR app key: {"enabled"
    gui_dfr_tool_dir: str = ""
    gui_dfr_games: dict = {}
    # Turn per-game DFR on by itself in games with no saved choice
    gui_dfr_auto_enable: bool = False
    # EyeTrackVR's panel in the SteamVR dashboard
    gui_vr_dashboard: bool = True
    gui_pupil_dilation: bool = False

    gui_VRCFTModulePort: int = 8889
    gui_VRCFTModuleIPAddress: str = "127.0.0.1"
    # Gaze limits (degrees): the eye rotation that output gaze +-1 stands for
    gui_gaze_yaw_max_deg: float = 40.0
    gui_gaze_pitch_up_deg: float = 15.0
    gui_gaze_pitch_down_deg: float = 40.0
    gui_ShouldEmulateEyeWiden: bool = False
    gui_ShouldEmulateEyeSquint: bool = False
    gui_ShouldEmulateEyebrows: bool = False
    gui_WidenThresholdV1_min: float = 0.60
    gui_WidenThresholdV1_max: float = 1
    gui_WidenThresholdV2_min: float = 0.60
    gui_WidenThresholdV2_max: float = 1.05
    gui_SqueezeThresholdV1_min: float = 0.07
    gui_SqueezeThresholdV1_max: float = 0.5
    gui_SqueezeThresholdV2_min: float = 0.07
    gui_SqueezeThresholdV2_max: float = -1
    gui_EyebrowThresholdRising: float = 0.8
    gui_EyebrowThresholdLowering: float = 0.15
    gui_OutputMultiplier: float = 1
    gui_use_module: bool = False
    # Offer to send through VRCFaceTracking when it runs next to the pyVRCFT output; No turns it off
    gui_vrcft_offer: bool = True
    # With the pyVRCFT output: take Project Babble's mouth tracking on its OSC port and send it with the eyes
    gui_babble: bool = False
    gui_babble_port: int = 8888
    # Offer that when the Babble app runs without VRCFaceTracking; No turns it off
    gui_babble_offer: bool = True
    gui_use_gpu: bool = True  # simple checkbox vs drop down with cuda, openvino etc

    gui_openvr_autostart: bool = False
    # Run in background: start minimized at sign-in, minimize to the tray
    gui_background_mode: bool = False

    # Always "classic" (ellipse calibration); nothing reads it
    calib_mode: str = "classic"
    gui_use_overlay_cal: bool = True

    # Setup mode: "etvr", "bigscreen" (one picture with both eyes), "psvr_two" (PSVR2, a camera per eye) or "frame"
    gui_setup_mode: str = "etvr"
    # The first-run setup wizard (setup_wizard.py) was finished or skipped
    gui_setup_wizard_done: bool = False

    # UI language, as a locale code matching a file in the lang/ folder (e.g. "en", "es")
    gui_language: str = "en"
    # Light theme instead of the default dark one (ui_theme); applied at startup
    gui_light_mode: bool = False
    # True once the user has accepted the notice shown on first opening an Advanced settings page
    gui_advanced_acknowledged: bool = False

    @model_validator(mode="before")
    @classmethod
    def copy_legacy_leap_lid_thresholds(cls, data):
        if not isinstance(data, dict):
            return data

        if "leap_lid_close_threshold" in data:
            data.setdefault("leap_lid_close_threshold_left", data["leap_lid_close_threshold"])
            data.setdefault("leap_lid_close_threshold_right", data["leap_lid_close_threshold"])
        if "leap_lid_widen_threshold" in data:
            data.setdefault("leap_lid_widen_threshold_left", data["leap_lid_widen_threshold"])
            data.setdefault("leap_lid_widen_threshold_right", data["leap_lid_widen_threshold"])
        return data


def _atomic_write(path: str, text: str) -> None:
    directory = os.path.dirname(os.path.abspath(path))
    fd, tmp_path = tempfile.mkstemp(prefix=os.path.basename(path) + ".", suffix=".tmp", dir=directory)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as tmp_file:
            tmp_file.write(text)
            tmp_file.flush()
            os.fsync(tmp_file.fileno())
        # Windows refuses the replace while a reader holds the target open; that clears within milliseconds
        for attempt in range(10):
            try:
                os.replace(tmp_path, path)
                return
            except PermissionError:
                if attempt == 9:
                    raise
                time.sleep(0.02)
    except BaseException:
        try:
            os.remove(tmp_path)
        except OSError:
            pass
        raise


def _drop_invalid_field(data: dict, loc, parent: bool = False) -> str | None:
    # Delete from data the field a validation error at loc points at and return its dotted name
    model, node, steps = EyeTrackConfig, data, []  # steps: (container, key)
    found = True  # False: the error names a key that isn't in the data
    for part in loc:
        if not (isinstance(node, dict) and isinstance(part, str)):
            break
        if part not in model.model_fields or part not in node:
            # Already dropped for an earlier error on the same field, or recreated by a validator
            found = False
            break
        steps.append((node, part))
        annotation = model.model_fields[part].annotation
        if not (isinstance(annotation, type) and issubclass(annotation, BaseModel) and isinstance(node[part], dict)):
            break
        model, node = annotation, node[part]
    if not found and not parent:
        return None
    if found and parent:
        steps = steps[:-1]
    if not steps:
        return None
    container, key = steps[-1]
    del container[key]
    return ".".join(key for _, key in steps)


def _keep_corrupt_copy() -> None:
    # Keep the settings file that failed to load as eyetrack_settings.corrupt before anything saves over it
    path = os.path.splitext(CONFIG_FILE_NAME)[0] + ".corrupt"
    try:
        with open(CONFIG_FILE_NAME, "rb") as original:
            data = original.read()
        directory = os.path.dirname(os.path.abspath(path))
        fd, tmp_path = tempfile.mkstemp(prefix=os.path.basename(path) + ".", suffix=".tmp", dir=directory)
        try:
            with os.fdopen(fd, "wb") as tmp_file:
                tmp_file.write(data)
            os.replace(tmp_path, path)
        except BaseException:
            os.remove(tmp_path)
            raise
        logger.warning("Kept a copy of the unreadable settings as %s", path)
    except OSError as e:
        logger.warning("Could not keep a copy of the unreadable settings: %r", e)


class EyeTrackConfig(BaseModel):
    version: int = CURRENT_CONFIG_VERSION
    right_eye: EyeTrackCameraConfig = EyeTrackCameraConfig()
    left_eye: EyeTrackCameraConfig = EyeTrackCameraConfig()
    bsb2e: EyeTrackCameraConfig = EyeTrackCameraConfig()  # should we do independent per bsb eye?
    settings: EyeTrackSettingsConfig = EyeTrackSettingsConfig()
    eye_display_id: EyeId = EyeId.RIGHT
    _listeners: list = PrivateAttr(default_factory=list)
    _saving_disabled: bool = PrivateAttr(default=False)

    @staticmethod
    def _load_file(path: str) -> tuple["EyeTrackConfig", list[str]]:
        # The config in path and the dotted names of fields that were invalid and dropped
        with open(path, "r", encoding="utf-8") as settings_file:
            raw = json.load(settings_file)
        if not isinstance(raw, dict):
            raise TypeError(f"root is {type(raw).__name__}, expected object")
        data = _migrate_config_dict(raw)
        dropped = []
        while True:
            try:
                return EyeTrackConfig(**data), dropped
            except ValidationError as e:
                # One bad value must not cost every camera and calibration
                progress = False
                # A before-validator can recreate a dropped field; then the sub-model holding it goes instead
                for parent in (False, True):
                    for error in e.errors():
                        name = _drop_invalid_field(data, error["loc"], parent=parent)
                        if name is not None and name not in dropped:
                            logger.warning("Settings field %s is invalid (%s), using its default", name, error["msg"])
                            dropped.append(name)
                            progress = True
                    if progress:
                        break
                if not progress:
                    raise

    @staticmethod
    def load():
        if not os.path.exists(CONFIG_FILE_NAME):
            logger.info("No settings file, using base settings")
            return EyeTrackConfig()
        try:
            load_config, dropped = EyeTrackConfig._load_file(CONFIG_FILE_NAME)
            if dropped:
                _keep_corrupt_copy()
            return load_config
        except Exception as e:
            logger.warning("Failed to load settings file: %r", e)
        # main() saves straight after loading: keep what the user had first
        _keep_corrupt_copy()
        if os.path.exists(BACKUP_CONFIG_FILE_NAME):
            try:
                load_config, _ = EyeTrackConfig._load_file(BACKUP_CONFIG_FILE_NAME)
                logger.info("Using backup settings")
                return load_config
            except Exception as e:
                logger.warning("Failed to load backup settings file: %r", e)
        logger.info("Using base settings")
        return EyeTrackConfig()

    def validate_camera_address_conflict(self, eye_id, capture_source):
        match eye_id:
            case EyeId.RIGHT:
                if self.left_eye.capture_source == capture_source:
                    logger.warning(
                        "Capture source %s already in use by the left camera.",
                        capture_source,
                    )
                    return False
            case EyeId.LEFT:
                if self.right_eye.capture_source == capture_source:
                    logger.warning(
                        "Capture source %s already in use by the right camera.",
                        capture_source,
                    )
                    return False
            case _:
                return False
        return True

    def update_eye_model_config(self, eye_id: EyeId, data: dict, should_save=True, should_notify=True) -> bool:
        # A more granular method for updating a particular model

        # The app really doesn't like address clashes
        if "capture_source" in data and not self.validate_camera_address_conflict(eye_id, data["capture_source"]):
            return False

        match eye_id:
            case EyeId.RIGHT:
                changed = self.right_eye.update(data)
            case EyeId.LEFT:
                changed = self.left_eye.update(data)
            case _:
                return False

        if should_save:
            self.save()

        if should_notify:
            self.__notify_listeners(data, eye_id)

        return changed

    def update(self, data, save=False):
        # More of an internal method for modules to be able to update the config
        for field, value in data.items():
            setattr(self.settings, field, value)
        self.__notify_listeners(data)
        if save:
            self.save()

    def disable_saving(self):
        # Clear settings deleted the files: nothing may write them back while the app shuts down for its restart
        self._saving_disabled = True

    def save(self, *, write_backup: bool = True):
        # make sure this is only called if there is a change
        if self._saving_disabled:
            return
        with _SAVE_LOCK:
            data = json.dumps(self.model_dump(warnings=False))
            try:
                with open(CONFIG_FILE_NAME, "r", encoding="utf-8") as current:
                    previous = current.read()
            except (OSError, ValueError):
                previous = None
            unchanged = previous == data
            if write_backup and unchanged and os.path.exists(BACKUP_CONFIG_FILE_NAME):
                return
            if write_backup:
                # A corrupt main file must never overwrite a good backup
                if previous is not None:
                    try:
                        if isinstance(json.loads(previous), dict):
                            _atomic_write(BACKUP_CONFIG_FILE_NAME, previous)
                    except (OSError, ValueError):
                        pass
            else:
                # Clear settings: don't copy the old main file into the backup
                try:
                    _atomic_write(BACKUP_CONFIG_FILE_NAME, data)
                except OSError:
                    pass
            if unchanged:
                return
            _atomic_write(CONFIG_FILE_NAME, data)
        logger.info("Config saved successfully")

    def register_listener_callback(self, callback, eye_id: EyeId | None = None):
        logger.debug("Registering listener %s", callback)
        self._listeners.append((callback, eye_id))

    def __notify_listeners(self, data: dict, eye_id: EyeId | None = None):
        for listener, listener_eye in list(self._listeners):
            if eye_id is not None and listener_eye is not None and listener_eye != eye_id:
                continue
            listener(data)
