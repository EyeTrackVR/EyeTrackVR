"""NEXT Smart Calibration: the overlay dot sequence, fitting the per-eye gaze
transform from it, and applying that transform.

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
"""

import json
import logging
import math
import re
import struct
import time
from dataclasses import asdict, dataclass, field

import numpy as np

from calibration_state import (
    OVERLAY_RUN_SMARTCAL,
    begin_overlay_run,
    end_overlay_run,
    overlay_keep_going,
    report_overlay_failure,
)
from eye import EyeId
from next_eye_gaze import GAZE_MODE_FUSED, dominant_eye_from_settings, gaze_mode_from_settings
from next_refinement import GAZE_MIN_LID, capture_windows, fit_gaze_refinement, frames_between, invert_mapping
from utils.async_call import Async
from gaze_capture import GazeTrace, open_lid
from utils.overlay_launch import (
    CMD_DOT,
    CMD_END_PASS,
    CMD_HIDE_TEXT,
    CMD_QUIT,
    CMD_START_PASS,
    CMD_TEXT,
    SIG_DOT_HELD,
    SIG_PASS_ENDED,
    SIG_PASS_RUNNING,
    SIG_READY,
    OverlaySession,
    OverlayStopped,
    announce,
)

logger = logging.getLogger(__name__)


# ── NEXT Smart Calibration (overlay "interactive" mode) ──────────────────────
#
# The app shows each dot of NEXT_SMARTCAL_DOTS in turn and samples the gaze
# while the overlay holds it (see _show_dots):
#
#   0 centre, 1..8 inner ring, 9..12 the four extremes, 13..16 the top and
#   bottom edge, 17 centre again
#
# When the user fixates a dot their true gaze IS the dot's direction, so each
# dot's known angle is a regression target. We pair it with the median raw NEXT
# gaze captured while the dot was held and least-squares fit a per-eye transform
# from raw model output to TRUE GAZE ANGLE (as tangents: tan yaw, tan pitch in
# head space, +x right, +y up):
#     tan_yaw   = w11*xr + w12*yr + b1
#     tan_pitch = w21*xr + w22*yr + b2 + (w22_up - w22) * max(yr - y0, 0)
# W carries scale / roll / anisotropy, B the offset. The vertical gain has two
# values, one below and one above the centre capture y0: the model is trained
# on labels normalised to an asymmetric vertical range (a little up, a lot
# down), so its response per degree differs between up and down, and by a
# different ratio per person. One shared gain leaves the centre a degree or two
# off and the top dots several degrees off (measured on real captures: held-out
# pitch error 3.2 deg -> 2.2 deg, worst dot 7.6 deg -> 3.5 deg).
#
# Output gaze is then that angle as a fraction of the configured gaze limits
# (gui_gaze_yaw_max_deg / _pitch_up_deg / _pitch_down_deg, see
# smartcal_tangents_to_gaze): +-1 is the limit, which is exactly how the
# pyVRCFT native endpoint, the foveation outputs and the gaze preview turn
# gaze back into an angle. The stored fit is in angles, so changing a limit
# needs no recalibration.
#
# ``warp`` names the space a stored fit lives in:
#   "angle" -> the fit above. W holds [w11, w12, w21, w22, y0, w22_up], and
#              two more, the sideways and vertical saturation sx and sy, when
#              the fit first undoes the model's saturation (see
#              _SMARTCAL_SATURATIONS): xr = atanh(raw x / sx), likewise for y.
#   None    -> legacy: a plain affine straight onto output-normalised gaze
#              (W = [w11, w12, w21, w22]), saved by older builds. Still applied.
#   "atanh" -> legacy affine in arctanh(raw) space, for a model that saturates.

# arctanh blows up at +-1; clamp the raw magnitude just inside so a fully pinned
# sample maps to a large-but-finite warped value instead of inf.
_SMARTCAL_WARP_CLAMP = 0.999
SMARTCAL_SPACE_ANGLE = "angle"

# The camera-config fields of one stored Smart Calib. An eye processor holds
# the calibration in effect under the same names with a leading underscore.
# config.next_smartcal_model names the model the stored one was made on.
SMARTCAL_CONFIG_FIELDS = (
    "next_smartcal_w",
    "next_smartcal_b",
    "next_smartcal_warp",
    "next_smartcal_gaze_space",
    "next_smartcal_lid_neutral",
    "next_smartcal_brow_neutral",
)


def bind_smartcal_to_model(ep, model: str) -> bool:
    """Put an eye's stored calibration in effect only on the model it was
    made on; returns whether it is in effect.

    Each model reads the same eye differently, so a mapping fitted on one
    is wrong on another (several degrees of gaze, and a shifted resting lid
    and brow). On another model the calibration is off and the model's own
    output is used; the stored values stay, so going back to the model they
    were made on brings them back."""
    config = ep.config
    made_on = getattr(config, "next_smartcal_model", None)
    stored = {name: getattr(config, name, None) for name in SMARTCAL_CONFIG_FIELDS}
    in_effect = made_on == model
    for name, value in stored.items():
        if isinstance(value, (list, tuple)):
            value = list(value)
        setattr(ep, "_" + name, value if in_effect else None)
    ep._next_fit_mismatch_logged = False
    if not in_effect and any(value is not None for value in stored.values()):
        logger.warning(
            "NEXT smart cal (eye %s): the stored calibration was made on %s and the model running "
            "now is %s, so it is off. Run NEXT Smart Calib on this model.",
            getattr(ep, "eye_id", "?"),
            made_on or "an earlier model",
            model,
        )
    return in_effect


def _claim_for_model(ep) -> None:
    """Make the stored calibration belong to the running model, before a new
    part of it is saved. Parts stored for another model are dropped (they
    are off already), so a new gaze fit never sits beside another model's
    lid and brow anchors."""
    model = getattr(ep, "_next_model", None)
    if model is None or getattr(ep.config, "next_smartcal_model", None) == model:
        return
    for name in SMARTCAL_CONFIG_FIELDS:
        setattr(ep.config, name, None)
    ep.config.next_smartcal_model = model


# The overlay's default gaze range in degrees: lateral half-range, top and
# bottom elevation, elevation of the centre dot (fov.h max_deg / max_deg_up /
# max_deg_down / center_deg). It is what a wide-FOV headset gets; on a narrower
# one the overlay shrinks the range to what both eyes can see and says so in
# its log, which parse_overlay_gaze_range reads. These are the fallback.
OVERLAY_GAZE_RANGE_DEFAULT = (30.0, 15.0, -40.0, 0.0)

_NUM = r"-?\d+(?:\.\d+)?(?:e[-+]?\d+)?"
_GAZE_RANGE_RE = re.compile(
    rf"Gaze range.*? m \((?P<centre>{_NUM})[^\s)]* elev\)"
    rf".*? m \([^\d)-]*(?P<yaw>{_NUM})[^\s)]*\) x "
    rf".*? m \((?P<top>{_NUM})[^\s.\d]*\.\.(?P<bottom>{_NUM})[^\s)]* elev\)"
)


def parse_overlay_gaze_range(log_text):
    """(yaw, top, bottom, centre) in degrees from the overlay's last
    "Gaze range" log line: the range the dots were really placed in on this
    headset. None when the log has no usable line."""
    found = None
    for found in _GAZE_RANGE_RE.finditer(log_text or ""):
        pass
    if found is None:
        return None
    yaw, top, bottom, centre = (float(found[k]) for k in ("yaw", "top", "bottom", "centre"))
    if not (5.0 <= yaw <= 89.0 and bottom < centre < top and -89.0 <= bottom and top <= 89.0):
        return None
    return yaw, top, bottom, centre


# The centre, a ring of eight around it at half the range, the four extremes
# at 0.95, four more along the top and bottom edge and the centre again. Normalised overlay coordinates (+-1 =
# edge of the overlay's gaze range); the angle each dot sits at comes from
# next_smartcal_dot_tangents().
#
# The inner ring comes first so that the run has a well-conditioned core
# before the extremes, where the lids can hide the pupil (looking down
# especially). A lost or inconsistent extreme is then left out of the fit
# (_drop_inconsistent_dots) instead of costing the run. How far out the
# extremes are in degrees is CALIBRATION_RANGE_DEG's to say. The top and
# bottom get two more each, so the vertical extremes are not fit from one dot
# alone. The second centre visit averages out drift over the run (see
# _solve_angle_fit).
NEXT_SMARTCAL_DOTS = (
    (0.0, 0.0),
    (-0.475, 0.0),
    (-0.35, 0.35),
    (0.0, 0.475),
    (0.35, 0.35),
    (0.475, 0.0),
    (0.35, -0.35),
    (0.0, -0.475),
    (-0.35, -0.35),
    (-0.95, 0.0),
    (0.0, 0.95),
    (0.95, 0.0),
    (0.0, -0.95),
    (-0.4, 0.9),
    (0.4, 0.9),
    (0.4, -0.9),
    (-0.4, -0.9),
    (0.0, 0.0),
)


def next_smartcal_dot_tangents(gaze_range=None, layout=NEXT_SMARTCAL_DOTS):
    """True direction of each overlay dot as (tan yaw, tan pitch) from straight
    ahead. The overlay places a dot linearly on a flat plane, so normalised n
    sits at tangent n * tan(range edge), with separate up and down edges about
    the centre dot's own elevation. ``gaze_range`` is parse_overlay_gaze_range's
    result; None uses the overlay defaults. ``layout`` holds the normalised dot
    positions."""
    yaw, top, bottom, centre = gaze_range or OVERLAY_GAZE_RANGE_DEFAULT
    rx = math.tan(math.radians(yaw))
    cy = math.tan(math.radians(centre))
    ry_up = math.tan(math.radians(top)) - cy
    ry_down = cy - math.tan(math.radians(bottom))
    return [(nx * rx, cy + ny * (ry_up if ny >= 0.0 else ry_down)) for nx, ny in layout]


def _centre_dots(layout) -> list:
    """Indices of the straight-ahead dots in a layout."""
    return [dot for dot, (nx, ny) in enumerate(layout) if nx == 0.0 and ny == 0.0]


def _gaze_limit_tan(settings, name, default):
    return math.tan(math.radians(min(89.0, max(1.0, float(getattr(settings, name, default))))))


def smartcal_tangents_to_gaze(tan_x: float, tan_y: float, settings):
    """Output gaze for a true gaze direction: its tangent as a fraction of the
    configured limit on that side (not clipped). The inverse of how the
    outputs read gaze, atan(gaze * tan(limit))."""
    pitch = ("gui_gaze_pitch_up_deg", 15.0) if tan_y >= 0.0 else ("gui_gaze_pitch_down_deg", 40.0)
    return tan_x / _gaze_limit_tan(settings, "gui_gaze_yaw_max_deg", 40.0), tan_y / _gaze_limit_tan(settings, *pitch)


def smartcal_gaze_to_tangents(x: float, y: float, settings):
    """The gaze direction, as tangents, that an output gaze stands for. The
    inverse of smartcal_tangents_to_gaze."""
    pitch = ("gui_gaze_pitch_up_deg", 15.0) if y >= 0.0 else ("gui_gaze_pitch_down_deg", 40.0)
    return x * _gaze_limit_tan(settings, "gui_gaze_yaw_max_deg", 40.0), y * _gaze_limit_tan(settings, *pitch)


