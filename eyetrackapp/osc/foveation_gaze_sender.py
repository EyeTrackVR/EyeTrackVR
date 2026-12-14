"""
Gaze output for foveated rendering tools on this PC.

Two transports, both on while "Foveated rendering support" is enabled:

* VRChat-style ``/tracking/eye/LeftRightPitchYaw`` (degrees, pitch positive
  down, yaw positive right) to UDP 9020, where PimaxMagic4All's "VRChat OSC"
  eye tracker listens. It only opens that port while a known gaze app holds
  its named mutex, so this sender holds ``Local\\eyetrackvr-osc-gaze``.
* The gaze shared memory block (osc/gaze_shared_memory.py,
  native/sdk/eyetrackvr_gaze.h): head-space direction per eye plus capture time,
  for EyeTrackVR's own OpenXR / SteamVR / streaming integrations.

Runs alongside whichever VRChat output mode is selected. Uses the same FOV
mapping as pyVRCFT's native endpoint so ±1 gaze lands on the calibrated FOV
edge rather than a fixed 45°. Gaze is EyeInfo.dfr_x / dfr_y: calibrated but
unfiltered, while VRChat keeps the smoothed x / y.
"""

import logging
import math
import sys

from eye import EyeId
from osc.gaze_shared_memory import (
    FLAG_GAZE_VALID,
    FLAG_OPENNESS_VALID,
    GazeEye,
    GazeSharedMemory,
    direction_from_pitch_yaw,
)
from osc.osc_message import OSCMessage
from osc.vrchat_osc_sender import VRChatOSCSender
from pyvrcft.expressions import SingleEyeData, UnifiedTrackingData, native_pitch_yaw

logger = logging.getLogger(__name__)

FOVEATION_HOST = "127.0.0.1"
FOVEATION_PORT = 9020
FOVEATION_ADDRESS = "/tracking/eye/LeftRightPitchYaw"
FOVEATION_MUTEX = "Local\\eyetrackvr-osc-gaze"

# Below this openness the pupil fit is unreliable; hold that eye's last gaze
# instead of moving the foveal region to wherever a half-closed lid lands.
MIN_OPENNESS = 0.25


class _NamedMutex:
    """A Windows named mutex held only to signal "EyeTrackVR is publishing".
    No-op elsewhere: the consumers that check it are Windows-only."""

    def __init__(self, name: str):
        self.name = name
        self._handle = None

    def acquire(self) -> bool:
        if sys.platform != "win32" or self._handle is not None:
            return self._handle is not None
        import ctypes
        from ctypes import wintypes

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.CreateMutexW.restype = wintypes.HANDLE
        kernel32.CreateMutexW.argtypes = (wintypes.LPVOID, wintypes.BOOL, wintypes.LPCWSTR)
        handle = kernel32.CreateMutexW(None, False, self.name)
        if not handle:
            logger.warning("Foveation gaze: could not create mutex %s (error %d)", self.name, ctypes.get_last_error())
            return False
        self._handle = handle
        return True

    def release(self) -> None:
        if self._handle is None:
            return
        import ctypes
        from ctypes import wintypes

        kernel32 = ctypes.WinDLL("kernel32")
        kernel32.CloseHandle.argtypes = (wintypes.HANDLE,)
        kernel32.CloseHandle(self._handle)
        self._handle = None


# Shifts, as tangents, added to the gaze sent to PimaxMagic4All: sideways, and upward for
# a game drawn the usual way up. See set_headset_projection and set_vertical_flip.
_pm4a_yaw_bias_tan = 0.0
_pm4a_up_bias_tan = 0.0
_pm4a_flipped = False

# With its "invert_y_axis" on, PimaxMagic4All 1.0 (the build the app installs) negates the
# gaze's vertical part and then takes this much off it.
PM4A_FLIP_OFFSET_TAN = 0.5


