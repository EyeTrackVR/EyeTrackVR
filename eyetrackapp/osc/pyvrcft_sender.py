"""
Beta "pyVRCFT" output mode.

Instead of emitting a handful of hard-coded ``/avatar/parameters/v2/*`` messages
(the VRCFT-v2 mode) or feeding an external VRCFaceTracking module, this sender
embeds the PY-VRCFT port (vendored under ``eyetrackapp/pyvrcft``) and talks to
VRChat the same way VRCFaceTracking does: it discovers the active avatar via
OSCQuery/mDNS, resolves which Unified Expressions parameters the avatar actually
declares (and whether each wants float / bool / binary-bit encoding), and streams
send-on-change OSC bundles to VRChat's input port.

This *replaces* VRCFT for eye tracking. Do not run VRCFT alongside it. Because
the port owns its own background send/receive threads, this sender is driven
purely by updating a shared ``UnifiedTrackingData`` frame; the actual OSC output
happens on the port's own send thread (woken by each update, at most ~100 Hz),
decoupled from tracking framerate.
"""

import logging
import math

from eye import EyeId
from osc.osc_message import OSCMessage

# The lid scale (0.75 = normally open) and its split into openness + EyeWide
# live with the classic sender, whose native EyesClosedAmount uses them too.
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
    """float(value), or ``fallback`` (the previous value) if NaN/inf.

    Holding the last good value keeps the avatar steady through a bad frame,
    and keeps NaN out of the port's stateful pupil min/max normalization.
    """
    try:
        value = float(value)
    except (TypeError, ValueError):
        return fallback
    return value if math.isfinite(value) else fallback


# VRCFT carries pupils as a diameter in millimetres (v2/PupilDiameter* send
# mm * 0.1). EyeTrackVR's pupil_dilation is 0 (constricted) .. 1 (dilated); for
# NEXT's pupil head that is the pupil/iris diameter ratio 0.15 .. 0.70 (the
# export's pupil_scale), so with an average 11.7 mm iris it spans ~1.8 .. 8.2 mm,
# the physiological range. The image-based estimate uses the same 0..1 scale.
IRIS_DIAMETER_MM = 11.7
PUPIL_RATIO_MIN, PUPIL_RATIO_MAX = 0.15, 0.70


def dilation_to_mm(dilation: float) -> float:
    """0..1 pupil dilation -> approximate pupil diameter in millimetres."""
    d = min(max(dilation, 0.0), 1.0)
    return IRIS_DIAMETER_MM * (PUPIL_RATIO_MIN + d * (PUPIL_RATIO_MAX - PUPIL_RATIO_MIN))


class PyVRCFTSender:
    def __init__(self):
        self.client: VRCFTClient | None = None
        self.data = UnifiedTrackingData()
        # Advertise eye tracking as active so VRCFT-style avatars enable it.
        self.data.eye_tracking_active = True
        self.is_single_eye = False
        # Eyes that have delivered data (see _mirror_eye).
        self._eyes_seen: set = set()

    def start(self, config, send_host=None):
        """Spin up the embedded VRCFT client's background threads.

        Sends to VRChat's OSC input (gui_osc_address:gui_osc_port) and listens
        on the OSC receiver port for /avatar/change. If that port is already
        bound (e.g. a real VRCFT install), the port silently disables receive
        and falls back to OSCQuery/mDNS avatar discovery.

        When EyeTrackVR's own OSC receiver is enabled (gui_ROSC) it owns the
        receiver port for in-VR recenter/recalibrate, and it is set up *after*
        this sender. We yield that port here with an ephemeral bind and let the
        embedded port rely on OSCQuery for avatar detection instead of fighting
        for it.
        """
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
        # OSCManager restarts this sender whenever gui_ROSC toggles, so this
        # decision is re-made (and the port released) at runtime too.
        if config.gui_ROSC:
            recv_port = 0
        send_host = str(send_host if send_host is not None else config.gui_osc_address)
        self.client = VRCFTClient(
            send_host=send_host,
            send_port=int(config.gui_osc_port),
            recv_port=recv_port,
            native_face=bool(config.gui_pyvrcft_native_face),
        )
        # Map normalized calibrated gaze (±1) to true FOV angles on the native
        # /tracking/eye/LeftRightPitchYaw endpoint, so full gaze reflects the
        # real headset/calibration FOV instead of VRCFT's default 45°. Mirrors
        # the overlay finetune FOV caps. Normalized v1/v2 params are unaffected.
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
        """Two cameras configured but only this eye has delivered data so far
        (the other is unplugged or still connecting): drive both eyes from it."""
        return self._eyes_seen == {eye_id}

    @staticmethod
    def _apply_eye(eye, eye_info, openness, native_openness):
        eye.gaze = (_finite(eye_info.x, eye.gaze_x), _finite(eye_info.y, eye.gaze_y))
        eye.openness = _finite(openness, eye.openness)
        eye.native_openness = _finite(native_openness, eye.native_openness)
        # VRCFT works in millimetres: the per-eye v2/PupilDiameter* params are
        # the diameter itself, and v2/PupilDilation / face v1 come from the
        # port's stateful min/max normalization of it (as in VRCFT).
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

        # eye_info.blink is the lid value (0 closed, 0.75 open, >0.75 wide);
        # mirror the eyelid inversion setting the other modes apply via
        # _eyelid_transformer, then split it into openness + EyeWide. VRChat's
        # native eyelid endpoints mean 1 = closed whatever the avatar does, so
        # they get the un-inverted openness (as the classic native sender does).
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

        # Marks the shared frame dirty; the port's send thread recomputes the
        # full parameter set once per tick and puts only changed values on the wire.
        self.client.update_tracking(self.data)

    def output_eyebrow_info(self, eye_id, brow_val: float, main_config):
        if self.client is None:
            return
        is_single = VRChatOSCSender.get_is_single_eye(main_config.eye_display_id) or self._mirror_eye(eye_id)
        # The other modes drive v2/BrowExpression directly. Here we set the
        # underlying brow shapes so the pipeline derives the same value:
        # BrowExpression = min(1, innerUp*0.5 + outerUp*0.5) - browDown, with
        # browDown = lowerer*0.75 + pinch*0.25. A raise drives the up shapes and
        # a lower drives lowerer + pinch, so both ends reach +-1.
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