# Each dot is captured for this long once the gaze rests on it (see
# show_dot_and_capture), or for what is left of the dot's time when the gaze
# came to rest late.
NEXT_SMARTCAL_CAPTURE_WINDOW_S = 0.45
# A dot needs a few clean frames for its median to mean anything.
_SMARTCAL_MIN_SAMPLES_PER_DOT = 5
# Each output axis solves for 3 affine unknowns; require a comfortable margin
# over that minimum so a few missed dots (and ideally both rings) still leave a
# well-conditioned fit.
_SMARTCAL_MIN_DOTS = 6
# Straight-ahead is the semantic zero used by VRChat and recentering. Weight its
# per-dot median more strongly than one peripheral point so least squares cannot
# leave a visible centre offset merely to shave error off the ring.
_SMARTCAL_CENTER_WEIGHT = 6.0
# Sanity bounds for an accepted transform, in output-normalised units: an
# angle-space fit is checked as tangent / _SMARTCAL_ANGLE_REF, which is what
# +-1 meant for the fits these bounds were tuned on. The smart cal is a gentle
# per-user polish: singular values of W (direction-independent gains) must stay within
# [MIN, MAX] and orientation must be preserved (det > 0). In arctanh space a
# saturating model needs a small gain (arctanh expands the input), so the lower
# bound is looser than a raw-space affine would need. Smart calibration is only
# a per-user polish, so large gains or offsets are rejected rather than saved.
# MAX was 1.75, which rejected exactly the users who need calibration most: on
# people the shared hybrid did not train on, held-out BSB gaze_y comes out at
# ~0.39x the true movement (per-user 0.31-0.46x, consistent rather than noisy),
# so a correct fit needs ~2.2-3.2x and was thrown away for the raw, compressed
# gaze. Degenerate fits seen in the wild were 10-200x, still far above this.
_SMARTCAL_MAX_GAIN = 3.2
_SMARTCAL_MIN_GAIN = 0.08
_SMARTCAL_ANGLE_REF = math.tan(math.radians(40.0))
# The offset of a fit is judged by the raw gaze it reads as straight ahead
# (_raw_centre), which must lie within this of raw 0. It used to be judged by
# the fit's constant term, which is the raw centre times the gain: a model
# that reads straight ahead as raw y +0.2 (the NEXT models do, their training
# range is centred below the horizon) and compresses downward gaze enough to
# need a gain of 2 got a constant of 0.4 from a correct fit. That was clamped,
# which moved straight ahead by 5 degrees, and the fit then thrown away.
_SMARTCAL_MAX_RAW_CENTRE = 0.6
# Only the basic fit still bounds its offsets themselves (_basic_solve).
_SMARTCAL_MAX_BIAS = 0.30
# A consistent fit (residual guard passed) that only overshoots those bounds
# moderately is CLAMPED onto them instead of thrown away: the weak tiny models
# under-read so much (held-out ETVR micro gaze_y gain ~0.31) that ~1/3 of users
# needed > 3.2x and ran fully uncalibrated. Simulated on held-out people,
# clamping kept the per-frame error and lifted vertical gain 0.31 -> 0.71
# (ETVR micro) / 0.62 -> 0.73 (BSB micro); the full model was unaffected.
# Beyond this factor over the bound the fit is still treated as degenerate
# (the bad captures seen in the wild were 10-200x).
_SMARTCAL_CLAMP_FACTOR = 2.0
# The raw output of the NEXT models flattens towards the edges, by an amount
# that differs between models and users. A straight fit then misses the
# extremes by several degrees, and leaving them out (below) hides exactly the
# range that matters. So the fit also tries undoing a tanh-like saturation
# with each ceiling here and keeps the one whose dots it predicts best when
# held out, by the median so a single bad dot does not decide. A curve has to
# beat the straight fit by CURVE_MARGIN to be used. On four Bigscreen Beyond
# runs, fitting one run and scoring the other three, the straight fit missed
# by 3.6 deg on average and the curve it chose by 2.6 to 2.7 deg.
# Each axis gets its own ceiling: on a Bigscreen Beyond the raw gaze flattens
# more sideways than vertically, and separate ceilings cut the error on unseen
# runs from 3.0 to 2.1 deg.
_SMARTCAL_SATURATIONS = (1.2, 1.0, 0.9, 0.85, 0.8)
_SMARTCAL_CURVE_MARGIN = 0.95
# Undoing a tanh steepens without limit towards its ceiling: at 95 % of it a
# raw step, and the camera noise in it, counts ten times what it does at the
# centre, and every raw gaze at or past the ceiling used to land on one value.
# So the undo follows the curve only until it is MAX_SLOPE times as steep as
# at the centre (at _SMARTCAL_UNDO_KNEE of the ceiling, 0.87) and goes on
# straight from there: never steeper, and still telling apart every raw gaze.
_SMARTCAL_UNDO_MAX_SLOPE = 4.0
_SMARTCAL_UNDO_KNEE = math.sqrt(1.0 - 1.0 / _SMARTCAL_UNDO_MAX_SLOPE)
# A dot whose held-out error is far above the others' was not fixated (a
# glance away, a blink the median could not reject, a slipped pupil fit). One
# such dot pulls the whole fit, and can push the mean error past the limit
# below so the run is thrown away. It is dropped when its held-out error, under
# the chosen fit, is over MIN_DEG and RATIO times the median of the rest, worst
# first, up to MAX_DROPPED dots and never below _SMARTCAL_MIN_DOTS. A centre
# visit is the recentering anchor and is only dropped while another remains.
_SMARTCAL_OUTLIER_MIN_DEG = 5.0
_SMARTCAL_OUTLIER_RATIO = 3.0
_SMARTCAL_MAX_DROPPED = 3
# Mean angular distance (degrees) between the fitted mapping of the captured
# points and the dots. A transform that can't get within this of its OWN
# fitting points is fitting noise. It was 8: a model that reads a user 6 to 8
# degrees off after its best fit sat right on that limit, so the same user
# was accepted on one run and refused on the next.
_SMARTCAL_MAX_RESIDUAL_DEG = 12.0
# The per-dot raw medians must span at least this much in both axes; if the
# raw gaze barely moved across the well-separated dots, the samples are
# degenerate (tracking frozen, eye not following) and lstsq would explode.
_SMARTCAL_MIN_RAW_SPREAD = 0.10
# Behavioural guard against the exact "snaps to the extremes even when not
# looking there" failure: a modest raw gaze (radius EARLY_R) must NOT already
# map near the output edge. A degenerate over-gained fit pins small gaze to the
# corner; this catches it directly. (A warp+affine with det(W) > 0 is injective,
# so no fold back or monotonicity walk is needed because that was only for the old
# cubic.) The ring is drawn around the raw gaze the fit reads as straight
# ahead, not around raw 0: for a model whose centre sits off 0, part of a
# ring around 0 is a far gaze and rightly maps far out. The limit leaves headroom for a real per-user gain without allowing
# a small raw gaze to clip at the output edge. The ring radius scales with
# MAX_GAIN: at 0.50 it capped the effective gain near 1.7 on its own, and an
# under-driving model never reaches raw 0.5 for a user who needs a 2.5x fit
# (that would be 1.25 of real gaze). 0.25 keeps the same guard at that gain.
_SMARTCAL_SANITY_EARLY_R = 0.25
_SMARTCAL_SANITY_EARLY_MAX = 0.85
# That ring sits where a saturation curve is still nearly straight, so it says
# nothing about what the curve does further out, where it acts. A new fit
# with a curve is therefore also probed on these rings of raw gaze around
# its raw centre, out to the edge of the model's output (raw +-1, the edge of
# the range it was trained on): nowhere may it carry a raw gaze further from
# straight ahead than the steepest straight fit that is accepted would
# (_SMARTCAL_MAX_GAIN, plus CURVE_SLACK for a centre that is a little off).
# Only checked when fitting: a curve saved by an older build keeps loading.
_SMARTCAL_SANITY_CURVE_RADII = (0.5, 0.75, 1.0)
_SMARTCAL_SANITY_CURVE_SLACK = 0.15

# ── Lid / brow half of the smart calibration ──────────────────────────────────
# The user holds a neutral face for the whole dot sequence (they are only moving
# their eyes), so every captured frame is a sample of "eyes normally open, brow
# at rest". Those two medians are anchored to the output values below.
NEXT_SMARTCAL_LID_TARGET = 0.75
NEXT_SMARTCAL_BROW_TARGET = 0.5
# A neutral outside these bounds is not a resting face (eyes held shut or
# forced wide, brow pinned): anchoring to it would either crush the closed
# range or leave no headroom above neutral. Rejected rather than saved.
_SMARTCAL_LID_NEUTRAL_MIN = 0.15
_SMARTCAL_LID_NEUTRAL_MAX = 0.98
_SMARTCAL_BROW_NEUTRAL_MIN = 0.05
_SMARTCAL_BROW_NEUTRAL_MAX = 0.95
# Total samples (across all dots) needed before a median means anything.
_SMARTCAL_MIN_NEUTRAL_SAMPLES = 30


def next_smartcal_neutral_apply(value: float, neutral, target: float) -> float:
    """Remap one expression channel so the user's neutral reads as ``target``.

    Piecewise-linear through (0, 0), (neutral, target) and (1, 1): the fully
    closed and fully open/raised ends stay where they are, only the resting
    point moves. A plain gain would clip the top of the range and a plain
    offset would stop a blink from ever reaching 0.

    ``neutral`` None (not calibrated) returns the value untouched."""
    if neutral is None:
        return value
    n = float(neutral)
    if not (0.0 < n < 1.0):
        return value
    v = max(0.0, min(1.0, float(value)))
    if v <= n:
        return target * (v / n)
    return target + (1.0 - target) * ((v - n) / (1.0 - n))


def _fit_next_smartcal_neutrals(eye_processors: list) -> bool:
    """Anchor each eye's neutral lid/brow reading to its target output.

    Uses the same per-dot captures as the gaze fit (fields 2 and 3 of each
    sample), pooled across every dot: the face is at rest for the whole
    sequence, so there is nothing per-dot about these two channels. The median
    over the pool rejects the blinks that inevitably happen during it."""
    saved_any = False
    for ep in eye_processors:
        eye = getattr(ep, "eye_id", "?")
        pooled = [s for pts in (getattr(ep, "_next_smartcal_samples", {}) or {}).values() for s in pts if len(s) >= 4]
        if len(pooled) < _SMARTCAL_MIN_NEUTRAL_SAMPLES:
            logger.warning(
                "NEXT smart cal (eye %s): only %d lid/brow samples (<%d); keeping previous lid/brow calibration.",
                eye,
                len(pooled),
                _SMARTCAL_MIN_NEUTRAL_SAMPLES,
            )
            continue
        arr = np.asarray(pooled, dtype=np.float64)
        lid = float(np.median(arr[:, 2]))
        brow = float(np.median(arr[:, 3]))
        logger.info(
            "NEXT smart cal (eye %s): neutral lid %.3f -> %.2f, brow %.3f -> %.2f (%d samples)",
            eye,
            lid,
            NEXT_SMARTCAL_LID_TARGET,
            brow,
            NEXT_SMARTCAL_BROW_TARGET,
            len(pooled),
        )
        if not _SMARTCAL_LID_NEUTRAL_MIN <= lid <= _SMARTCAL_LID_NEUTRAL_MAX:
            logger.warning(
                "NEXT smart cal (eye %s): neutral eyelid %.3f is outside "
                "[%.2f, %.2f] - were the eyes open and relaxed? Keeping the "
                "previous lid calibration.",
                eye,
                lid,
                _SMARTCAL_LID_NEUTRAL_MIN,
                _SMARTCAL_LID_NEUTRAL_MAX,
            )
        else:
            _claim_for_model(ep)
            ep.config.next_smartcal_lid_neutral = lid
            ep._next_smartcal_lid_neutral = lid
            saved_any = True
        if not _SMARTCAL_BROW_NEUTRAL_MIN <= brow <= _SMARTCAL_BROW_NEUTRAL_MAX:
            logger.warning(
                "NEXT smart cal (eye %s): neutral eyebrow %.3f is outside "
                "[%.2f, %.2f]. Keeping the previous brow calibration.",
                eye,
                brow,
                _SMARTCAL_BROW_NEUTRAL_MIN,
                _SMARTCAL_BROW_NEUTRAL_MAX,
            )
        else:
            _claim_for_model(ep)
            ep.config.next_smartcal_brow_neutral = brow
            ep._next_smartcal_brow_neutral = brow
            saved_any = True
    return saved_any


def _smartcal_warp_scalar(v: float, warp) -> float:
    """De-saturate one raw gaze component into the fit space selected by ``warp``.

    ``"atanh"`` inverts the model's output tanh so a saturating model becomes
    ~linear in true gaze; ``None`` (legacy) is the identity (raw-space affine)."""
    if warp == "atanh":
        v = max(-_SMARTCAL_WARP_CLAMP, min(_SMARTCAL_WARP_CLAMP, float(v)))
        return math.atanh(v)
    return float(v)


def _saturation(w) -> tuple:
    """The (sideways, vertical) saturation an angle fit undoes before its
    affine, 0 for an axis it fits straight."""
    return (float(w[6]), float(w[7])) if len(w) > 7 else (0.0, 0.0)