def set_headset_projection(left_eye_raw, right_eye_raw=None) -> float:
    """Tell the sender the headset's per-eye view (SteamVR's GetProjectionRaw for the left
    eye: tangents of its left, right, top and bottom edges). Returns the sideways shift now
    in use.

    Both shifts were measured in a game through PimaxMagic4All's debug view on a Quest 3,
    whose eye views are lopsided both ways (54 degrees out and 40 in, 44 up and 55 down).

    Sideways: the right eye is only shaded sharply where its own region overlaps a second
    one that lands (outward - inward) / 2 further right, so the gaze sits near the edge of
    what is left. The two eyes can't be sent different gaze through PimaxMagic4All, so the
    gaze is shifted left by a quarter of the difference: the left eye's region then sits
    as far left of the gaze as the right eye's sits right of it, and both contain it.

    Up and down: the foveation code measures the gaze from the top of the picture with
    the view's lower extent, so the sharp region lands (down - up) too low: 25 degrees on
    a Quest 3. The gaze is sent that much higher. On a headset with symmetric eye views
    both shifts are zero."""
    global _pm4a_yaw_bias_tan, _pm4a_up_bias_tan
    try:
        outward, inward = abs(float(left_eye_raw[0])), abs(float(left_eye_raw[1]))
    except (TypeError, ValueError, IndexError):
        return _pm4a_yaw_bias_tan
    if not (math.isfinite(outward) and math.isfinite(inward)) or max(outward, inward) > 20:
        return _pm4a_yaw_bias_tan
    _pm4a_yaw_bias_tan = -(outward - inward) / 4.0
    try:  # GetProjectionRaw calls the lower edge "top"
        down, up = abs(float(left_eye_raw[2])), abs(float(left_eye_raw[3]))
    except (TypeError, ValueError, IndexError):
        down = up = math.nan
    if math.isfinite(down) and math.isfinite(up) and max(down, up) <= 20:
        _pm4a_up_bias_tan = down - up
    logger.info(
        "Foveation gaze: shifted %.1f degrees sideways and %.1f up for this headset's eye views",
        math.degrees(math.atan(_pm4a_yaw_bias_tan)),
        math.degrees(math.atan(_pm4a_up_bias_tan)),
    )
    return _pm4a_yaw_bias_tan


def set_vertical_flip(flipped: bool) -> None:
    """Say whether the running game has PimaxMagic4All's "invert_y_axis" on (the app's
    "Flip vertical"). Such a game is drawn upside down, so the foveation code's mistake
    about the top of the picture cancels out, and what is left to undo is the fixed
    PM4A_FLIP_OFFSET_TAN that PimaxMagic4All then adds by itself."""
    global _pm4a_flipped
    _pm4a_flipped = bool(flipped)


def pm4a_wire_angles(
    lp: float, ly: float, rp: float, ry: float, yaw_bias_tan: float | None = None, up_bias_tan: float | None = None
) -> list[float]:
    """The four angles to put on port 9020 so that PimaxMagic4All ends up with this gaze.

    PimaxMagic4All averages the two eyes into one direction and hands that direction's
    x and y to the foveation code, which reads them as tangents of the gaze angle. They
    are sines, so the sharp region falls short as the eyes leave the centre (3 degrees
    at 30). Send angles whose sines are the tangents we mean, plus the headset shifts."""
    bias = _pm4a_yaw_bias_tan if yaw_bias_tan is None else yaw_bias_tan
    if up_bias_tan is None:
        up_bias_tan = -PM4A_FLIP_OFFSET_TAN if _pm4a_flipped else _pm4a_up_bias_tan
    left, right = direction_from_pitch_yaw(lp, ly), direction_from_pitch_yaw(rp, ry)
    x, y, z = ((a + b) / 2.0 for a, b in zip(left, right))
    if z > -0.05:
        return [lp, ly, rp, ry]  # not looking forward: nothing sensible to convert
    tan_x, tan_y = x / -z + bias, y / -z + up_bias_tan
    # PimaxMagic4All decodes (pitch, yaw) into a unit vector's (x, y), which must
    # stay inside the unit disk (x^2 + y^2 <= 1). Clamping y first shrinks cos(up)
    # and collapses x toward centre in the upper corners; scale radially instead
    # so the gaze direction is preserved at the boundary.
    radius = math.hypot(tan_x, tan_y)
    if radius > 0.97:
        scale = 0.97 / radius
        tan_x *= scale
        tan_y *= scale
    up = math.asin(tan_y)
    yaw = math.asin(max(-1.0, min(1.0, tan_x / math.cos(up))))
    pitch = -math.degrees(up)  # the wire's pitch is positive down
    return [pitch, math.degrees(yaw), pitch, math.degrees(yaw)]


def _finite(value) -> float | None:
    try:
        value = float(value)
    except (TypeError, ValueError):
        return None
    return value if math.isfinite(value) else None


