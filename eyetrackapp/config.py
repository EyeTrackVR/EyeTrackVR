"""
------------------------------------------------------------------------------------------------------

                                               ,@@@@@@
                                            @@@@@@@@@@@            @@@
                                          @@@@@@@@@@@@      @@@@@@@@@@@
                                        @@@@@@@@@@@@@   @@@@@@@@@@@@@@
                                      @@@@@@@/         ,@@@@@@@@@@@@@
                                         /@@@@@@@@@@@@@@@  @@@@@@@@
                                    @@@@@@@@@@@@@@@@@@@@@@@@ @@@@@
                                @@@@@@@@                @@@@@
                              ,@@@                        @@@@&
                                             @@@@@@.       @@@@
                                   @@@     @@@@@@@@@/      @@@@@
                                   ,@@@.     @@@@@@((@     @@@@(
                                   //@@@        ,,  @@@@  @@@@@
                                   @@@(                @@@@@@@
                                   @@@  @          @@@@@@@@#
                                       @@@@@@@@@@@@@@@@@
                                      @@@@@@@@@@@@@(

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
------------------------------------------------------------------------------------------------------
"""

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

# Eye threads, LEAP, calibration workers and the Tk thread all call save().
_SAVE_LOCK = threading.Lock()

# The folder is decided in utils.user_data (shared with calibration files and
# the SteamVR manifest).
CONFIG_FILE_NAME: str = user_data_path("eyetrack_settings.json")
BACKUP_CONFIG_FILE_NAME: str = user_data_path("eyetrack_settings.backup")
DEFAULT_LID_CLOSE_THRESHOLD = 0.1
DEFAULT_LID_WIDEN_THRESHOLD = 0.9

# Bump this whenever a release changes the *semantics* of an existing field
# (renames, metric reworks, etc.) so that configs from older versions can be
# migrated rather than silently misinterpreted. New fields with safe defaults
# do NOT need a bump; pydantic fills those in automatically.
#
# Migration history:
#   1 -> 2: leap lid metric was reworked alongside per-eye lid thresholds. Old
#           configs may carry stale leap_calibration_percentile_* values whose
#           semantics no longer match leap.py's expectations, but the new
#           leap_lid_metric_version field defaults to the current version on
#           load, so the in-code "metric changed, recalibrate" guard misses
#           them. Wipe the stored calibration on this hop to force a fresh one.
#   2 -> 3: NEXT classic calibration became available by default but only
#           applies after NEXT itself has been calibrated. Preserve an existing
#           opted-in NEXT calibration without treating classical-tracker fits
#           as NEXT fits.
#   3 -> 4: "NEXT BSB (stereo)" stopped being its own tracker; NEXT picks the
#           mono or stereo model itself.
#   4 -> 5: gui_NEXT_calibration (the legacy ellipse path for NEXT) is
#           removed. Smart Calib is now tied to the tracker: forced on for
#           NEXT, off for everything else. The stored value was never a user
#           choice (no GUI control ever existed) and defaulted True, which
#           both routed Start Calibration to the ellipse spiral and blocked
#           the Smart Calib transform from being applied.
#   5 -> 6: the NEXT model selector split into a headset (gui_model_variant)
#           and a model size (gui_model_size). "<HMD> LITE" variants become
#           headset <HMD> at size LITE, and TOBII folds into PSVR (one shared
#           model family).
#   7 -> 8: the HSF, HSRAC and ASHSF trackers were removed. A config that had
#           only those selected moves to AHRAC, the remaining pupil tracker
#           that uses the same saved calibration.
#   8 -> 9: the L/R eyelid and eyebrow sync default rose from 50 to 55. Sliders
#           still at the old default move with it; a changed one is kept.
CURRENT_CONFIG_VERSION: int = 9