def _desaturate(v: float, saturation: float) -> float:
    """Undo a model output that flattens towards +-``saturation`` (a tanh
    curve with that ceiling), or nothing for saturation 0. Straight on from
    the knee (see _SMARTCAL_UNDO_MAX_SLOPE)."""
    if saturation <= 0.0:
        return float(v)
    u = float(v) / saturation
    if abs(u) <= _SMARTCAL_UNDO_KNEE:
        return math.atanh(u)
    beyond = (abs(u) - _SMARTCAL_UNDO_KNEE) * _SMARTCAL_UNDO_MAX_SLOPE
    return math.copysign(math.atanh(_SMARTCAL_UNDO_KNEE) + beyond, u)


def _resaturate(v: float, saturation: float) -> float:
    """The raw gaze that _desaturate turns into ``v``."""
    if saturation <= 0.0:
        return float(v)
    knee = math.atanh(_SMARTCAL_UNDO_KNEE)
    if abs(v) <= knee:
        return saturation * math.tanh(v)
    return math.copysign(saturation * (_SMARTCAL_UNDO_KNEE + (abs(v) - knee) / _SMARTCAL_UNDO_MAX_SLOPE), v)


def _raw_centre(w, b):
    """The input an affine (W row-major [w11,w12,w21,w22], B) maps to (0, 0):
    the gaze it reads as straight ahead. None for a W that can't be inverted."""
    det = w[0] * w[3] - w[1] * w[2]
    if not math.isfinite(det) or abs(det) < 1e-12:
        return None
    return float((w[1] * b[1] - w[3] * b[0]) / det), float((w[2] * b[0] - w[0] * b[1]) / det)


def _angle_raw_centre(w, b):
    """The raw gaze an angle fit reads as straight ahead (that of its
    below-hinge affine, which the hinge sits on), or None."""
    centre = _raw_centre(w, b)
    if centre is None or not math.isfinite(centre[0] + centre[1]):
        return None
    sx, sy = _saturation(w)
    return _resaturate(centre[0], sx), _resaturate(centre[1], sy)


def next_smartcal_apply(w, b, warp, x_raw, y_raw):
    """Map a raw NEXT gaze (x_raw, y_raw) through a stored transform, into the
    space that fit lives in: gaze tangents for "angle", output-normalised gaze
    for the legacy fits. next_smartcal_gaze is the one that returns output."""
    if warp == SMARTCAL_SPACE_ANGLE:
        sx, sy = _saturation(w)
        x, y = _desaturate(x_raw, sx), _desaturate(y_raw, sy)
        tan_x = w[0] * x + w[1] * y + b[0]
        tan_y = w[2] * x + w[3] * y + b[1] + (w[5] - w[3]) * max(y - w[4], 0.0)
        return tan_x, tan_y
    gx = _smartcal_warp_scalar(x_raw, warp)
    gy = _smartcal_warp_scalar(y_raw, warp)
    x_cal = w[0] * gx + w[1] * gy + b[0]
    y_cal = w[2] * gx + w[3] * gy + b[1]
    return x_cal, y_cal


def next_smartcal_gaze(w, b, warp, x_raw, y_raw, settings):
    """Calibrated output gaze (not clipped) for a raw NEXT gaze: an angle fit
    gives the true gaze angle, scaled here by the configured gaze limits."""
    x, y = next_smartcal_apply(w, b, warp, x_raw, y_raw)
    if warp == SMARTCAL_SPACE_ANGLE:
        return smartcal_tangents_to_gaze(x, y, settings)
    return x, y


def _angle_pieces(w, b):
    """An angle fit as its two plain affines (below, above the vertical hinge),
    in output-normalised units so the gain and bias bounds apply to it."""
    k = 1.0 / _SMARTCAL_ANGLE_REF
    w11, w12, w21, w22, y0, w22_up = (float(v) for v in w[:6])
    b1, b2 = float(b[0]), float(b[1])
    down = ([w11 * k, w12 * k, w21 * k, w22 * k], [b1 * k, b2 * k])
    up = ([w11 * k, w12 * k, w21 * k, w22_up * k], [b1 * k, (b2 - (w22_up - w22) * y0) * k])
    return down, up


def next_smartcal_transform_is_sane(w, b, warp=None) -> bool:
    """True if a stored smart-cal transform is plausibly a gentle per-user
    polish rather than a degenerate fit.

    Checked both when fitting (before save) and when loading from config, so
    garbage transforms persisted by older builds are ignored instead of
    pinning the gaze output to the clip bounds."""
    if warp == SMARTCAL_SPACE_ANGLE:
        try:
            if len(w) not in (6, 8) or any(s != 0.0 and not 0.5 <= s <= 2.0 for s in _saturation(w)):
                return False
            pieces = _angle_pieces(w, b)
        except (TypeError, ValueError, IndexError):
            return False
        if not all(_affine_is_sane(pw, pb, None) for pw, pb in pieces):
            return False
        # The pieces leave out the saturation, so check the whole map too.
        centre = _angle_raw_centre(w, b)
        if centre is None:
            return False
        for ang in np.linspace(0.0, 2.0 * math.pi, 8, endpoint=False):
            r = _SMARTCAL_SANITY_EARLY_R
            tx, ty = next_smartcal_apply(w, b, warp, centre[0] + math.cos(ang) * r, centre[1] + math.sin(ang) * r)
            gx, gy = (max(-1.0, min(1.0, v / _SMARTCAL_ANGLE_REF)) for v in (tx, ty))
            if not math.isfinite(tx + ty) or math.hypot(gx, gy) > _SMARTCAL_SANITY_EARLY_MAX:
                return False
        return True
    return _affine_is_sane(w, b, warp)


def _curve_stays_in_bounds(w, b) -> bool:
    """Whether an angle fit with a saturation curve keeps the whole raw range
    within what a straight fit may do (see _SMARTCAL_SANITY_CURVE_RADII).
    True for a straight fit, which its own bounds cover."""
    if not any(_saturation(w)):
        return True
    centre = _angle_raw_centre(w, b)
    if centre is None:
        return False
    for r in _SMARTCAL_SANITY_CURVE_RADII:
        for ang in np.linspace(0.0, 2.0 * math.pi, 8, endpoint=False):
            # The model's output ends at raw +-1: no gaze reads beyond it.
            x = max(-1.0, min(1.0, centre[0] + math.cos(ang) * r))
            y = max(-1.0, min(1.0, centre[1] + math.sin(ang) * r))
            limit = _SMARTCAL_MAX_GAIN * math.hypot(x - centre[0], y - centre[1]) + _SMARTCAL_SANITY_CURVE_SLACK
            tx, ty = next_smartcal_apply(w, b, SMARTCAL_SPACE_ANGLE, x, y)
            if not math.isfinite(tx + ty) or math.hypot(tx, ty) / _SMARTCAL_ANGLE_REF > limit:
                return False
    return True


def _new_fit_is_sane(w, b) -> bool:
    """The check a newly made angle fit must pass to be used."""
    return next_smartcal_transform_is_sane(w, b, SMARTCAL_SPACE_ANGLE) and _curve_stays_in_bounds(w, b)


def _affine_is_sane(w, b, warp) -> bool:
    """The bounds, on one affine (W row-major [w11,w12,w21,w22], B [b1,b2])
    onto output-normalised gaze."""
    try:
        W = np.array([[w[0], w[1]], [w[2], w[3]]], dtype=np.float64)
        B = np.asarray(b, dtype=np.float64).reshape(2)
    except (TypeError, ValueError, IndexError):
        return False
    if not (np.all(np.isfinite(W)) and np.all(np.isfinite(B))):
        return False
    if np.linalg.det(W) <= 0.0:  # mirror/collapse: never a valid polish
        return False
    svals = np.linalg.svd(W, compute_uv=False)
    # A fit clamped onto MAX_GAIN comes back from the SVD a rounding error
    # to either side of it: that must not decide whether it is accepted.
    if svals[0] > _SMARTCAL_MAX_GAIN * (1.0 + 1e-9) or svals[-1] < _SMARTCAL_MIN_GAIN:
        return False
    # The offset: the raw gaze read as straight ahead must be near raw 0.
    centre = _raw_centre([W[0, 0], W[0, 1], W[1, 0], W[1, 1]], B)
    if centre is None:
        return False
    if warp == "atanh":
        centre = (math.tanh(centre[0]), math.tanh(centre[1]))
    if not math.hypot(*centre) <= _SMARTCAL_MAX_RAW_CENTRE:
        return False

    # Behavioural guard: a modest gaze must not already be pinned near the edge.
    # Evaluate the full map on the clipped output (what actually reaches OSC)
    # around a small ring about that centre; if any direction is already
    # slammed out, it's the snap-to-extreme degeneracy.
    for ang in np.linspace(0.0, 2.0 * math.pi, 8, endpoint=False):
        cx, cy = next_smartcal_apply(
            w,
            b,
            warp,
            centre[0] + math.cos(ang) * _SMARTCAL_SANITY_EARLY_R,
            centre[1] + math.sin(ang) * _SMARTCAL_SANITY_EARLY_R,
        )
        if not (math.isfinite(cx) and math.isfinite(cy)):
            return False
        ocx = max(-1.0, min(1.0, cx))
        ocy = max(-1.0, min(1.0, cy))
        if math.hypot(ocx, ocy) > _SMARTCAL_SANITY_EARLY_MAX:
            return False
    return True


def clamp_next_smartcal_transform(w, b):
    """Pull a moderately over-gained affine onto the sanity bounds.

    Singular values of W above _SMARTCAL_MAX_GAIN are capped at it (direction
    and roll kept), provided they exceed it by no more than
    _SMARTCAL_CLAMP_FACTOR. The raw gaze read as straight ahead stays where
    the fit put it: lowering a gain must not move the centre. Anything else
    (mirrored W, a wildly over-gained fit) is returned unchanged so
    next_smartcal_transform_is_sane still rejects it.
    Returns (w, b, clamped)."""
    W = np.array([[w[0], w[1]], [w[2], w[3]]], dtype=np.float64)
    B = np.asarray(b, dtype=np.float64).reshape(2)
    if not (np.all(np.isfinite(W)) and np.all(np.isfinite(B))) or np.linalg.det(W) <= 0.0:
        return w, b, False
    U, s, Vt = np.linalg.svd(W)
    if not _SMARTCAL_MAX_GAIN < s[0] <= _SMARTCAL_MAX_GAIN * _SMARTCAL_CLAMP_FACTOR:
        return w, b, False
    centre = _raw_centre(w, B)
    if centre is None:
        return w, b, False
    Wc = U @ np.diag(np.minimum(s, _SMARTCAL_MAX_GAIN)) @ Vt
    Bc = -Wc @ np.asarray(centre, dtype=np.float64)
    return [float(Wc[0, 0]), float(Wc[0, 1]), float(Wc[1, 0]), float(Wc[1, 1])], [float(Bc[0]), float(Bc[1])], True


def _clamp_angle_transform(w, b):
    """clamp_next_smartcal_transform for an angle fit: the below-hinge affine
    as a whole, then the upward gain on its own. Returns (w, b, clamped)."""
    (down_w, down_b), _ = _angle_pieces(w, b)
    cw, cb, clamped = clamp_next_smartcal_transform(down_w, down_b)
    up = float(w[5]) / _SMARTCAL_ANGLE_REF
    if _SMARTCAL_MAX_GAIN < up <= _SMARTCAL_MAX_GAIN * _SMARTCAL_CLAMP_FACTOR:
        up, clamped = _SMARTCAL_MAX_GAIN, True
    if not clamped:
        return w, b, False
    r = _SMARTCAL_ANGLE_REF
    return [*(float(v) * r for v in cw), float(w[4]), up * r, *w[6:]], [float(v) * r for v in cb], clamped