class FoveationGazeSender:
    def __init__(self):
        self.client = None
        self.data = UnifiedTrackingData()
        self.mutex = _NamedMutex(FOVEATION_MUTEX)
        self.shm = GazeSharedMemory()
        # Per-eye state for the shared memory block. GazeEye.flags also says
        # whether that eye has a usable gaze sample, so a closed or not-yet-seen
        # eye borrows the other eye's gaze on UDP instead of pulling to centre.
        self._eyes = {EyeId.LEFT: GazeEye(), EyeId.RIGHT: GazeEye()}
        self._sample_ns: int | None = None

    def start(self, config, client) -> None:
        """``client`` is a SafeOSCClient already pointed at FOVEATION_HOST:FOVEATION_PORT."""
        self.client = client
        self.data.gaze_yaw_max_deg = float(config.gui_gaze_yaw_max_deg)
        self.data.gaze_pitch_up_deg = float(config.gui_gaze_pitch_up_deg)
        self.data.gaze_pitch_down_deg = float(config.gui_gaze_pitch_down_deg)
        self.shm.fov = (self.data.gaze_yaw_max_deg, self.data.gaze_pitch_up_deg, self.data.gaze_pitch_down_deg)
        self.mutex.acquire()
        self.shm.open()
        logger.info("Foveation gaze sender started -> %s:%s", FOVEATION_HOST, FOVEATION_PORT)

    def stop(self) -> None:
        self.mutex.release()
        self.shm.close()
        if self.client is not None:
            self.client = None
            logger.info("Foveation gaze sender stopped")

    def _valid(self, eye_id) -> bool:
        return bool(self._eyes[eye_id].flags & FLAG_GAZE_VALID)

    def _update_eye(self, eye_id, eye: SingleEyeData, eye_info, openness: float) -> None:
        state = self._eyes[eye_id]
        state.openness = min(max(openness, 0.0), 1.0)
        state.flags = FLAG_OPENNESS_VALID
        # Unfiltered calibrated gaze: the foveal region should follow saccades at
        # once, so none of the smoothing VRChat gets. Filtered gaze only as a
        # fallback for a tracker without an unfiltered tap.
        x, y = _finite(getattr(eye_info, "dfr_x", None)), _finite(getattr(eye_info, "dfr_y", None))
        if x is None or y is None:
            x, y = _finite(eye_info.x), _finite(eye_info.y)
        if x is None or y is None or openness < MIN_OPENNESS:
            state.confidence = 0.0
            return
        eye.gaze = (x, y)
        state.direction = direction_from_pitch_yaw(*native_pitch_yaw(eye, self.data))
        state.confidence = 1.0
        state.flags |= FLAG_GAZE_VALID

    def output_osc_info(self, osc_message: OSCMessage, main_config, config) -> None:
        if self.client is None:
            return
        self.data.gaze_yaw_max_deg = float(config.gui_gaze_yaw_max_deg)
        self.data.gaze_pitch_up_deg = float(config.gui_gaze_pitch_up_deg)
        self.data.gaze_pitch_down_deg = float(config.gui_gaze_pitch_down_deg)
        self.shm.fov = (self.data.gaze_yaw_max_deg, self.data.gaze_pitch_up_deg, self.data.gaze_pitch_down_deg)
        eye_id, eye_info = osc_message.data
        openness = _finite(eye_info.blink)
        if openness is None:
            return

        left, right = self.data.eye.left, self.data.eye.right
        if VRChatOSCSender.get_is_single_eye(main_config.eye_display_id):
            self._update_eye(EyeId.LEFT, left, eye_info, openness)
            self._update_eye(EyeId.RIGHT, right, eye_info, openness)
        elif eye_id == EyeId.LEFT:
            self._update_eye(EyeId.LEFT, left, eye_info, openness)
        elif eye_id == EyeId.RIGHT:
            self._update_eye(EyeId.RIGHT, right, eye_info, openness)
        else:
            return

        capture_ts = _finite(getattr(eye_info, "capture_ts", None))
        if capture_ts is not None:
            self._sample_ns = int(capture_ts * 1e9)
        # Published even mid-blink: readers see the invalid flags right away.
        self.shm.publish(self._eyes[EyeId.LEFT], self._eyes[EyeId.RIGHT], self._sample_ns)

        left_ok, right_ok = self._valid(EyeId.LEFT), self._valid(EyeId.RIGHT)
        if not (left_ok or right_ok):
            # Blink or lost tracking: send nothing. PimaxMagic4All holds the
            # last gaze briefly, then falls back to fixed foveation.
            return
        lp, ly = native_pitch_yaw(left if left_ok else right, self.data)
        rp, ry = native_pitch_yaw(right if right_ok else left, self.data)
        self.client.send_message(FOVEATION_ADDRESS, pm4a_wire_angles(lp, ly, rp, ry))
