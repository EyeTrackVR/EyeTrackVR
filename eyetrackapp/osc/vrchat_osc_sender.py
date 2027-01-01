from pythonosc.udp_client import SimpleUDPClient

from eye import EyeId
from next_output import ALL_CHANNELS, output_channels
from osc.osc_message import OSCMessage

from config import EyeTrackConfig, EyeTrackSettingsConfig
from enum import IntEnum
import math
import time

# A closed eye is resent as a 5x burst, at most once per this many seconds per eye
BLINK_BURST_INTERVAL_S = 0.2
RESEND_INTERVAL_S = 1.0


def _eyelid_transformer(config, eye_blink):
    if config.osc_invert_eye_close:
        return float(1 - eye_blink)
    else:
        return float(eye_blink)


# EyeTrackVR's eyelid output is on the v2/EyeLid scale: 0 closed, 0.75 normally open, up to ~0.95 wide
LID_NORMAL_OPEN = 0.75
# Lid value treated as fully wide
LID_FULL_WIDE = 0.95


def lid_to_unified(lid: float) -> tuple[float, float]:
    # (openness, eye_wide) in Unified Expressions terms for an EyeTrackVR lid value
    openness = min(max(lid / LID_NORMAL_OPEN, 0.0), 1.0)
    wide = min(max((lid - LID_NORMAL_OPEN) / (LID_FULL_WIDE - LID_NORMAL_OPEN), 0.0), 1.0)
    return openness, wide


def native_eyes_closed(lid) -> float:
    # VRChat /tracking/eye/EyesClosedAmount (0 = open, 1 = closed) for a lid value
    return float(1.0 - lid_to_unified(float(lid))[0])


def module_brow(brow_val) -> float | None:
    # Tracker brow (0..1, 0.5 = neutral) for the ETVR VRCFT module's BrowExpression inputs
    brow_val = float(brow_val)
    if not math.isfinite(brow_val):
        return None
    return max(0.0, min(1.0, brow_val))


def brow_expression(brow_val) -> float | None:
    # Tracker brow (0..1, 0.5 = neutral) -> VRCFT BrowExpression (-1..+1, 0 = neutral)
    brow_val = float(brow_val)
    if not math.isfinite(brow_val):
        return None
    return max(-1.0, min(1.0, 2.0 * brow_val - 1.0))


class OutputType(IntEnum):
    V1_PARAMS = 1
    V2_PARAMS = 2
    NATIVE_PARAMS = 3