def reset_next_smartcal(eye_processors: list, baseconfig) -> None:
    """Clear the fitted smart-cal transform (memory + config) for all eyes,
    lid/brow anchors included."""
    for ep in eye_processors:
        ep._next_smartcal_w = None
        ep._next_smartcal_b = None
        ep._next_smartcal_warp = None
        ep._next_smartcal_gaze_space = None
        ep.config.next_smartcal_gaze_space = None
        ep._next_smartcal_lid_neutral = None
        ep._next_smartcal_brow_neutral = None
        ep.config.next_smartcal_w = None
        ep.config.next_smartcal_b = None
        ep.config.next_smartcal_warp = None
        ep.config.next_smartcal_lid_neutral = None
        ep.config.next_smartcal_brow_neutral = None
        ep.config.next_smartcal_model = None
    # The session gaze refinement was fitted against these transforms.
    settings = getattr(baseconfig, "settings", None)
    if settings is not None:
        settings.next_refine_gaze = None
    baseconfig.save()
    logger.info("NEXT smart cal: transforms cleared (raw model gaze, lid and brow restored).")


def _dot_medians(ep, dot_count: int = len(NEXT_SMARTCAL_DOTS)) -> dict:
    """{dot: (raw_x, raw_y)} for the dots this eye captured enough frames of
    and read a gaze for. The median over the hold window rejects blinks /
    transient outliers."""
    samples = getattr(ep, "_next_smartcal_samples", {}) or {}
    min_lid = open_lid(s[2] for pts in samples.values() for s in pts if len(s) >= 3)
    medians = {}
    for dot in range(dot_count):
        # Gaze from blinks says nothing; lid and brow use every frame.
        pts = [s for s in samples.get(dot, []) if len(s) < 3 or s[2] >= min_lid]
        if len(pts) < _SMARTCAL_MIN_SAMPLES_PER_DOT:
            continue
        arr = np.asarray(pts, dtype=np.float64)
        median = (float(np.median(arr[:, 0])), float(np.median(arr[:, 1])))
        # A dot the model read no gaze for (NaN) would sink every fit it is in.
        if math.isfinite(median[0]) and math.isfinite(median[1]):
            medians[dot] = median
    return medians


def _fit_errors_deg(w, b, medians: dict, tangents) -> np.ndarray:
    """(yaw, pitch) error in degrees of an angle fit at each captured dot."""
    fitted = np.array([next_smartcal_apply(w, b, SMARTCAL_SPACE_ANGLE, *medians[d]) for d in sorted(medians)])
    truth = np.array([tangents[d] for d in sorted(medians)])
    return np.degrees(np.arctan(fitted) - np.arctan(truth))


def _solve_angle_fit(medians: dict, tangents, layout, hinge_y=None, saturation=(0.0, 0.0)):
    """Weighted least-squares angle fit (see the module header) of the captured
    dots, as (w, b). None when the solve fails. ``hinge_y`` is the raw vertical
    gaze to hinge on when no centre capture is among ``medians``. With a
    (sideways, vertical) ``saturation``, the fit is made on the raw gaze with
    that saturation undone and stores it as w[6] and w[7]."""
    dots = sorted(medians)
    R = np.asarray(
        [[_desaturate(medians[d][0], saturation[0]), _desaturate(medians[d][1], saturation[1])] for d in dots],
        dtype=np.float64,
    )  # N x 2 raw gaze, saturation undone
    T = np.asarray([tangents[d] for d in dots], dtype=np.float64)  # N x 2 dot tangents
    gx, gy = R[:, 0], R[:, 1]
    A = np.column_stack([gx, gy, np.ones(len(R))])  # N x 3  [gx, gy, 1]
    # The separate upward gain needs the centre capture to hinge on and a
    # couple of dots on each side of it; otherwise one gain serves both.
    centres = [d for d in _centre_dots(layout) if d in medians]
    above = sum(layout[d][1] > 0.0 for d in dots)
    below = sum(layout[d][1] < 0.0 for d in dots)
    hinge = (bool(centres) or hinge_y is not None) and above >= 2 and below >= 2
    if not hinge:
        y0 = 0.0
    elif centres:
        y0 = float(np.mean([R[dots.index(d), 1] for d in centres]))
    else:
        y0 = _desaturate(hinge_y, saturation[1])
    Ay = np.column_stack([A, np.maximum(gy - y0, 0.0)]) if hinge else A
    # Weighted least squares. Multiplying rows by sqrt(weight) makes the
    # centre anchor count more without duplicating or over-sampling frames.
    # A layout that visits the centre more than once shares the weight.
    centre_weight = _SMARTCAL_CENTER_WEIGHT / max(1, len(centres))
    sw = np.sqrt([centre_weight if d in centres else 1.0 for d in dots])
    try:
        sol_x, *_ = np.linalg.lstsq(A * sw[:, None], T[:, 0] * sw, rcond=None)  # [w11, w12, b1]
        sol_y, *_ = np.linalg.lstsq(Ay * sw[:, None], T[:, 1] * sw, rcond=None)  # [w21, w22, b2, up - w22]
    except np.linalg.LinAlgError as e:
        logger.warning("NEXT smart cal: solve failed: %s", e)
        return None
    w22 = float(sol_y[1])
    w22_up = w22 + float(sol_y[3]) if hinge else w22
    w = [float(sol_x[0]), float(sol_x[1]), float(sol_y[0]), w22, y0, w22_up]
    if any(s > 0.0 for s in saturation):
        w += [float(saturation[0]), float(saturation[1])]
    return w, [float(sol_x[2]), float(sol_y[2])]


def current_gaze_tangents(ep, raw_x: float, raw_y: float, settings):
    """The gaze direction, as tangents, that this eye's current mapping reads
    from a raw model gaze: its saved fit, or the raw model output without
    one. Before the output limits clip it."""
    w, b = getattr(ep, "_next_smartcal_w", None), getattr(ep, "_next_smartcal_b", None)
    if w is None or b is None:
        return smartcal_gaze_to_tangents(raw_x, raw_y, settings)
    warp = getattr(ep, "_next_smartcal_warp", None)
    if warp == SMARTCAL_SPACE_ANGLE:
        return next_smartcal_apply(w, b, warp, raw_x, raw_y)
    return smartcal_gaze_to_tangents(*next_smartcal_apply(w, b, warp, raw_x, raw_y), settings)


def _current_mapping_errors_deg(ep, medians: dict, tangents, settings) -> np.ndarray:
    """(yaw, pitch) error in degrees at each captured dot of the gaze mapping
    this eye uses now."""
    errors = [
        np.degrees(np.arctan(current_gaze_tangents(ep, *medians[dot], settings)) - np.arctan(tangents[dot]))
        for dot in sorted(medians)
    ]
    return np.asarray(errors, dtype=np.float64)


def _heldout_errors_deg(medians: dict, tangents, layout, saturation=(0.0, 0.0)) -> np.ndarray:
    """(yaw, pitch) error in degrees at each captured dot (in dot order) of a
    fit made without that dot, clamped like the saved fit.

    The error a fit makes on its own dots flatters it: with three or four
    unknowns per axis it partly bends to their noise. Leaving each dot out in
    turn measures how well the calibration predicts gaze it was not fit on,
    which is what the user gets. NaN where the remaining dots can't be fit.

    With ``saturation`` None the curve is chosen without the dot as well
    (_choose_saturation on the others), which is what the whole fit is worth:
    the errors under the curve that _choose_saturation picked are the lowest
    of three dozen tries on these very dots, and flatter it again."""
    errors = np.full((len(medians), 2), np.nan)
    centres = _centre_dots(layout)
    choose = saturation is None
    for i, dot in enumerate(sorted(medians)):
        others = {d: m for d, m in medians.items() if d != dot}
        if choose:
            saturation = _choose_saturation(others, tangents, layout, quiet=True)
        # Leaving out the only centre capture would also drop the hinge and
        # score a different model. Hinge on its raw gaze, not its target.
        hinge_y = medians[dot][1] if dot in centres else None
        solved = _solve_angle_fit(others, tangents, layout, hinge_y, saturation)
        if solved is None:
            continue
        w, b, _ = _clamp_angle_transform(*solved)
        errors[i] = _fit_errors_deg(w, b, {dot: medians[dot]}, tangents)[0]
    return errors


SMARTCAL_APPLIED = "applied"
SMARTCAL_APPLIED_BASIC = "applied_basic"
SMARTCAL_REJECTED = "rejected"


@dataclass
class SmartCalEyeResult:
    """How one eye's gaze fit went, for the calibration report.

    ``outcome`` is SMARTCAL_APPLIED, SMARTCAL_APPLIED_BASIC (the full fit could
    not be used, the basic fallback was, see _fit_basic) or SMARTCAL_REJECTED,
    with ``reason`` one of "too_few_dots", "no_spread", "one_sided",
    "inconsistent" or "degenerate". Errors are in degrees: ``heldout_*`` from
    fits that did not see the dot, ``current_mean`` for the calibration used
    before. ``dropped`` lists the dots left out of the fit as (dot, held-out
    error), ``unrested`` the dots in it that the gaze did not rest on (see
    show_dot_and_capture). ``full_fit`` says why a basic fit was used: the
    full fit's reason."""

    eye: object
    dots_total: int
    outcome: str = SMARTCAL_REJECTED
    reason: str | None = None
    dots_used: int = 0
    dropped: list = field(default_factory=list)
    unrested: list = field(default_factory=list)
    fit_error: float | None = None
    heldout_mean: float | None = None
    heldout_worst: float | None = None
    current_mean: float | None = None
    full_fit: str | None = None


def _choose_saturation(medians: dict, tangents, layout, quiet: bool = False) -> tuple:
    """The (sideways, vertical) saturation (0: none) whose fit best predicts
    held-out dots. Only saturations whose fit of all dots would be accepted
    take part."""
    scores = {}
    ceilings = (0.0, *_SMARTCAL_SATURATIONS)
    for saturation in ((sx, sy) for sx in ceilings for sy in ceilings):
        solved = _solve_angle_fit(medians, tangents, layout, saturation=saturation)
        if solved is None or not _new_fit_is_sane(*_clamp_angle_transform(*solved)[:2]):
            continue
        errors = np.hypot(*_heldout_errors_deg(medians, tangents, layout, saturation).T)
        if np.isfinite(errors).any():
            scores[saturation] = float(np.nanmedian(errors))
    if not scores:
        return (0.0, 0.0)
    straight = (0.0, 0.0)
    best = min(scores, key=scores.get)
    if best != straight and straight in scores and scores[best] > _SMARTCAL_CURVE_MARGIN * scores[straight]:
        best = straight
    if not quiet:
        logger.info(
            "NEXT smart cal: held-out median error %.1f deg with saturation %g sideways, %g vertical (straight fit %s)",
            scores[best],
            *best,
            f"{scores[straight]:.1f} deg" if straight in scores else "rejected",
        )
    return best


def _predicted_error_deg(kept: dict, dot, raw, tangents, layout, saturation) -> float:
    """How far a fit of ``kept`` misses ``dot`` (raw gaze ``raw``), clamped
    like the saved fit. Inf when ``kept`` can't be fit."""
    centres = _centre_dots(layout)
    solved = _solve_angle_fit(kept, tangents, layout, raw[1] if dot in centres else None, saturation)
    if solved is None:
        return math.inf
    w, b, _ = _clamp_angle_transform(*solved)
    return float(np.hypot(*_fit_errors_deg(w, b, {dot: raw}, tangents)[0]))


def _drop_inconsistent_dots(medians: dict, tangents, layout, saturation=(0.0, 0.0)):
    """The captures without the dots that don't fit with the rest (see
    _SMARTCAL_OUTLIER_MIN_DEG), and the dropped dots as (dot, held-out error
    in degrees) in the order they were dropped.

    One bad dot also bends the fit for the others (a bad centre visit moves
    the hinge), so a good dot can look worse than it and go first. After each
    drop, a dot dropped before comes back when the remaining dots now predict
    it within the limit."""
    kept = dict(medians)
    dropped = []
    centres = set(_centre_dots(layout))
    for _ in range(2 * _SMARTCAL_MAX_DROPPED + 2):
        if len(kept) <= _SMARTCAL_MIN_DOTS or len(dropped) >= _SMARTCAL_MAX_DROPPED:
            break
        dots = sorted(kept)
        errors = np.hypot(*_heldout_errors_deg(kept, tangents, layout, saturation).T)
        spare_centre = sum(d in centres for d in dots) > 1
        candidates = [i for i, d in enumerate(dots) if (spare_centre or d not in centres) and np.isfinite(errors[i])]
        if not candidates:
            break
        worst = max(candidates, key=lambda i: errors[i])
        rest = np.delete(errors, worst)
        rest = rest[np.isfinite(rest)]
        limit = max(_SMARTCAL_OUTLIER_MIN_DEG, _SMARTCAL_OUTLIER_RATIO * float(np.median(rest))) if rest.size else 0.0
        if not rest.size or errors[worst] <= limit:
            break
        dropped.append((dots[worst], float(errors[worst])))
        del kept[dots[worst]]
        for earlier, _ in dropped[:-1]:
            if _predicted_error_deg(kept, earlier, medians[earlier], tangents, layout, saturation) <= limit:
                kept[earlier] = medians[earlier]
                dropped = [(dot, error) for dot, error in dropped if dot != earlier]
    return kept, dropped