def _migrate_config_dict(data: dict) -> dict:
    """Apply forward migrations to a raw config dict so it conforms to the
    current schema's semantic expectations. Mutates and returns ``data``.

    Migrations are idempotent and stack: a config at v1 will run every
    migration step in order up to ``CURRENT_CONFIG_VERSION``."""
    if not isinstance(data, dict):
        return data
    stored = data.get("version", 1)
    try:
        stored = int(stored)
    except (TypeError, ValueError):
        stored = 1

    if stored < 2:
        # Reset leap lid calibration on every eye-config-shaped subtree.
        # We don't enumerate them by name because bsb2e exists and future
        # eyes may be added; we just clear any dict that looks like an eye
        # camera config.
        for key in ("left_eye", "right_eye", "bsb2e"):
            eye = data.get(key)
            if isinstance(eye, dict):
                eye["leap_calibrated"] = False
                eye["leap_calibration_percentile_90"] = 0
                eye["leap_calibration_percentile_2"] = 0
                # Force the in-code metric-version guard to recognise this as
                # pre-versioning data; leap.py will bump it on the next frame.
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
        # "NEXT BSB (stereo)" is no longer a separate tracker: NEXT itself runs
        # the stereo model whenever both eyes are streaming and the mono model
        # otherwise. Anyone who had the stereo tracker selected just becomes a
        # NEXT user, which keeps stereo behavior on a two-eye setup.
        settings = data.get("settings")
        if isinstance(settings, dict) and settings.get("gui_NEXT_BSB"):
            settings["gui_NEXT_BSB"] = False
            settings["gui_NEXT"] = True
            logger.info("Migrated config from v3: NEXT BSB folded into NEXT")

    if stored < 5:
        # NEXT calibration moved to Smart Calib for good: gui_NEXT_calibration
        # (the legacy ellipse path, never exposed in the GUI) is dropped rather
        # than carried forward, so a stored True can no longer route Start
        # Calibration to the spiral or suppress the Smart Calib fit.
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
        # Auto port (OSCQuery) became the default receive mode; it used to be an
        # opt-in, so configs from before saved it off without anyone choosing that.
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
    """A typed camera address without a scheme, as a URL. Only a bare host gets the
    trailing slash: added to a path ("host:8080/stream") it asks for another page."""
    return f"http://{address}" if "/" in address else f"http://{address}/"