class VRChatOSCSender:
    def __init__(self):
        self._osc_output_sig = None
        self._cached_output_method = None
        self.is_single_eye = False
        self.falloff_enabled = False
        self.left_y = 621
        self.right_y = 621
        self.r_eye_x = 0
        self.l_eye_x = 0
        self.r_eye_blink = 0.7
        self.l_eye_blink = 0.7
        self.l_eye_velocity = 0
        self.r_eye_velocity = 1
        # time.monotonic() of the last closed-eye burst, per eye slot
        self.left_last_blink = float("-inf")
        self.right_last_blink = float("-inf")
        self.r_dilation = 0
        self.l_dilation = 0
        self.r_squeeze = 0.0
        self.l_squeeze = 0.0
        self.r_squint = 0.0
        self.l_squint = 0.0
        self.l_brow = 0.0
        self.r_brow = 0.0
        self._channels = ALL_CHANNELS
        self._last_sent: dict[tuple[int, str], tuple[type, object, float, str, object]] = {}

    def sync_output(self, client, config):
        channels = output_channels(config)
        if channels == self._channels:
            return
        self._channels = channels
        # Release only addresses we actually drove. Another tracker may own the rest.
        for key, (_, _, _, channel, neutral) in list(self._last_sent.items()):
            if key[0] == id(client) and channel not in channels:
                client.send_message(key[1], neutral)
                del self._last_sent[key]

    def _send(self, client, address: str, value, force: bool = False, *, channel="gaze", neutral=0.0) -> None:
        if channel not in self._channels:
            return
        key = (id(client), address)
        now = time.monotonic()
        if not force:
            last = self._last_sent.get(key)
            if last is not None and last[0] is type(value) and last[1] == value and now - last[2] < RESEND_INTERVAL_S:
                return
        if client.send_message(address, value) is not False:
            self._last_sent[key] = (type(value), value, now, channel, neutral)

    def output_osc_info(
        self,
        osc_message: OSCMessage,
        client: SimpleUDPClient,
        main_config: EyeTrackConfig,
        config: EyeTrackSettingsConfig,
    ):
        eye_id, eye_info = osc_message.data
        self.sync_output(client, config)
        self.is_single_eye = self.get_is_single_eye(main_config.eye_display_id)

        sig = (
            bool(config.gui_vrc_native),
            bool(config.gui_osc_vrcft_v1),
            bool(config.gui_osc_vrcft_v2),
        )
        if sig != self._osc_output_sig:
            self._osc_output_sig = sig
            output_method = None
            if config.gui_vrc_native:
                output_method = self.output_native
            if config.gui_osc_vrcft_v1:
                output_method = self.output_v1_params
            if config.gui_osc_vrcft_v2:
                output_method = self.output_v2_params
            self._cached_output_method = output_method
        output_method = self._cached_output_method

        if output_method:
            output_method(
                main_config=main_config,
                config=config,
                client=client,
                eye_x=eye_info.x,
                eye_y=eye_info.y,
                eye_blink=eye_info.blink,
                avg_velocity=eye_info.avg_velocity,
                eye_id=eye_id,
                pupil_dilation=eye_info.pupil_dilation,
                eye_squeeze=eye_info.squeeze,
                eye_squint=getattr(eye_info, "squint", float("nan")),
            )

    @staticmethod
    def get_is_single_eye(eye_display_id):
        return eye_display_id in [EyeId.RIGHT, EyeId.LEFT, 0, 1]

    def _mirror_eye(self, eye_id) -> bool:
        # True when this eye's values go to both eyes: single-eye mode
        if self.is_single_eye:
            return True
        if eye_id == EyeId.LEFT:
            return self.left_y != 621 and self.right_y == 621
        if eye_id == EyeId.RIGHT:
            return self.right_y != 621 and self.left_y == 621
        return False

    def _blink_burst_due(self, side_name: str) -> bool:
        # True (and the burst is recorded) when this eye's last burst is older than the interval
        now = time.monotonic()
        attr = f"{side_name}_last_blink"
        if now - getattr(self, attr) <= BLINK_BURST_INTERVAL_S:
            return False
        setattr(self, attr, now)
        return True

    @staticmethod
    def _effective_squint(eye_squint, eye_squeeze) -> float:
        try:
            sq = float(eye_squint)
        except (TypeError, ValueError):
            return eye_squeeze
        return max(sq, float(eye_squeeze)) if math.isfinite(sq) else eye_squeeze

    def update_eye_state(
        self, eye_id, eye_x, eye_y, eye_blink, avg_velocity, pupil_dilation, eye_squeeze=0.0, eye_squint=float("nan")
    ):
        eff_squint = self._effective_squint(eye_squint, eye_squeeze)
        if eye_id == EyeId.LEFT:
            self.l_eye_x = eye_x
            self.l_eye_blink = eye_blink
            self.left_y = eye_y
            self.l_eye_velocity = avg_velocity
            self.l_dilation = pupil_dilation
            self.l_squeeze = eye_squeeze
            self.l_squint = eff_squint

        if eye_id == EyeId.RIGHT:
            self.r_eye_x = eye_x
            self.r_eye_blink = eye_blink
            self.right_y = eye_y
            self.r_eye_velocity = avg_velocity
            self.r_dilation = pupil_dilation
            self.r_squeeze = eye_squeeze
            self.r_squint = eff_squint

    def output_native(
        self,
        main_config,
        config,
        client,
        eye_x,
        eye_y,
        eye_blink,
        avg_velocity,
        eye_id,
        pupil_dilation,
        eye_squeeze=0.0,
        eye_squint=float("nan"),
    ):
        default_eye_blink_params = {
            "eye_id": eye_id,
            "client": client,
            "config": config,
        }

        self.update_eye_state(
            eye_id=eye_id,
            eye_x=eye_x,
            eye_y=eye_y,
            eye_blink=eye_blink,
            avg_velocity=avg_velocity,
            pupil_dilation=pupil_dilation,
            eye_squeeze=eye_squeeze,
            eye_squint=eye_squint,
        )

        mirror = self._mirror_eye(eye_id)
        if mirror:
            self.output_osc_native_blink(
                **default_eye_blink_params,
            )
            self._send(
                client,
                "/tracking/eye/LeftRightVec",
                [float(eye_x), float(eye_y), 1.0, float(eye_x), float(eye_y), 1.0],
                force=True,
                neutral=[0.0, 0.0, 1.0, 0.0, 0.0, 1.0],
            )

        if eye_id in [EyeId.LEFT, EyeId.RIGHT, EyeId.BOTH] and not mirror:
            self.output_osc_native_blink(**default_eye_blink_params, single_eye_mode=False)

        # 621 is "no data yet" and would point that eye straight up
        if not mirror and self.left_y != 621 and self.right_y != 621:
            # vrc native ET (z values may need tweaking, they act like a scalar)
            self._send(
                client,
                "/tracking/eye/LeftRightVec",
                [
                    float(self.l_eye_x),
                    float(self.left_y),
                    1.0,
                    float(self.r_eye_x),
                    float(self.right_y),
                    1.0,
                ],
                force=True,
                neutral=[0.0, 0.0, 1.0, 0.0, 0.0, 1.0],
            )

    def output_v1_params(
        self,
        main_config,
        config,
        client,
        eye_x,
        eye_y,
        eye_blink,
        avg_velocity,
        eye_id,
        pupil_dilation,
        eye_squeeze=0.0,
        eye_squint=float("nan"),
    ):
        default_eye_blink_params = {
            "eye_id": eye_id,
            "client": client,
            "config": config,
            "left_eye_blink_address": config.osc_left_eye_close_address,
            "right_eye_blink_address": config.osc_right_eye_close_address,
        }

        self.update_eye_state(
            eye_id=eye_id,
            eye_x=eye_x,
            eye_y=eye_y,
            eye_blink=eye_blink,
            avg_velocity=avg_velocity,
            pupil_dilation=pupil_dilation,
            eye_squeeze=eye_squeeze,
            eye_squint=eye_squint,
        )

        mirror = self._mirror_eye(eye_id)
        if mirror:
            self._send(client, config.osc_left_eye_x_address, eye_x)
            self._send(client, config.osc_right_eye_x_address, eye_x)
            self._send(client, config.osc_eyes_y_address, eye_y)
            self._send(client, config.osc_eyes_pupil_dilation_address, pupil_dilation, neutral=0.5)
            self.output_vrcft_blink_data(**default_eye_blink_params)

        if eye_id in [EyeId.LEFT, EyeId.RIGHT] and not mirror:
            self.output_vrcft_blink_data(**default_eye_blink_params, single_eye_mode=False)

            # The eyelid itself went out with output_vrcft_blink_data above
            if eye_id == EyeId.LEFT:
                self._send(client, config.osc_left_eye_x_address, self.l_eye_x)
                self.left_y = eye_y
                self.l_dilation = pupil_dilation

            if eye_id == EyeId.RIGHT:
                self._send(client, config.osc_right_eye_x_address, self.r_eye_x)
                self.right_y = eye_y
                self.r_dilation = pupil_dilation

        if main_config.eye_display_id == EyeId.BOTH and self.right_y != 621 and self.left_y != 621:
            y = (self.right_y + self.left_y) / 2
            self._send(client, config.osc_eyes_y_address, y)

            # V1 exposes one pupil dilation parameter, so dual-eye mode sends the average
            avg_dilation = (self.r_dilation + self.l_dilation) / 2
            self._send(client, config.osc_eyes_pupil_dilation_address, avg_dilation, neutral=0.5)

    def output_v2_params(
        self,
        main_config,
        config,
        client,
        eye_x,
        eye_y,
        eye_blink,
        avg_velocity,
        eye_id,
        pupil_dilation,
        eye_squeeze=0.0,
        eye_squint=float("nan"),
    ):
        default_eye_blink_params = {
            "eye_id": eye_id,
            "client": client,
            "config": config,
        }

        self.update_eye_state(
            eye_id=eye_id,
            eye_x=eye_x,
            eye_y=eye_y,
            eye_blink=eye_blink,
            avg_velocity=avg_velocity,
            pupil_dilation=pupil_dilation,
            eye_squeeze=eye_squeeze,
            eye_squint=eye_squint,
        )

        mirror = self._mirror_eye(eye_id)
        if mirror:
            eff_squint = self._effective_squint(eye_squint, eye_squeeze)
            self._send(client, "/avatar/parameters/v2/EyeX", eye_x)
            self._send(client, "/avatar/parameters/v2/EyeY", eye_y)
            self._send(client, "/avatar/parameters/v2/PupilDilation", pupil_dilation, neutral=0.5)
            self._send(client, "/avatar/parameters/v2/CheekSquintLeft", eye_squeeze, channel="squeeze")
            self._send(client, "/avatar/parameters/v2/CheekSquintRight", eye_squeeze, channel="squeeze")
            self._send(client, "/avatar/parameters/v2/EyeSquintLeft", eff_squint, channel="squeeze")
            self._send(client, "/avatar/parameters/v2/EyeSquintRight", eff_squint, channel="squeeze")
            self._send(client, "/avatar/parameters/v2/EyeSquint", eff_squint, channel="squeeze")

            self.output_vrcft_blink_data(
                **default_eye_blink_params,
                left_eye_blink_address="/avatar/parameters/v2/EyeLid",
                right_eye_blink_address="/avatar/parameters/v2/EyeLid",
            )
            if not self.is_single_eye:
                # Two cameras configured, one silent: also fill the per-eye parameters a two-eye avatar reads
                for side in ("Left", "Right"):
                    self._send(client, f"/avatar/parameters/v2/Eye{side}X", eye_x)
                    self._send(client, f"/avatar/parameters/v2/Eye{side}Y", eye_y)
                self.output_vrcft_blink_data(
                    **default_eye_blink_params,
                    left_eye_blink_address="/avatar/parameters/v2/EyeLidLeft",
                    right_eye_blink_address="/avatar/parameters/v2/EyeLidRight",
                )

        if eye_id in [EyeId.LEFT, EyeId.RIGHT] and not mirror:
            self.output_vrcft_blink_data(
                **default_eye_blink_params,
                left_eye_blink_address="/avatar/parameters/v2/EyeLidLeft",
                right_eye_blink_address="/avatar/parameters/v2/EyeLidRight",
                single_eye_mode=False,
            )

            # The eyelid itself went out with output_vrcft_blink_data above
            if eye_id == EyeId.LEFT:
                self.l_dilation = pupil_dilation
                self._send(client, "/avatar/parameters/v2/EyeLeftX", self.l_eye_x)
                if self.left_y != 621:
                    self._send(client, "/avatar/parameters/v2/EyeLeftY", eye_y)
                self._send(client, "/avatar/parameters/v2/CheekSquintLeft", self.l_squeeze, channel="squeeze")
                self._send(client, "/avatar/parameters/v2/EyeSquintLeft", self.l_squint, channel="squeeze")

            if eye_id == EyeId.RIGHT:
                self.r_dilation = pupil_dilation
                self._send(client, "/avatar/parameters/v2/EyeRightX", self.r_eye_x)
                if eye_y != 621:
                    self._send(client, "/avatar/parameters/v2/EyeRightY", eye_y)
                self._send(client, "/avatar/parameters/v2/CheekSquintRight", self.r_squeeze, channel="squeeze")
                self._send(client, "/avatar/parameters/v2/EyeSquintRight", self.r_squint, channel="squeeze")

            avg_pupil_dilation = (self.l_dilation + self.r_dilation) / 2
            self._send(client, "/avatar/parameters/v2/PupilDilation", avg_pupil_dilation, neutral=0.5)
            combined_squint = max(self.l_squint, self.r_squint)
            self._send(client, "/avatar/parameters/v2/EyeSquint", combined_squint, channel="squeeze")

    def output_vrcft_blink_data(
        self,
        eye_id: EyeId,
        client: SimpleUDPClient,
        config,
        left_eye_blink_address,
        right_eye_blink_address,
        single_eye_mode=True,
    ):
        if "eyelid" not in self._channels:
            return

        def send_lid(address, lid, force=False):
            self._send(
                client,
                address,
                _eyelid_transformer(config, lid),
                force=force,
                channel="eyelid",
                neutral=_eyelid_transformer(config, LID_NORMAL_OPEN),
            )

        active_eye_blink = self.r_eye_blink if eye_id == EyeId.RIGHT else self.l_eye_blink
        falloff_blink = self.r_eye_blink if eye_id == EyeId.LEFT else self.l_eye_blink
        blink_address = right_eye_blink_address if eye_id == EyeId.RIGHT else left_eye_blink_address

        # Only a per-eye key for the burst timer; which slot each eye uses does not matter
        side_name = "left" if eye_id == EyeId.RIGHT else "right"

        if single_eye_mode:
            send_lid(left_eye_blink_address, active_eye_blink)
            if right_eye_blink_address != left_eye_blink_address:
                send_lid(right_eye_blink_address, active_eye_blink)

        elif eye_id in [EyeId.RIGHT, EyeId.LEFT] and not single_eye_mode:
            burst_fired = False
            if active_eye_blink == 0.0:
                if self._blink_burst_due(side_name):
                    for _ in range(5):
                        send_lid(blink_address, active_eye_blink, force=True)
                    burst_fired = True
                if config.gui_outer_side_falloff:
                    if falloff_blink == 0.0:
                        send_lid(left_eye_blink_address, self.l_eye_blink, force=True)
                        send_lid(right_eye_blink_address, self.r_eye_blink, force=True)
            if not burst_fired:
                send_lid(blink_address, active_eye_blink)

    def output_osc_native_blink(
        self,
        eye_id: EyeId,
        client,
        config,
        single_eye_mode=True,
    ):
        if "eyelid" not in self._channels:
            return
        blink_address = "/tracking/eye/EyesClosedAmount"
        active_eye_blink = self.r_eye_blink if eye_id == EyeId.RIGHT else self.l_eye_blink
        falloff_blink = self.r_eye_blink if eye_id == EyeId.LEFT else self.l_eye_blink

        # Only a per-eye key for the burst timer; which slot each eye uses does not matter
        side_name = "left" if eye_id == EyeId.RIGHT else "right"

        def send_lid(blink_value):
            self._send(client, blink_address, native_eyes_closed(blink_value), force=True, channel="eyelid")

        def send_native_binary_blink(blink_value) -> bool:
            if not self._blink_burst_due(side_name):
                return False
            for _ in range(5):
                send_lid(blink_value)
            return True

        if single_eye_mode:
            # Between bursts a closed eye still goes out once per frame
            if active_eye_blink != 0.0 or not send_native_binary_blink(active_eye_blink):
                send_lid(active_eye_blink)

        if eye_id in [EyeId.RIGHT, EyeId.LEFT] and not single_eye_mode:
            # in dual eye mode we need to average the blink to prevent flickering
            if self.r_eye_blink or self.l_eye_blink:
                averaged_eye_blink = (self.r_eye_blink + self.l_eye_blink) / 2
            else:
                averaged_eye_blink = 0

            # EyesClosedAmount has a fixed meaning in VRChat (1 = closed)
            send_lid(averaged_eye_blink)

            if averaged_eye_blink == 0.0:
                send_native_binary_blink(averaged_eye_blink)
                if config.gui_outer_side_falloff:
                    if falloff_blink == 0.0:
                        send_lid(averaged_eye_blink)

        if eye_id == EyeId.BOTH and self.r_eye_blink != 621 and self.l_eye_blink != 621:
            if self.r_eye_blink == 0.0 or self.l_eye_blink == 0.0:
                send_native_binary_blink(active_eye_blink)
            # FIXME: This path can stick in a squint state after a full blink
            averaged_eye_blink = (self.r_eye_blink + self.l_eye_blink) / 2
            send_lid(averaged_eye_blink)

    def output_eyebrow_info(self, eye_id, brow_val: float, client, main_config, to_module: bool | None = None):
        # to_module: the client is the ETVR VRCFT module, not VRChat (None = read gui_use_module)
        self.sync_output(client, main_config.settings)
        if "eyebrow" not in self._channels:
            return
        self.is_single_eye = self.get_is_single_eye(main_config.eye_display_id)
        if to_module is None:
            to_module = bool(getattr(main_config.settings, "gui_use_module", False))
        expr = module_brow(brow_val) if to_module else brow_expression(brow_val)
        if expr is None:
            return  # NaN/inf: hold the last sent brow

        if eye_id == EyeId.LEFT:
            self.l_brow = float(brow_val)
        elif eye_id == EyeId.RIGHT:
            self.r_brow = float(brow_val)

        def send_brow(side=""):
            self._send(
                client,
                f"/avatar/parameters/v2/BrowExpression{side}",
                expr,
                channel="eyebrow",
                neutral=0.5 if to_module else 0.0,
            )

        if self.is_single_eye:
            send_brow()
        elif self._mirror_eye(eye_id):
            send_brow("Left")
            send_brow("Right")
        elif eye_id == EyeId.LEFT:
            send_brow("Left")
        elif eye_id == EyeId.RIGHT:
            send_brow("Right")