# ── Basic fit: the fallback when the full fit can't be used ─────────────────
#
# A camera that sits far off axis, sees the pupil at a steep angle or loses it
# looking down gives captures the full fit can't use: an axis so compressed
# that the gain it needs is past the clamp, too much noise for its own
# residual limit, too few dots, or no dots on one side of the centre. The last
# one used to fit anyway and carry the gain measured upward over to downward
# gaze, which it never saw: on a real capture with its lower dots held back
# that read them 8.1 deg off, against 5.5 deg uncalibrated.
#
# The basic fit keeps the shape of the uncalibrated mapping (raw gaze as a
# fraction of the configured limits, smartcal_gaze_to_tangents) and fits only
#     tan_yaw   = sx * uncalibrated tan_yaw   + bx
#     tan_pitch = sy * uncalibrated tan_pitch + by
# per axis either the scale and the offset, or the offset alone where the
# scale does not predict held-out dots better (by BASIC_SCALE_MARGIN). That is
# a recentring plus an overall range per axis: a few unknowns that a noisy or
# partial capture still pins down. The vertical scale only applies on a side
# of the centre with _SMARTCAL_MIN_SIDE_DOTS dots; a side without them keeps
# the uncalibrated range and is only recentred (4.5 deg on those held-back
# dots). It is stored as an ordinary angle fit (no cross terms, hinge at raw
# 0 with the two vertical limits as its gains), so the outputs, the range
# check and the sanity check on load treat it like any.
#
# Gains and offsets are clamped to the bounds a saved fit must keep, inside
# every held-out fold too so that the score is the clamped fit's. More dots
# may be dropped than in the full fit (a third), down to BASIC_MIN_DOTS. The
# fit must then predict held-out dots clearly better than no gaze at all (the
# mean of the other dots, BASIC_SIGNAL_RATIO; captures without gaze score
# 0.96 or more): tracking frozen off the centre is recentred onto the dots
# better than the uncalibrated gaze reads them, and must not be saved.
_SMARTCAL_BASIC_MIN_DOTS = 4
_SMARTCAL_BASIC_SCALE_MARGIN = 0.9
_SMARTCAL_BASIC_SIGNAL_RATIO = 0.7
_SMARTCAL_BASIC_MAX_HELDOUT_DEG = 15.0
# A scale below this (of the uncalibrated range) is not a gain but a lost
# signal; the clamp keeps it from pinning the gaze to the middle.
_SMARTCAL_BASIC_MIN_SCALE = 0.25
_SMARTCAL_BASIC_BACKOFF_STEPS = 12
# The full fit needs this many dots above and below the centre: with fewer it
# can't measure the gain on that side (see above), and the basic fit is used.
_SMARTCAL_MIN_SIDE_DOTS = 2


def _basic_limits(settings) -> tuple:
    """(yaw, up, down) limit tangents of the uncalibrated mapping."""
    return (
        _gaze_limit_tan(settings, "gui_gaze_yaw_max_deg", 40.0),
        _gaze_limit_tan(settings, "gui_gaze_pitch_up_deg", 15.0),
        _gaze_limit_tan(settings, "gui_gaze_pitch_down_deg", 40.0),
    )


def _basic_weights(dots, layout) -> np.ndarray:
    """The centre visits share as much weight as all the other dots together
    (at least the full fit's centre weight). The offset is the recentring,
    and a scale held at its bound must not shift it to make up for the gain
    it lacks on the dots that happen to be captured: that shift carries over
    to the directions without dots."""
    centres = set(_centre_dots(layout))
    count = sum(d in centres for d in dots)
    weight = max(_SMARTCAL_CENTER_WEIGHT, len(dots) - count)
    return np.asarray([weight / max(1, count) if d in centres else 1.0 for d in dots])


def _basic_axis(u, t, wts, centre, scaled, scale: bool, max_scale: float, max_bias: float) -> tuple:
    """(scale, offset) of one axis, t ~ scale * u + offset where ``scaled``
    (a mask of the rows on a side the scale applies to) and t ~ u + offset
    elsewhere. Weighted least squares, clamped. ``scale`` False keeps the
    uncalibrated scale and only recentres: on the centre visits (mask
    ``centre``) when there are any, since the other dots then also carry the
    scale error that is not fit."""
    s = 1.0
    if scale and scaled.sum() >= 2:
        f = np.where(scaled, u, 0.0)
        t = t - np.where(scaled, 0.0, u)
        mf, mt = np.average(f, weights=wts), np.average(t, weights=wts)
        var = float(np.sum(wts * (f - mf) ** 2))
        if var > 1e-12:
            s = float(np.sum(wts * (f - mf) * (t - mt)) / var)
        s = min(max_scale, max(_SMARTCAL_BASIC_MIN_SCALE, s))
        b = float(np.average(t - s * f, weights=wts))
    else:
        if centre.any():
            wts = wts * centre
        b = float(np.average(t - u, weights=wts))
    return s, min(max_bias, max(-max_bias, b))


def _basic_sides(dots, layout) -> tuple:
    """Whether the vertical scale applies (up, down): only on a side with
    _SMARTCAL_MIN_SIDE_DOTS dots, since a scale carried over to a side
    without them is a guess at the model's up/down ratio there, and was
    found to read that side worse than leaving it uncalibrated."""
    return (
        sum(layout[d][1] > 0.0 for d in dots) >= _SMARTCAL_MIN_SIDE_DOTS,
        sum(layout[d][1] < 0.0 for d in dots) >= _SMARTCAL_MIN_SIDE_DOTS,
    )


def _basic_vertical_scales(params) -> tuple:
    """(up, down) vertical scale of a basic fit."""
    _, _, sy, _, (up, down) = params
    return (sy if up else 1.0), (sy if down else 1.0)


def _basic_solve(U, T, dots, layout, mode, limits) -> tuple:
    """(sx, bx, sy, by, sides) for the uncalibrated tangents U (N x 2) and
    dot tangents T of ``dots``, with ``mode`` (scale sideways, scale
    vertically); sy applies on the vertical ``sides`` (see _basic_sides)."""
    wts = _basic_weights(dots, layout)
    centre = np.isin(dots, _centre_dots(layout))
    sides = _basic_sides(dots, layout)
    everywhere = np.ones(len(dots), dtype=bool)
    on_side = np.where(U[:, 1] >= 0.0, sides[0], sides[1])
    yaw, up, down = limits
    max_gain = _SMARTCAL_MAX_GAIN * _SMARTCAL_ANGLE_REF
    max_sx, max_sy = max_gain / yaw, max_gain / max(up, down)
    max_bias = _SMARTCAL_MAX_BIAS * _SMARTCAL_ANGLE_REF
    # A gain at its bound plus an offset can still carry a modest gaze to the
    # edge (the ring check of _affine_is_sane). Back the gains off, then the
    # offsets, until it doesn't.
    for _ in range(_SMARTCAL_BASIC_BACKOFF_STEPS):
        sx, bx = _basic_axis(U[:, 0], T[:, 0], wts, centre, everywhere, mode[0], max_sx, max_bias)
        sy, by = _basic_axis(U[:, 1], T[:, 1], wts, centre, on_side, mode[1], max_sy, max_bias)
        params = sx, bx, sy, by, sides
        if next_smartcal_transform_is_sane(*_basic_transform(params, limits), SMARTCAL_SPACE_ANGLE):
            break
        if max(sx, sy) > 1.0:
            max_sx, max_sy = min(max_sx, 0.9 * sx), min(max_sy, 0.9 * sy)
        else:
            max_bias *= 0.8
    return params


def _basic_errors(params, U, T) -> np.ndarray:
    """(yaw, pitch) error in degrees of a basic fit at each row."""
    sx, bx, _, by, _ = params
    up, down = _basic_vertical_scales(params)
    fitted = np.column_stack([sx * U[:, 0] + bx, np.where(U[:, 1] >= 0.0, up, down) * U[:, 1] + by])
    return np.degrees(np.arctan(fitted) - np.arctan(T))


def _basic_loo(U, T, dots, layout, limits, mode=None) -> np.ndarray:
    """Held-out (yaw, pitch) errors in degrees at each row: each from a fit of
    the others, with ``mode``, or with the mode chosen on the others (None),
    so the score is not the pick of the modes tried. NaN where too few dots
    are left."""
    n = len(dots)
    errors = np.full((n, 2), np.nan)
    for i in range(n):
        keep = np.arange(n) != i
        others = [d for j, d in enumerate(dots) if j != i]
        if len(others) < 2:
            continue
        m = mode if mode is not None else _basic_choose(U[keep], T[keep], others, layout, limits)
        params = _basic_solve(U[keep], T[keep], others, layout, m, limits)
        errors[i] = _basic_errors(params, U[i : i + 1], T[i : i + 1])[0]
    return errors


def _basic_choose(U, T, dots, layout, limits) -> tuple:
    """Per axis, whether fitting the scale predicts held-out dots better than
    the offset alone (by _SMARTCAL_BASIC_SCALE_MARGIN)."""

    # By the median, so that the dots a bad setup gets wrong do not decide.
    def median_error(mode):
        errors = np.abs(_basic_loo(U, T, dots, layout, limits, mode))
        return [float(np.median(e[np.isfinite(e)])) if np.isfinite(e).any() else math.inf for e in errors.T]

    off, scaled = median_error((False, False)), median_error((True, True))
    return tuple(bool(scaled[a] < _SMARTCAL_BASIC_SCALE_MARGIN * off[a]) for a in (0, 1))


