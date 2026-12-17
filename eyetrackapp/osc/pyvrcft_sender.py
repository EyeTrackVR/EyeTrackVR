# Beta "pyVRCFT" output mode

import logging
import math

from eye import EyeId
from osc.osc_message import OSCMessage

# The lid scale and its split into openness + EyeWide live with the classic sender
from osc.vrchat_osc_sender import (  # noqa: F401 (LID_* re-exported)
    LID_FULL_WIDE,
    LID_NORMAL_OPEN,
    VRChatOSCSender,
    brow_expression,
    lid_to_unified,
)

from pyvrcft import UnifiedTrackingData, VRCFTClient

logger = logging.getLogger(__name__)


def _finite(value, fallback: float) -> float:
    # float(value), or fallback (the previous value) if NaN/inf
    try:
        value = float(value)
    except (TypeError, ValueError):
        return fallback
    return value if math.isfinite(value) else fallback


# VRCFT carries pupils as a diameter in millimetres (v2/PupilDiameter* send mm * 0.1)
IRIS_DIAMETER_MM = 11.7
PUPIL_RATIO_MIN, PUPIL_RATIO_MAX = 0.15, 0.70


def dilation_to_mm(dilation: float) -> float:
    # 0..1 pupil dilation -> approximate pupil diameter in millimetres
    d = min(max(dilation, 0.0), 1.0)
    return IRIS_DIAMETER_MM * (PUPIL_RATIO_MIN + d * (PUPIL_RATIO_MAX - PUPIL_RATIO_MIN))


class PyVRCFTSender:
    def __init__(self):
        self.client: VRCFTClient | None = None
        self.data = UnifiedTrackingData()
        # Advertise eye tracking as active so VRCFT-style avatars enable it
        self.data.eye_tracking_active = True
        self.is_single_eye = False
        # Eyes that have delivered data (see _mirror_eye)
        self._eyes_seen: set = set()

    def start(self, config, send_host=None):
        # Spin up the embedded VRCFT client's background threads
        try:
            recv_port = int(config.gui_osc_receiver_port)
        except (TypeError, ValueError, OverflowError):
            recv_port = -1
        if not 1 <= recv_port <= 65535:
            logger.warning(
                "pyVRCFT: invalid OSC receiver port %r; relying on OSCQuery only",
                config.gui_osc_receiver_port,
            )
            recv_port = 0
        # OSCManager restarts this sender whenever gui_ROSC toggles, so this decision is re-made at runtime too
        if config.gui_ROSC:
            recv_port = 0
        send_host = str(send_host if send_host is not None else config.gui_osc_address)
        self.client = VRCFTClient(
            send_host=send_host,
            send_port=int(config.gui_osc_port),
            recv_port=recv_port,
            native_face=bool(config.gui_pyvrcft_native_face),
        )
        # Map normalized calibrated gaze to true FOV angles on the native /tracking/eye/LeftRightPitchYaw endpoint
        self.data.gaze_yaw_max_deg = float(config.gui_gaze_yaw_max_deg)
        self.data.gaze_pitch_up_deg = float(config.gui_gaze_pitch_up_deg)
        self.data.gaze_pitch_down_deg = float(config.gui_gaze_pitch_down_deg)

        self.client.start()
        logger.info(
            "pyVRCFT sender started -> %s:%s (recv :%s%s)",
            send_host,
            config.gui_osc_port,
            recv_port,
            " [OSCQuery-only, ROSC owns receiver]" if config.gui_ROSC else "",
        )

    def stop(self):
        if self.client is not None:
            self.client.stop()
            self.client = None
            logger.info("pyVRCFT sender stopped")

    def _mirror_eye(self, eye_id) -> bool:
        # Two cameras configured but only this eye has delivered data so far: drive both eyes from it
        return self._eyes_seen == {eye_id}

    @staticmethod
    def _apply_eye(eye, eye_info, openness, native_openness):
        eye.gaze = (_finite(eye_info.x, eye.gaze_x), _finite(eye_info.y, eye.gaze_y))
        eye.openness = _finite(openness, eye.openness)
        eye.native_openness = _finite(native_openness, eye.native_openness)
        # VRCFT works in millimetres: the per-eye v2/PupilDiameter* params are the diameter itself
        dilation = _finite(eye_info.pupil_dilation, float("nan"))
        if math.isfinite(dilation):
            eye.pupil_diameter_mm = dilation_to_mm(dilation)

    def _set_shape(self, name: str, value) -> None:
        self.data.shapes[name] = _finite(value, self.data.shapes[name])

    def output_osc_info(self, osc_message: OSCMessage, main_config, config):
        if self.client is None:
            return
        eye_id, eye_info = osc_message.data
        self.is_single_eye = VRChatOSCSender.get_is_single_eye(main_config.eye_display_id)

        # eye_info.blink is the lid value
        raw_lid = _finite(eye_info.blink, float("nan"))
        if math.isnan(raw_lid):
            openness = wide = native_openness = float("nan")  # _finite below holds the last values
        else:
            lid = 1.0 - raw_lid if config.osc_invert_eye_close else raw_lid
            openness, wide = lid_to_unified(lid)
            native_openness = lid_to_unified(raw_lid)[0]
        squeeze = eye_info.squeeze

        if eye_id in (EyeId.LEFT, EyeId.RIGHT):
            self._eyes_seen.add(eye_id)
        sides = []
        if self.is_single_eye or self._mirror_eye(eye_id):
            sides = [(self.data.eye.left, "Left"), (self.data.eye.right, "Right")]
        elif eye_id == EyeId.LEFT:
            sides = [(self.data.eye.left, "Left")]
        elif eye_id == EyeId.RIGHT:
            sides = [(self.data.eye.right, "Right")]
        for eye, side in sides:
            self._apply_eye(eye, eye_info, openness, native_openness)
            self._set_shape(f"EyeWide{side}", wide)
            self._set_shape(f"EyeSquint{side}", squeeze)
            self._set_shape(f"CheekSquint{side}", squeeze)

        # Marks the shared frame dirty; the port's send thread recomputes the full parameter set once per tick
        self.client.update_tracking(self.data)

    def output_eyebrow_info(self, eye_id, brow_val: float, main_config):
        if self.client is None:
            return
        is_single = VRChatOSCSender.get_is_single_eye(main_config.eye_display_id) or self._mirror_eye(eye_id)
        # The other modes drive v2/BrowExpression directly
        expr = brow_expression(brow_val)
        if expr is None:
            return  # NaN/inf: keep the last brow shapes
        up, down = max(expr, 0.0), max(-expr, 0.0)
        sides = [
            s
            for s, on in (("Left", is_single or eye_id == EyeId.LEFT), ("Right", is_single or eye_id == EyeId.RIGHT))
            if on
        ]
        for side in sides:
            self._set_shape(f"BrowInnerUp{side}", up)
            self._set_shape(f"BrowOuterUp{side}", up)
            self._set_shape(f"BrowLowerer{side}", down)
            self._set_shape(f"BrowPinch{side}", down)
        self.client.update_tracking(self.data)