class EyeTrackCameraConfig(BaseModel):
    gui_rotation_ui_padding: bool = False
    rotation_angle: int = 0
    roi_window_x: int = 0
    roi_window_y: int = 0
    roi_window_w: int = 240
    roi_window_h: int = 240
    # Stamp set by the Bigscreen auto-crop so we know which (frame_w, frame_h)
    # the current ROI was derived from. None means "user-set or not yet auto-
    # cropped": auto-crop refuses to touch an ROI unless the stamp matches a
    # previous auto-apply we made, or the ROI looks untouched-default.
    bigscreen_auto_crop_frame: Union[List[int], None] = None
    # Optional crop and flips of this camera's picture for NEXT, used only while
    # gui_next_crop_enabled is on (see utils/next_view.py). next_crop is
    # [x, y, w, h] in fractions of the unturned picture; None is all of it.
    next_crop: list[Annotated[FiniteFloat, Strict()]] | None = Field(default=None, min_length=4, max_length=4)
    next_flip_h: bool = False
    next_flip_v: bool = False
    # focal_length is in PIXELS (pye3d's CameraModel expects pixel focal length,
    # not millimeters). Default 30 px works for the typical low-res IR tracker
    # cams shipped with ETVR. Field name preserved for backward compatibility
    # with existing eyetrack_settings.json files.
    focal_length: int = 30
    capture_source: Union[int, str, None] = None
    calib_axes: Union[List[float], None] = None
    calib_evecs: Union[List[List[float]], None] = None
    calib_center: Union[List[float], None] = None
    calib_XOFF: Union[float, None] = None
    calib_YOFF: Union[float, None] = None
    calibration_points: List[List[Union[float, None]]] = []
    calibration_points_3d: List[List[Union[float, None]]] = []
    # Prevent a calibration fitted for LEAP/another pixel tracker from being
    # applied to NEXT merely because classic NEXT calibration is available.
    next_classic_calibration_active: bool = False
    leap_calibration_percentile_90: float = 0
    leap_calibration_percentile_2: float = 0
    leap_calibrated: bool = False
    leap_lid_metric_version: int = 1
    # Bumped by the "Redo Eyelid Calib" button. LEAP_C tracks the last value
    # it saw and resets its sampling window when the two diverge, forcing a
    # fresh calibration without restarting the app or fiddling with the
    # metric-version migration mechanism.
    leap_calib_request_seq: int = 0
    # NEXT Smart Calibration: the fitted transform from the raw NEXT model gaze
    # (right/up positive, [-1, 1]) to gaze. next_smartcal_warp names the space
    # the fit lives in: "angle" (current fits) maps to true gaze angle, with
    # next_smartcal_w = [w11, w12, w21, w22, y0, w22_up] (plus the model
    # saturation it undoes first, when it uses one) and next_smartcal_b =
    # [b1, b2]; None / "atanh" are legacy affines straight onto output gaze
    # with a 4-value w, saved by older builds. See the next_smartcal module
    # header. All None until "NEXT Smart Calib".
    next_smartcal_w: Union[List[float], None] = None
    next_smartcal_b: Union[List[float], None] = None
    next_smartcal_warp: Union[str, None] = None
    # The gaze the model gave when the fit was made: "tan" (tangent of the gaze
    # angle, exports stamped gaze_space=tan) or None / "norm" (a position in the
    # collection overlay's range). A fit is ignored on the other kind of model.
    next_smartcal_gaze_space: Union[str, None] = None
    # NEXT Smart Calibration, lid/brow half: the user's neutral raw readings,
    # captured across the same dot sequence (the face is at rest the whole time,
    # so every dot is a neutral sample). Each is the anchor of a piecewise-linear
    # remap that maps neutral onto NEXT_SMARTCAL_LID_TARGET / _BROW_TARGET while
    # pinning 0 -> 0 and 1 -> 1. None until "NEXT Smart Calib" runs with
    # gui_NEXT_calib_lids_brows enabled. See next_smartcal.
    next_smartcal_lid_neutral: Union[float, None] = None
    next_smartcal_brow_neutral: Union[float, None] = None
    # The model every next_smartcal_* value above was made on: its file name
    # (next_model.calibration_model_name). They apply on that model only and
    # are off, but kept, while another one runs. None = saved by a build that
    # did not record it, which no model matches.
    next_smartcal_model: Union[str, None] = None

    @field_validator("calib_axes", "calib_evecs", "calib_center", mode="before")
    @classmethod
    def convert_numpy_to_list(cls, v):
        """Convert NumPy arrays to lists for JSON serialization and handle invalid values"""
        if v is None:
            return None
        # Handle invalid scalar values (e.g., integer 0 from corrupted config files)
        # These should be treated as None (uncalibrated)
        if isinstance(v, int) and v == 0:
            return None
        if isinstance(v, np.ndarray):
            return v.tolist()
        if hasattr(v, "tolist") and callable(v.tolist):
            return v.tolist()
        return v

    @field_serializer("calib_axes", "calib_evecs", "calib_center")
    def serialize_arrays(self, value):
        """Serialize arrays to lists when saving"""
        if value is None:
            return None
        if isinstance(value, np.ndarray):
            return value.tolist()
        if hasattr(value, "tolist") and callable(value.tolist):
            return value.tolist()
        return value

    def get_calib_axes_array(self) -> Union[np.ndarray, None]:
        """Get calib_axes as a NumPy array"""
        if self.calib_axes is None:
            return None
        return np.array(self.calib_axes, dtype=float)

    def get_calib_evecs_array(self) -> Union[np.ndarray, None]:
        """Get calib_evecs as a NumPy array"""
        if self.calib_evecs is None:
            return None
        return np.array(self.calib_evecs, dtype=float)

    def get_calib_center_array(self) -> Union[np.ndarray, None]:
        """Get calib_center as a NumPy array"""
        if self.calib_center is None:
            return None
        return np.array(self.calib_center, dtype=float)

    def set_calibration_data(self, axes: np.ndarray, evecs: np.ndarray, center: np.ndarray):
        """Set all calibration data from NumPy arrays (auto-converts to lists)"""
        self.calib_axes = axes.tolist()
        self.calib_evecs = evecs.tolist()
        self.calib_center = center.tolist()

    def has_calibration_data(self) -> bool:
        """Check if calibration data is present"""
        return self.calib_axes is not None and self.calib_evecs is not None and self.calib_center is not None

    def update_capture_source(self, new_camera_address: str):
        # UVC index 0 is a valid source but falsy: test for it before "empty".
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

        # We were passed a host/IP camera address; normalize it to a URL once.
        if len(new_camera_address) > 5:
            self.capture_source = http_source_url(new_camera_address)
            return

        self.capture_source = new_camera_address

    def update(self, data: dict[str, Any]) -> bool:
        """
        Updates the model one field at a time based on the provided data dict.
        """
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
    # NEXT end-to-end model. Runs the stereo model (both eyes in one pass) while
    # two eyes are streaming and the mono model (one eye per pass) otherwise.
    gui_NEXT: bool = True
    # Apply each camera's next_crop and next_flip_h/v before NEXT. For the few
    # cameras that need it; off, NEXT gets the whole picture.
    gui_next_crop_enabled: bool = False
    # Retired: the separate "NEXT BSB (stereo)" tracker, folded into gui_NEXT by
    # the v4 config migration. Kept so old configs still load.
    gui_NEXT_BSB: bool = False
    # gui_NEXT_calibration (the legacy ellipse path for NEXT) is gone: Smart
    # Calib is now tied to the tracker, forced on for NEXT and off for every
    # other tracker. Old configs may still carry the key; pydantic ignores it.
    # Also calibrate eyelid and eyebrow during NEXT Smart Calib: the face is
    # neutral throughout the dot sequence, so those captures anchor "normal
    # open" / "neutral brow" to their target output values.
    gui_NEXT_calib_lids_brows: bool = True
    # Keep each Smart Calib run in logs/smartcal (next_smartcal.save_recording):
    # numbers only (time, raw gaze, lid, brow, the result), the newest 20
    # runs. On by default, because a calibration that went wrong can only be
    # looked into from the run itself, and off for users who do not want it
    # in the log folder they attach to bug reports.
    gui_NEXT_smartcal_recording: bool = True
    # NEXT user refinement (next_refinement), app-side state only, keyed to the
    # model it was fitted on. next_refine_gaze: the per-session gaze adapter
    # (an opaque payload), refitted by every Smart Calib run and cleared with
    # its reset.
    # next_refine_expression: the per-user lid surface (relaxed and closed
    # lid), relaxed brow and pupil range from "Refine Expressions", kept across
    # sessions and Smart Calib runs until cleared. gui_NEXT_refine_pupil adds the
    # optional bright/dim pupil steps to that capture.
    next_refine_gaze: Union[str, None] = None
    next_refine_expression: Union[dict, None] = None
    gui_NEXT_refine_pupil: bool = False
    # Left/right sync on the shared NEXT model, 0..100 per channel: small L/R
    # differences read as their average, clear ones (winks, one-sided raises)
    # pass through. 0 = off, higher holds the eyes together over larger
    # differences. See next_eye_coupling.sync_range.
    gui_NEXT_lid_sync: int = DEFAULT_SYNC
    gui_NEXT_brow_sync: int = DEFAULT_SYNC
    # What the avatar's eyes get from the shared Hybrid model (next_eye_gaze):
    # "fused" = one shared gaze for both (default), "independent" = each eye
    # its own monocular gaze (strabismus: show the real deviation), "dominant"
    # = both eyes follow gui_NEXT_dominant_eye ("left"/"right"), which is also
    # the eye Smart Calib and recenter use in the two per-eye modes.
    gui_NEXT_gaze_mode: str = "fused"
    gui_NEXT_dominant_eye: str = "left"
    # Hold vertical gaze while the lids hide the pupil, for users whose gaze
    # goes wrong when they squint (next_eye_gaze.SquintYHold).
    gui_NEXT_squint_y_hold: bool = False
    # Headset (HMD) the models were trained for: ETVR / BSB / PSVR (shown as
    # PSVR/TOBII). PSVR is a manual NEXT-only choice; setup-mode auto-selection remains
    # limited to ETVR and BSB. Selects the NEXT Hybrid family.
    gui_model_variant: str = "ETVR"
    # NEXT model size within that headset's family, lightest to best:
    # LITE / NORMAL / LARGE / XL (see next_model.MODEL_SIZES).
    gui_model_size: str = "NORMAL"
    # True once the user has manually picked a model variant. While False, the
    # variant tracks the main-tracking setup mode (bigscreen -> BSB, etvr -> ETVR).
    gui_model_variant_user_set: bool = False
    gui_max_tracking_speed: int = 60
    # Multipliers on the final gaze output (0..2), set in Advanced.
    gui_gaze_scale_x: float = 1.0
    gui_gaze_scale_y: float = 1.0
    # Raw OneEuroFilter parameters. Surface in the GUI is a single
    # "Smoothing Intensity" slider (0..100) that derives these via the curve in
    # OneEuroSettingsModule. Kept as fields here because eye_processor / leap /
    # ibo all read them directly on startup.
    gui_min_cutoff: str = "0.003162"
    # Advanced: the two filter values are typed in directly and the Smoothing
    # Intensity slider no longer derives them.
    gui_one_euro_manual: bool = False
    gui_speed_coefficient: str = "1.5250"
    gui_smoothing_intensity: int = 50
    # "auto" (the Steam Frame default) sends to the PC Steam streams from; see
    # osc/streaming_target.py.
    gui_osc_address: str = "127.0.0.1"
    gui_osc_auto_on_frame: bool = False  # the one-time switch to "auto" on a Frame is done
    gui_osc_port: int = 9000
    gui_osc_receiver_port: int = 9001
    # Look for the EyeTrackVR Quest app on the LAN (quest_link).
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
    # Also offer pre-release (beta) versions. Someone already on a pre-release gets them
    # either way (utils/updater.py). "Skip this version" in the update window is remembered.
    gui_update_beta: bool = False
    gui_update_skip_version: str = ""
    # Receive OSC from VRChat (in-game recenter and recalibrate). On for new configs;
    # one saved while it was off by default keeps its own value.
    gui_ROSC: bool = True
    # Receive on any free port and let VRChat find it via OSCQuery (mDNS)
    # instead of gui_osc_receiver_port. Only with VRChat on this PC: one on
    # another machine, or OSCQuery failing to start, gets the fixed port.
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
    # gui_disable_gui (the GUI OFF button) is gone; old configs may still carry
    # the key and pydantic ignores it.

    gui_right_eye_dominant: bool = False
    gui_left_eye_dominant: bool = False
    # Off by default: velocity-based falloff mirrors the cleaner eye when the
    # two tracked positions diverge, which hides one eye's real motion. Opt in
    # from General Settings when a mismatched pair of cameras needs it.
    gui_outer_side_falloff: bool = False
    gui_eye_dominant_diff_thresh: float = 0.3

    # Eyelid openness from the NEXT model while DADDY, AHRAC or RANSAC 3D tracks
    # the gaze. NEXT and LEAP read their own lids.
    gui_NEXT_lid: bool = False
    gui_osc_vrcft_v1: bool = False
    gui_osc_vrcft_v2: bool = False
    gui_vrc_native: bool = False
    # Default output mode: send Unified Expressions straight to VRChat via the
    # embedded PY-VRCFT port (osc/pyvrcft_sender.py), replacing VRCFT. Auto-adapts
    # to v2 / legacy v1 / native-eye avatars from one tracking frame.
    gui_pyvrcft: bool = True
    # In pyVRCFT mode, also send VRChat's native face tracking payload
    # (/tracking/face/v1) to avatars built with the SDK's face tracking. Turn
    # off if another app sends it (it carries every key, so they would fight).
    gui_pyvrcft_native_face: bool = True
    # Also share gaze with foveated rendering tools on this PC (PimaxMagic4All
    # on UDP 9020 and the gaze shared memory, osc/foveation_gaze_sender.py),
    # alongside any output mode above.
    gui_foveation_gaze: bool = True
    # Per-game DFR for SteamVR games (Windows, ovr/dfr.py): the PimaxMagic4All folder,
    # and each game's choice by SteamVR app key: {"enabled": bool, "mode": str, "name": str}.
    # Games are off until turned on.
    gui_dfr_tool_dir: str = ""
    gui_dfr_games: dict = {}
    # Turn per-game DFR on by itself in games with no saved choice (never over a saved one,
    # never where the anti-cheat check couldn't look). Offered by the setup wizard.
    gui_dfr_auto_enable: bool = False
    # EyeTrackVR's panel in the SteamVR dashboard (ovr/vr_dashboard.py): recenter, refine,
    # calibrate and the per-game DFR switch from inside the headset.
    gui_vr_dashboard: bool = True
    gui_pupil_dilation: bool = False

    gui_VRCFTModulePort: int = 8889
    gui_VRCFTModuleIPAddress: str = "127.0.0.1"
    # Gaze limits (degrees): the eye rotation that output gaze +-1 stands for.
    # Smart Calib measures the true gaze angle and outputs it as a fraction of
    # these (next_smartcal.smartcal_tangents_to_gaze); the pyVRCFT native
    # /tracking/eye/LeftRightPitchYaw endpoint, the foveation outputs and the
    # gaze preview turn gaze back into the angle with atan(gaze * tan(limit)),
    # so those always get the measured angle whatever the limits are. The
    # limits decide where the normalized eye parameters reach +-1 (the avatar
    # rig owns what +-1 rotates to there). Up is far smaller than the rest
    # because upward eye rotation is. Changing them needs no recalibration.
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
    gui_use_gpu: bool = True  # simple checkbox vs drop down with cuda, openvino etc.

    gui_openvr_autostart: bool = False
    # Run in background (background_mode.py): start minimized at sign-in, minimize to the
    # tray, and only track while a VR game runs or the window is open.
    gui_background_mode: bool = False

    # Always "classic" (ellipse calibration); nothing reads it. Kept because the
    # calibration entry points still assign it, and assigning a field the model
    # doesn't declare raises. Stale "express"/"robust" values in old files are inert.
    calib_mode: str = "classic"
    gui_use_overlay_cal: bool = True

    # Setup mode picked on the Tracking tab. Persisted so a user who picked
    # Bigscreen Beyond doesn't relaunch into normal ETVR mode (which would
    # then load whatever was saved as the right eye's source, in BSB that's
    # the same camera as the left, producing the "both eyes on one webcam"
    # state). "etvr", "bigscreen" or "frame" (Steam Frame built-in eye cameras,
    # only valid on the headset; see frame_eye.py).
    gui_setup_mode: str = "etvr"
    # The first-run setup wizard (setup_wizard.py) was finished or skipped. Configs
    # that already have a camera source get it set at startup and never auto-open it.
    gui_setup_wizard_done: bool = False

    # UI language, as a locale code matching a file in the lang/ folder
    # (e.g. "en", "es"). Default English. Applied at startup by
    # localization.init_localization(); changing it in the GUI prompts a
    # restart. See localization.py.
    gui_language: str = "en"
    # Light theme instead of the default dark one (ui_theme); applied at startup.
    gui_light_mode: bool = False
    # True once the user has accepted the notice shown on first opening an
    # Advanced settings page (BaseSettingsWidget._build_advanced_notice).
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
        # Windows refuses the replace while a reader (or AV scanner) holds the
        # target open; that clears within milliseconds.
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
    """Delete from ``data`` the field a validation error at ``loc`` points at and
    return its dotted name (None when nothing could be dropped).

    Descends only through sub-model dicts, so a bad list item or dict entry
    drops its whole field and an error on a sub-model itself drops that
    sub-model. With ``parent`` the sub-model holding the field goes instead."""
    model, node, steps = EyeTrackConfig, data, []  # steps: (container, key)
    found = True  # False: the error names a key that isn't in the data
    for part in loc:
        if not (isinstance(node, dict) and isinstance(part, str)):
            break
        if part not in model.model_fields or part not in node:
            # Already dropped for an earlier error on the same field (one per
            # list item or union member), or recreated by a validator.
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
    """Keep the settings file that failed to load (fully or in part) as
    eyetrack_settings.corrupt before anything saves over it. Raw bytes: it may
    not even be UTF-8. Never fails the load."""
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
        """The config in ``path`` and the dotted names of fields that were
        invalid and dropped (so they take their defaults)."""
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
                # One bad value must not cost every camera and calibration:
                # drop just the offending fields and try again.
                progress = False
                # A before-validator can recreate a dropped field (the legacy
                # leap thresholds); then the sub-model holding it goes instead.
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
        # main() saves straight after loading: keep what the user had first.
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
        """
        A more granular method for updating a particular model so that everything that relies on it
        will get notified about any changes. This acts like a small pub-sub layer:
        listeners receive the changed keys and decide whether they are relevant.
        """

        # The app really doesn't like address clashes, so we have to validate it as soon as possible
        # otherwise we crash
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
        """
        More of an internal method for modules to be able to update the config
        and have other parts of the system react to changes
        """
        for field, value in data.items():
            setattr(self.settings, field, value)
        self.__notify_listeners(data)
        if save:
            self.save()

    def disable_saving(self):
        """Clear settings deleted the files: nothing may write them back while
        the app shuts down for its restart."""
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
                # A corrupt main file must never overwrite a good backup.
                if previous is not None:
                    try:
                        if isinstance(json.loads(previous), dict):
                            _atomic_write(BACKUP_CONFIG_FILE_NAME, previous)
                    except (OSError, ValueError):
                        pass
            else:
                # Clear settings: don't copy the old main file into the backup,
                # and overwrite any surviving backup with the fresh defaults.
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