def _basic_drop_outliers(U, T, dots, layout, limits) -> tuple:
    """The rows to keep and the dropped dots as (dot, held-out error), like
    _drop_inconsistent_dots, up to a third of the dots."""
    keep = list(range(len(dots)))
    dropped = []
    centres = set(_centre_dots(layout))
    max_dropped = max(_SMARTCAL_MAX_DROPPED, len(dots) // 3)
    while len(keep) > _SMARTCAL_BASIC_MIN_DOTS and len(dropped) < max_dropped:
        kept = [dots[i] for i in keep]
        mode = _basic_choose(U[keep], T[keep], kept, layout, limits)
        errors = np.hypot(*_basic_loo(U[keep], T[keep], kept, layout, limits, mode).T)
        spare_centre = sum(d in centres for d in kept) > 1
        candidates = [i for i, d in enumerate(kept) if (spare_centre or d not in centres) and np.isfinite(errors[i])]
        if not candidates:
            break
        worst = max(candidates, key=lambda i: errors[i])
        rest = np.delete(errors, worst)
        rest = rest[np.isfinite(rest)]
        if not rest.size:
            break
        limit = max(_SMARTCAL_OUTLIER_MIN_DEG, _SMARTCAL_OUTLIER_RATIO * float(np.median(rest)))
        if errors[worst] <= limit:
            break
        dropped.append((kept[worst], float(errors[worst])))
        del keep[worst]
    return keep, dropped


def _basic_transform(params, limits) -> tuple:
    """A basic fit as a stored angle fit (w, b), see the module header."""
    sx, bx, _, by, _ = params
    s_up, s_down = _basic_vertical_scales(params)
    yaw, up, down = limits
    return [sx * yaw, 0.0, 0.0, s_down * down, 0.0, s_up * up], [bx, by]


def _null_heldout_deg(T, dots, layout) -> float:
    """Mean held-out error in degrees of no gaze at all: each dot predicted
    as the weighted mean of the others."""
    errors = []
    for i in range(len(dots)):
        keep = np.arange(len(dots)) != i
        others = [d for j, d in enumerate(dots) if j != i]
        guess = np.average(T[keep], axis=0, weights=_basic_weights(others, layout))
        errors.append(np.hypot(*np.degrees(np.arctan(guess) - np.arctan(T[i]))))
    return float(np.mean(errors))


def _fit_basic(medians: dict, tangents, layout, settings, result) -> tuple | None:
    """The basic fit (see above) of the captured dots as (w, b, medians it
    kept), filling ``result``, or None with ``result.reason`` set."""
    eye = result.eye
    dots = sorted(medians)
    result.dots_used = len(dots)
    if len(dots) < _SMARTCAL_BASIC_MIN_DOTS:
        result.reason = "too_few_dots"
        return None
    limits = _basic_limits(settings)
    U = np.asarray([smartcal_gaze_to_tangents(*medians[d], settings) for d in dots], dtype=np.float64)
    T = np.asarray([tangents[d] for d in dots], dtype=np.float64)
    keep, dropped = _basic_drop_outliers(U, T, dots, layout, limits)
    dots = [dots[i] for i in keep]
    U, T = U[keep], T[keep]
    result.dropped, result.dots_used = dropped, len(dots)
    mode = _basic_choose(U, T, dots, layout, limits)
    params = _basic_solve(U, T, dots, layout, mode, limits)
    heldout = np.hypot(*_basic_loo(U, T, dots, layout, limits).T)
    if not np.isfinite(heldout).any():
        result.reason = "degenerate"
        return None
    result.heldout_mean = float(np.nanmean(heldout))
    result.heldout_worst = float(np.nanmax(heldout))
    result.fit_error = float(np.mean(np.hypot(*_basic_errors(params, U, T).T)))
    null = _null_heldout_deg(T, dots, layout)
    logger.info(
        "NEXT smart cal (eye %s): basic fit from %d dots (scale %.2f sideways%s, %.2f up / %.2f down%s, "
        "offset %+.1f/%+.1f deg): held-out %.1f deg (worst %.1f), no gaze %.1f deg%s",
        eye,
        len(dots),
        params[0],
        "" if mode[0] else " fixed",
        *_basic_vertical_scales(params),
        "" if mode[1] else " fixed",
        math.degrees(math.atan(params[1])),
        math.degrees(math.atan(params[3])),
        result.heldout_mean,
        result.heldout_worst,
        null,
        f"; dropped {', '.join(f'{dot} ({error:.1f} deg)' for dot, error in dropped)}" if dropped else "",
    )
    if result.heldout_mean > min(_SMARTCAL_BASIC_MAX_HELDOUT_DEG, _SMARTCAL_BASIC_SIGNAL_RATIO * null):
        logger.warning(
            "NEXT smart cal (eye %s): the basic fit misses by %.1f deg held out, against %.1f deg for no "
            "gaze at all: the captures carry too little gaze to calibrate on.",
            eye,
            result.heldout_mean,
            null,
        )
        result.reason = "inconsistent"
        return None
    w, b = _basic_transform(params, limits)
    if not _new_fit_is_sane(w, b):
        logger.warning("NEXT smart cal (eye %s): rejected basic transform W=%s B=%s.", eye, w, b)
        result.reason = "degenerate"
        return None
    return w, b, {d: medians[d] for d in dots}


def _full_fit(ep, medians: dict, tangents, layout, result) -> tuple | None:
    """The full fit (see the module header) of one eye's captures as (w, b,
    medians it kept), filling ``result``, or None with ``result.reason`` set."""
    eye = result.eye
    dots = sorted(medians)
    if len(dots) < _SMARTCAL_MIN_DOTS:
        result.reason = "too_few_dots"
        logger.warning(
            "NEXT smart cal (eye %s): only %d/%d dots captured (<%d); skipping the full fit.",
            eye,
            len(dots),
            len(layout),
            _SMARTCAL_MIN_DOTS,
        )
        return None

    R = np.asarray([medians[d] for d in dots], dtype=np.float64)  # N x 2 raw gaze

    # Degenerate-input guard: the dots span most of the gaze range, so the
    # raw medians must show real movement in both axes. A near-constant
    # cluster (frozen tracking, eye not following the dot) makes lstsq
    # amplify noise into gains of 100+.
    spread = R.max(axis=0) - R.min(axis=0)
    if float(spread.min()) < _SMARTCAL_MIN_RAW_SPREAD:
        logger.warning(
            "NEXT smart cal (eye %s): raw gaze spread %.3f/%.3f (x/y) is too "
            "small for the full fit - was the eye following the dots?",
            eye,
            float(spread[0]),
            float(spread[1]),
        )
        result.reason = "no_spread"
        return None

    # A bad dot can sway the choice of curve, so choose again on the dots
    # that are left, and drop under that choice.
    saturation = _choose_saturation(medians, tangents, layout)
    kept, dropped = _drop_inconsistent_dots(medians, tangents, layout, saturation)
    if dropped:
        saturation = _choose_saturation(kept, tangents, layout)
        medians, dropped = _drop_inconsistent_dots(medians, tangents, layout, saturation)
    else:
        medians = kept
    result.dropped, result.dots_used = dropped, len(medians)
    # Captured from a gaze that did not rest: the same held-out check as
    # any dot has just decided which of them stay.
    result.unrested = [dot for dot in getattr(ep, "_next_smartcal_unrested", None) or () if dot in medians]
    if result.unrested:
        logger.warning(
            "NEXT smart cal (eye %s): the gaze did not rest on %d of the %d dots used (%s); "
            "they are taken from its steadiest moment on each. A noisy camera image does this.",
            eye,
            len(result.unrested),
            len(medians),
            ", ".join(str(dot) for dot in result.unrested),
        )
    if dropped:
        logger.warning(
            "NEXT smart cal (eye %s): dropped %d dot(s) that do not fit with the others: %s",
            eye,
            len(dropped),
            ", ".join(f"{dot} ({error:.1f} deg held out)" for dot, error in dropped),
        )
    dots = sorted(medians)
    R = np.asarray([medians[d] for d in dots], dtype=np.float64)
    T = np.asarray([tangents[d] for d in dots], dtype=np.float64)

    # Without dots on both sides of the centre the gain on the missing side
    # is never measured, and the fit would carry the other side's over to it.
    above = sum(layout[d][1] > 0.0 for d in dots)
    below = sum(layout[d][1] < 0.0 for d in dots)
    if min(above, below) < _SMARTCAL_MIN_SIDE_DOTS:
        logger.warning(
            "NEXT smart cal (eye %s): %d dot(s) above and %d below the centre: the full fit needs %d on each side.",
            eye,
            above,
            below,
            _SMARTCAL_MIN_SIDE_DOTS,
        )
        result.reason = "one_sided"
        return None

    solved = _solve_angle_fit(medians, tangents, layout, saturation=saturation)
    if solved is None:
        result.reason = "degenerate"
        return None
    w, b = solved

    # Diagnostic dump (INFO so it shows without debug config): each held
    # dot's raw median, where the dot really is, and how far the fit lands
    # from it. Rings that do not separate in raw mean the model output is
    # plateauing; a sign inverted against the dot means the capture is
    # flipped; wide scatter means a noisy follow.
    errors = _fit_errors_deg(w, b, medians, tangents)
    # Held out from the choice of curve too, so that the score below is
    # not the pick of the curves tried (see _heldout_errors_deg).
    heldout = _heldout_errors_deg(medians, tangents, layout, None)
    heldout_deg = np.hypot(heldout[:, 0], heldout[:, 1])
    if np.isfinite(heldout_deg).any():
        result.heldout_mean = float(np.nanmean(heldout_deg))
        result.heldout_worst = float(np.nanmax(heldout_deg))
    truth = np.degrees(np.arctan(T))
    logger.info(
        "NEXT smart cal (eye %s) captures: dot raw -> dot angle (yaw, pitch deg), fit error and "
        "held-out error (deg):\n%s",
        eye,
        "\n".join(
            f"  {d:2d} ({R[i, 0]:+.3f}, {R[i, 1]:+.3f}) -> ({truth[i, 0]:+5.1f}, {truth[i, 1]:+5.1f})"
            f"  err ({errors[i, 0]:+.1f}, {errors[i, 1]:+.1f})"
            f"  held-out ({heldout[i, 0]:+.1f}, {heldout[i, 1]:+.1f})"
            for i, d in enumerate(dots)
        ),
    )

    # A usable fit must land close to its own fitting points AND look like
    # a gentle polish. Otherwise keep whatever the user had before.
    residual = float(np.mean(np.hypot(errors[:, 0], errors[:, 1])))
    result.fit_error = residual
    if residual > _SMARTCAL_MAX_RESIDUAL_DEG:
        logger.warning(
            "NEXT smart cal (eye %s): the full fit misses its own dots by %.1f deg "
            "on average (limit %.0f; attempted W=%s B=%s): captures look inconsistent.",
            eye,
            residual,
            _SMARTCAL_MAX_RESIDUAL_DEG,
            [round(v, 4) for v in w],
            [round(v, 4) for v in b],
        )
        result.reason = "inconsistent"
        return None
    w_fit, b_fit = w, b
    w, b, clamped = _clamp_angle_transform(w, b)
    if clamped:
        logger.info(
            "NEXT smart cal (eye %s): fit W=%s B=%s exceeds gain %.1f; "
            "clamped to W=%s B=%s (model under-reads this user).",
            eye,
            [round(v, 4) for v in w_fit],
            [round(v, 4) for v in b_fit],
            _SMARTCAL_MAX_GAIN,
            [round(v, 4) for v in w],
            [round(v, 4) for v in b],
        )
    if not _new_fit_is_sane(w, b):
        logger.warning(
            "NEXT smart cal (eye %s): rejected degenerate transform W=%s B=%s (gain or centre out of bounds).",
            eye,
            [round(v, 4) for v in w],
            [round(v, 4) for v in b],
        )
        result.reason = "degenerate"
        return None
    new_mean = result.heldout_mean
    if new_mean is None or not math.isfinite(new_mean):
        # No dot could be held out, so nothing says this fit is any good.
        logger.warning("NEXT smart cal (eye %s): the full fit could not be scored.", eye)
        result.reason = "degenerate"
        return None
    return w, b, medians


def _apply_fit(ep, targets, w, b, medians: dict, tangents, settings, result, outcome) -> None:
    """Save the fit (w, b) to every eye processor in ``targets`` and set
    ``result.outcome`` to ``outcome``.

    A fit that passed its own checks always replaces the mapping in use: the
    user asked for a calibration of the headset as it sits now. It used to be
    saved only when it scored better than the current mapping on the new
    captures, which kept an older calibration over a sound new one. The two
    scores were never alike (the new fit's is from fits that each lack a dot,
    the current mapping's is not), and the model reads the same dot several
    degrees apart from one start of the app to the next, which a calibration
    from the earlier start can't follow. The current mapping's error on these
    captures is still logged."""
    eye = result.eye
    kind = "basic fit" if outcome == SMARTCAL_APPLIED_BASIC else "new fit"
    new_mean = result.heldout_mean
    current_mean = float(np.mean(np.hypot(*_current_mapping_errors_deg(ep, medians, tangents, settings).T)))
    if math.isfinite(current_mean):
        result.current_mean = current_mean
    logger.info(
        "NEXT smart cal (eye %s): %s %.1f deg held out; the mapping it replaces read these dots %.1f deg off.",
        eye,
        kind,
        new_mean,
        current_mean,
    )
    for dst in targets:
        _claim_for_model(dst)
        dst.config.next_smartcal_w = list(w)
        dst.config.next_smartcal_b = list(b)
        dst.config.next_smartcal_warp = SMARTCAL_SPACE_ANGLE
        dst.config.next_smartcal_gaze_space = getattr(dst, "_next_gaze_space", "norm")
        dst._next_smartcal_gaze_space = dst.config.next_smartcal_gaze_space
        dst._next_fit_mismatch_logged = False
        dst._next_smartcal_w = list(w)
        dst._next_smartcal_b = list(b)
        dst._next_smartcal_warp = SMARTCAL_SPACE_ANGLE
    result.outcome = outcome
    errors = np.hypot(*_fit_errors_deg(w, b, medians, tangents).T)
    logger.info(
        "NEXT smart cal (eye %s%s): %s from %d dots: W=%s B=%s, mean error %.1f deg "
        "(worst %.1f), held-out %.1f deg (worst %.1f), vertical gain up/down %.2f",
        eye,
        ", dominant: applied to both eyes" if len(targets) > 1 else "",
        kind,
        len(medians),
        [round(v, 4) for v in w],
        [round(v, 4) for v in b],
        float(np.mean(errors)),
        float(np.max(errors)),
        new_mean,
        result.heldout_worst,
        w[5] / w[3] if w[3] else float("nan"),
    )


def _fit_next_smartcal(
    eye_processors: list, baseconfig, settings, gaze_range=None, layout=NEXT_SMARTCAL_DOTS, results=None
) -> bool:
    """Least-squares fit the per-eye transform from raw gaze to true gaze angle
    (see the module header) on the per-dot raw medians. When that full fit
    can't be used, the basic fit (see _fit_basic) is tried on the same
    captures. A fit that passes its checks is always saved (see _apply_fit).

    ``gaze_range`` is the range the overlay really placed its dots in
    (parse_overlay_gaze_range); None assumes the overlay defaults. ``layout``
    holds the normalised positions of the dots that were shown.

    In the per-eye gaze modes (gui_NEXT_gaze_mode, see next_eye_gaze) the gaze
    transform is fit ONCE, on the dominant eye, and applied to both eyes. Each
    eye's own fit would pull it onto the dots and erase exactly the deviation
    independent mode exists to show; the dominant eye is the one that actually
    fixates them. Both eyes share one monocular head, so one user-level
    correction fits both. (Lid/brow anchors stay per eye.)

    Appends a SmartCalEyeResult per fitted eye to ``results`` when given.
    Returns True if anything was saved: a gaze transform, or only the lid/brow
    anchors (gaze_fit_applied tells the two apart)."""
    tangents = next_smartcal_dot_tangents(gaze_range, layout)
    saved_any = False
    sources = eye_processors
    shared_fit = False
    if gaze_mode_from_settings(settings) != GAZE_MODE_FUSED:
        dominant = dominant_eye_from_settings(settings)
        source = [ep for ep in eye_processors if getattr(ep, "eye_id", None) == dominant]
        if source:
            sources, shared_fit = source, True
    for ep in sources:
        eye = getattr(ep, "eye_id", "?")
        targets = eye_processors if shared_fit else [ep]
        captured = _dot_medians(ep, len(layout))
        result = SmartCalEyeResult(eye=eye, dots_total=len(layout), dots_used=len(captured))
        full = _full_fit(ep, dict(captured), tangents, layout, result)
        applied = full is not None
        if applied:
            _apply_fit(ep, targets, *full, tangents, settings, result, SMARTCAL_APPLIED)
        else:
            basic = SmartCalEyeResult(eye=eye, dots_total=len(layout), full_fit=result.reason)
            basic.unrested = [dot for dot in getattr(ep, "_next_smartcal_unrested", None) or () if dot in captured]
            fit = _fit_basic(captured, tangents, layout, settings, basic)
            if fit is not None:
                _apply_fit(ep, targets, *fit, tangents, settings, basic, SMARTCAL_APPLIED_BASIC)
                basic.unrested = [dot for dot in basic.unrested if dot in fit[2]]
                result, applied = basic, True
        if results is not None:
            results.append(result)
        if not applied:
            continue
        saved_any = True
        w, b = ep._next_smartcal_w, ep._next_smartcal_b
        # How the other eye's own captures land under the fit it was handed: a
        # real deviation between the eyes shows here, and so does a model that
        # simply reads this eye differently, which the shared fit can't correct.
        for other in eye_processors if shared_fit else ():
            other_medians = _dot_medians(other, len(layout))
            if other is ep or len(other_medians) < _SMARTCAL_MIN_DOTS:
                continue
            off = _fit_errors_deg(w, b, other_medians, tangents)
            logger.info(
                "NEXT smart cal (eye %s under the fit of eye %s): mean error %.1f deg, "
                "mean offset (yaw %+.1f, pitch %+.1f)",
                getattr(other, "eye_id", "?"),
                eye,
                float(np.mean(np.hypot(off[:, 0], off[:, 1]))),
                float(np.mean(off[:, 0])),
                float(np.mean(off[:, 1])),
            )

    # The lid/brow anchors are fit independently of the gaze transform: they
    # need far less data, so a gaze fit that was rejected (or skipped for too
    # few dots) must not cost the user their lid/brow calibration.
    if getattr(settings, "gui_NEXT_calib_lids_brows", True):
        saved_any = _fit_next_smartcal_neutrals(eye_processors) or saved_any

    if saved_any:
        baseconfig.save()
    return saved_any


def _refinement_sources(eye_processors: list, settings):
    """(eye processors whose Smart Calib mapping the gaze refinement targets,
    gaze slots to fit). Fused gaze: every calibrated eye, the fused gaze and
    each eye's own gaze (the fused output is an eye's own gaze while the other
    is missing). Per-eye modes: the dominant eye alone, as _fit_next_smartcal
    does, so a real deviation of the other eye is never fitted away."""
    calibrated = [ep for ep in eye_processors if getattr(ep, "_next_smartcal_w", None) is not None]
    if gaze_mode_from_settings(settings) == GAZE_MODE_FUSED:
        return calibrated, ("fused", "mono_l", "mono_r"), slice(6, 8)
    dominant = dominant_eye_from_settings(settings)
    sources = [ep for ep in calibrated if getattr(ep, "eye_id", None) == dominant]
    if dominant == EyeId.RIGHT:
        return sources, ("mono_r",), slice(10, 12)
    return sources, ("mono_l",), slice(8, 10)


def fit_session_gaze_refinement(refinement, eye_processors, settings, baseconfig, passes, events, gaze_range, layout):
    """Refit the session gaze refinement (next_refinement) from a Smart Calib
    run's recorded passes, after its fit. The target of each dot is the raw
    gaze the Smart Calib mapping now in effect reads as that dot, so refined
    gaze goes through that mapping as raw gaze did. A run that leaves no
    refinement worth keeping clears the old one. Returns the refinement
    stored, or None."""
    if refinement is None:
        return None
    tangents = next_smartcal_dot_tangents(gaze_range, layout)
    sources, slots, cols = _refinement_sources(eye_processors, settings)
    dot_frames = {
        dot: [fr for start, end in spans for fr in frames_between(passes, start, end)]
        for dot, spans in capture_windows(events).items()
        if isinstance(dot, int) and 0 <= dot < len(tangents)
    }
    targets = {}
    for dot, frames in dot_frames.items():
        eyes = (0, 1) if cols.start == 6 else ((0,) if cols.start == 8 else (1,))
        open_frames = [
            fr.vec[cols]
            for fr in frames
            if fr.vec.shape[0] >= cols.stop and min(fr.lid(e) for e in eyes) >= GAZE_MIN_LID
        ]
        if not open_frames or not sources:
            continue
        start = np.median(np.asarray(open_frames, dtype=np.float64), axis=0)
        found = [
            invert_mapping(lambda x, y, ep=ep: current_gaze_tangents(ep, x, y, settings), tangents[dot], start)
            for ep in sources
        ]
        found = [p for p in found if p is not None]
        if found:
            targets[dot] = np.mean(found, axis=0)
    state, reports = (None, {})
    if refinement.feat_dim and targets:
        started = time.perf_counter()
        state, reports = fit_gaze_refinement(
            dot_frames, targets, slots, refinement.model, refinement.feat_dim, getattr(refinement, "tap_shape", None)
        )
        logger.info("NEXT gaze refinement: fitted in %.2f s.", time.perf_counter() - started)
    for slot, report in reports.items():
        logger.info(
            "NEXT gaze refinement %s: %s (held-out dot error %.3f -> %s -> %s, %d frames on %d dots)",
            slot,
            report.kind,
            report.loto_none,
            "-" if report.loto_l1 is None else f"{report.loto_l1:.3f}",
            "-" if report.cv_l3 is None else f"{report.cv_l3:.3f}",
            report.frames,
            report.targets,
        )
    settings.next_refine_gaze = None if state is None else state.to_payload()
    baseconfig.save()
    if state is None:
        logger.info(
            "NEXT gaze refinement: none kept for this session (%d of %d dots targeted).", len(targets), len(tangents)
        )
    return state


def gaze_fit_applied(results) -> bool:
    """Whether a run replaced the gaze calibration of any eye. A run that only
    saved the lid/brow anchors kept the gaze calibration the user had."""
    return any(result.outcome in (SMARTCAL_APPLIED, SMARTCAL_APPLIED_BASIC) for result in results)


# Before the first dot is captured, the instruction and the centre dot stay up
# until the gaze has rested for READY_REST_S: longer than a reading fixation
# (about 0.25 s), so the user is looking at the dot and not reading. Then the
# text goes away for the rest of the run. After READY_TIMEOUT_S it starts
# anyway.
READY_REST_S = 0.8
READY_TIMEOUT_S = 15.0
# Every dot then stays up for DOT_DWELL_S from the moment the overlay holds
# it, so the dots keep one beat. They used to leave as soon as they were
# captured: 1.3 s apart while the gaze rested at once, and anything up to 2.4 s
# for a dot it took longer on, which made the run lurch. Within that time the
# gaze has DOT_REST_TIMEOUT_S to come to rest, which still leaves
# DOT_MIN_CAPTURE_S of capture.
DOT_DWELL_S = 0.8
DOT_REST_TIMEOUT_S = 0.6
DOT_MIN_CAPTURE_S = 0.2
# The gaze needs this long to react when the text goes away.
REACTION_S = 0.3


# The dots reach at most this fraction of the headset's binocular view, so the
# outermost dot and most of its converging ring stay on screen.
CALIBRATION_COVERAGE = 0.9


# How far out the dots go (sideways, up, down in degrees), before the overlay
# pulls them in to what both eyes can see. This is the range the eyes work in:
# past about 25 degrees people turn their head, and the fit is in angles, so
# it carries on straight beyond the outermost dot.
#
# It used to be the range the models were trained on, or the output gaze
# limits where those are wider (36.7 / 20 / 40 on a wide headset), which put
# dots 35 degrees sideways and 38 down at the edge of the lens. Nobody holds
# a fixation there and the lower lid covers the pupil: on recorded runs the
# raw gaze at 38 degrees down read higher than at 22 down. Those dots did
# not just fail, they bent the fit for the range people use. Fitting one run
# and scoring the dots of another within 20 degrees: 6.7 degrees off with
# the far dots in the fit, 4.8 without them, where the same dots read 4
# degrees apart between the two runs to begin with.
CALIBRATION_RANGE_DEG = (30.0, 20.0, 28.0)


def calibration_range_args() -> list:
    """Overlay flags that spread the dots over CALIBRATION_RANGE_DEG. The
    overlay pulls them in to what both eyes can see on the headset and logs
    the range it used."""
    yaw, up, down = CALIBRATION_RANGE_DEG
    return [
        f"--coverage={CALIBRATION_COVERAGE:g}",
        f"--max-deg={yaw:g}",
        f"--max-deg-up={up:g}",
        f"--max-deg-down={down:g}",
    ]


def start_when_ready(overlay, trace, events: list, keep_going) -> None:
    """Start a pass with the centre dot up and wait until the user rests
    their gaze on it, then hide the instruction (sent before). Appends
    (time, "ready", rested) to ``events``."""
    overlay.send(CMD_START_PASS)
    overlay.wait_for(SIG_PASS_RUNNING, keep_going)
    overlay.send(CMD_DOT, 0.0, 0.0)
    overlay.wait_for(SIG_DOT_HELD, keep_going)
    rested = trace.wait_until_resting(READY_TIMEOUT_S, READY_REST_S, keep_going)
    if not keep_going():
        raise OverlayStopped
    if not rested:
        logger.warning("Calibration overlay: the gaze did not rest on the first dot. Starting anyway.")
    overlay.send(CMD_HIDE_TEXT)
    events.append((time.monotonic(), "ready", rested))
    overlay.pause(REACTION_S, keep_going)


def show_dot_and_capture(overlay, trace, events: list, dot, position, keep_going) -> dict:
    """Show the dot at ``position`` (None: it is already up), wait until the
    gaze rests on it and capture it. The dot stays up for DOT_DWELL_S
    whatever the gaze did. Returns [(processor, frames)].

    A gaze that does not rest in time (see gaze_capture) is captured from
    the steadiest stretch of the wait instead, after an "unrested" event, so
    that a camera too noisy for the rest rule still gets its dots. No frames
    when even that stretch was a moving gaze."""
    if position is not None:
        overlay.send(CMD_DOT, *position)
        events.append((time.monotonic(), "show", dot))
        overlay.wait_for(SIG_DOT_HELD, keep_going)
    held = time.monotonic()
    leave = held + DOT_DWELL_S
    events.append((held, "held", dot))
    rested = trace.wait_until_resting(DOT_REST_TIMEOUT_S, keep_going=keep_going)
    if not keep_going():
        raise OverlayStopped
    if not rested:
        events.append((time.monotonic(), "unrested", dot))
        stretch = trace.steadiest_stretch()
        if stretch is None:
            # A gaze that kept moving is not a fixation of this dot.
            captured = [(ep, []) for ep in trace.processors]
        else:
            events.append((stretch[0], "capture", dot))
            events.append((stretch[1], "captured", dot))
            captured = trace.frames(*stretch)
    else:
        start = time.monotonic()
        overlay.pause(max(DOT_MIN_CAPTURE_S, min(NEXT_SMARTCAL_CAPTURE_WINDOW_S, leave - start)), keep_going)
        end = time.monotonic()
        events.append((start, "capture", dot))
        events.append((end, "captured", dot))
        captured = trace.frames(start, end)
    overlay.pause(leave - time.monotonic(), keep_going)
    return captured


def _show_dots(overlay, trace, eye_processors: list, layout, events: list) -> None:
    """Show the dots of ``layout`` one after another and capture each once the
    gaze rests on it. Appends what happened when to ``events``, and (time,
    "end", None) once the last dot is done."""
    from localization import tr

    overlay.wait_for(SIG_READY, overlay_keep_going)
    # Text sent before the pass starts replaces the overlay's own.
    overlay.send_text(CMD_TEXT, tr("smartcal.follow"))
    start_when_ready(overlay, trace, events, overlay_keep_going)
    for dot, position in enumerate(layout):
        # The ready dot is the centre: a layout that starts there captures it.
        shown = None if dot == 0 and tuple(position) == (0.0, 0.0) else position
        captured = show_dot_and_capture(overlay, trace, events, dot, shown, overlay_keep_going)
        logger.debug("NEXT smart cal: captured dot %d", dot)
        for ep, frames in captured:
            ep._next_smartcal_samples[dot] = [tuple(values) for _, *values in frames]
    overlay.send(CMD_END_PASS)
    overlay.wait_for(SIG_PASS_ENDED, overlay_keep_going)
    events.append((time.monotonic(), "end", None))
    unrested = unrested_dots(events)
    for ep in eye_processors:
        ep._next_smartcal_unrested = unrested


def unrested_dots(events) -> list:
    """The dots whose capture is the steadiest stretch of a gaze that did not
    rest on them (see show_dot_and_capture)."""
    return sorted({dot for _, kind, dot in events if kind == "unrested"})


def _announce_result(results) -> None:
    """Say in the headset whether the gaze calibration was set: a small notice
    over the game, with a quiet sound when it was. The overlay is gone by
    then (the fits ran with the user back in the game)."""
    from smartcal_report import headset_report

    if results and overlay_keep_going():
        # The success sound says the gaze was recalibrated, not that only the
        # lid/brow anchors were saved beside a kept gaze fit.
        announce(headset_report(results), gaze_fit_applied(results), overlay_keep_going)


def _overlay_gaze_range(overlay):
    gaze_range = parse_overlay_gaze_range(overlay.log_text())
    if gaze_range is None:
        logger.warning("NEXT smart cal: the overlay did not report where it drew the dots. Not fitting.")
    else:
        logger.info("NEXT smart cal: overlay dots span +-%.1f deg yaw, %.1f..%.1f deg elevation.", *gaze_range[:3])
    return gaze_range


def _active_refinement():
    """The running shared NEXT model's NextRefinement, or None."""
    try:
        from next_stereo_model import current_coordinator

        return getattr(current_coordinator(), "refinement", None)
    except Exception:
        return None


@Async
def next_smartcal_overlay(
    eye_processors: list, settings, baseconfig, layout=NEXT_SMARTCAL_DOTS, *, notify: bool = False
) -> None:
    """Show the Smart Calib dots in the overlay's interactive mode and fit the
    NEXT smart-cal transform to what the eyes did. The overlay closes after
    the last dot: the fits take several seconds, which the user spends back
    in the game, and a short notice then says how they went. ``notify`` shows
    the user a dialog when the overlay can't run (the GUI button, not the
    in-VR trigger)."""
    if not begin_overlay_run(OVERLAY_RUN_SMARTCAL):
        return
    overlay = None
    results = []
    events = []
    gaze_range = None
    trace = None
    finished = False
    passes = None
    started = time.monotonic()
    refinement = _active_refinement()
    try:
        with OverlaySession("interactive", *calibration_range_args()) as overlay:
            # Fresh sample state for this run.
            for ep in eye_processors:
                ep._next_smartcal_samples = {}
                ep._next_smartcal_unrested = []
            trace = GazeTrace(eye_processors)
            if refinement is not None:
                # The captures, the Smart Calib fit and the refinement all
                # read the model's own gaze.
                refinement.suspend_gaze = True
                refinement.start_recording()
            try:
                _show_dots(overlay, trace, eye_processors, layout, events)
                passes = refinement.stop_recording() if refinement is not None else []
                gaze_range = _overlay_gaze_range(overlay)
            except OverlayStopped:
                logger.info("NEXT smart calibration stopped.")
            overlay.send(CMD_QUIT)
            overlay.finish()
        if passes is not None and gaze_range is not None:
            _fit_next_smartcal(eye_processors, baseconfig, settings, gaze_range, layout, results)
            try:
                fit_session_gaze_refinement(
                    refinement, eye_processors, settings, baseconfig, passes, events, gaze_range, layout
                )
            except Exception:
                logger.exception("NEXT gaze refinement: fit failed; continuing without it")
                settings.next_refine_gaze = None
                try:
                    baseconfig.save()
                except Exception:
                    logger.exception("NEXT gaze refinement: could not save the cleared refinement")
            finished = True
            if refinement is not None:
                # The new calibration tracks from here on, notice or not.
                refinement.suspend_gaze = False
            _announce_result(results)
    except TimeoutError:
        logger.warning("NEXT smart calibration timed out before completion.")
    except (OSError, struct.error) as e:
        logger.warning(
            "NEXT smart calibration overlay error (%s). Make sure SteamVR is running.",
            e,
        )
        report_overlay_failure(e, overlay, notify)
    finally:
        if refinement is not None:
            refinement.suspend_gaze = False
            refinement.stop_recording()
        # Taken away first: the eye threads stop appending to it.
        traces = trace.close() if trace is not None else {}
        if getattr(settings, "gui_NEXT_smartcal_recording", True):
            _save_recording_safely(traces, layout, gaze_range, settings, events, results, started)
        _publish_report(results, finished)
        end_overlay_run()


# Each run's raw frames are kept in the log folder so that captures from any
# headset can be replayed against changes to the capture and the fit. The
# newest RECORDINGS_KEPT runs stay, at roughly 100 to 200 KB each. The
# gui_NEXT_smartcal_recording setting turns this off.
RECORDING_FORMAT = 2
RECORDINGS_KEPT = 20


def _eye_key(eye) -> str:
    return str(getattr(eye, "name", eye)).lower()


def save_recording(traces: dict, layout, gaze_range, settings, events: list, results: list, started: float):
    """Write the run to ``smartcal/<time>.json`` in the log folder and return
    its path, or None when nothing was traced. ``traces`` maps each eye to
    its frames as (monotonic time, raw x, raw y, lid, brow). Times are seconds from the
    start of the run.

    Format 2: ``layout`` (normalised dot positions), ``gaze_range`` (yaw, top,
    bottom, centre in degrees, or null), ``limits`` (the output gaze limits in
    degrees), ``capture_window_s``, ``events`` as [time, kind, dot] with kind
    "ready" (dot: whether the gaze rested), then per dot "show" (not for a
    centre dot already up), "held" (its ring converged), "capture" and
    "captured" (the frames that captured it), after an "unrested" when the
    gaze did not rest and they are the steadiest stretch of the wait, with no
    "capture" when even that was moving, and a final "end", ``eyes`` as {eye: [[time, raw x, raw y, lid, brow], ...]} with every
    frame of the run, and ``results`` (SmartCalEyeResult per fitted eye)."""
    from utils.logging_utils import log_directory

    # Frames after the last dot (the summary in the headset) say nothing.
    ended = next((at for at, kind, _ in events if kind == "end"), math.inf)
    traces = {_eye_key(eye): [f for f in frames if f[0] <= ended] for eye, frames in traces.items() if frames}
    traces = {eye: frames for eye, frames in traces.items() if frames}
    if not traces:
        return None
    recording = {
        "format": RECORDING_FORMAT,
        "layout": [list(dot) for dot in layout],
        "gaze_range": list(gaze_range) if gaze_range is not None else None,
        "limits": {
            "yaw": float(getattr(settings, "gui_gaze_yaw_max_deg", 40.0)),
            "up": float(getattr(settings, "gui_gaze_pitch_up_deg", 15.0)),
            "down": float(getattr(settings, "gui_gaze_pitch_down_deg", 40.0)),
        },
        "capture_window_s": NEXT_SMARTCAL_CAPTURE_WINDOW_S,
        "events": [[round(at - started, 4), kind, dot] for at, kind, dot in events],
        "eyes": {
            eye: [[round(at - started, 4), *(round(float(v), 5) for v in values)] for at, *values in frames]
            for eye, frames in traces.items()
        },
        "results": [{**asdict(result), "eye": _eye_key(result.eye)} for result in results],
    }
    folder = log_directory() / "smartcal"
    folder.mkdir(parents=True, exist_ok=True)
    path = folder / time.strftime("%Y%m%d-%H%M%S.json")
    path.write_text(json.dumps(recording, separators=(",", ":")), encoding="utf-8")
    for old in sorted(folder.glob("*.json"))[:-RECORDINGS_KEPT]:
        old.unlink(missing_ok=True)
    return path


def samples_from_recording(recording: dict, window_s: float | None = None) -> dict:
    """{eye: {dot: [(raw x, raw y, lid, brow), ...]}}: the samples the fit
    took from a recorded run. With ``window_s``, the frames from when each dot
    was held for that long instead.

    Format 1 recordings captured a fixed window after each dot was held."""
    if recording.get("format", 1) >= 2 and window_s is None:
        windows = []
        starts = {}
        for at, kind, dot in recording["events"]:
            if kind == "capture":
                starts[dot] = at
            elif kind == "captured" and dot in starts:
                windows.append((dot, starts[dot], at))
        return {
            eye: {dot: [tuple(values) for t, *values in frames if start <= t <= end] for dot, start, end in windows}
            for eye, frames in recording["eyes"].items()
        }
    window_s = recording["capture_window_s"] if window_s is None else window_s
    # A dot is sampled until its window closes, the next dot is held or the
    # pass ends, whichever comes first.
    marks = [(at, kind, dot) for at, kind, dot in recording["events"] if kind in ("held", "end")]
    windows = [
        (dot, at, min(at + window_s, marks[i + 1][0] if i + 1 < len(marks) else math.inf))
        for i, (at, kind, dot) in enumerate(marks)
        if kind == "held"
    ]
    samples = {}
    for eye, frames in recording["eyes"].items():
        per_dot = samples.setdefault(eye, {})
        for dot, start, end in windows:
            per_dot[dot] = [tuple(values) for t, *values in frames if start <= t <= end]
    return samples


def _save_recording_safely(*args) -> None:
    try:
        path = save_recording(*args)
        if path is not None:
            logger.info("NEXT smart cal: run recorded to %s", path)
    except Exception:
        logger.exception("NEXT smart cal: could not record the run")


def _publish_report(results, finished: bool) -> None:
    """Log what the run did."""
    try:
        from smartcal_report import log_report

        logger.info("NEXT smart cal report:\n%s", log_report(results, finished))
    except Exception:
        logger.exception("NEXT smart cal: could not build the calibration report")
