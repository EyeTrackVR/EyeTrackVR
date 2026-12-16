"""The optional crop and flips of a camera's picture for NEXT (Algorithm page,
Advanced). Off by default: NEXT gets the whole picture, turned upright.

A crop is ``[x, y, w, h]`` as fractions of the camera's picture before it is
turned (of the eye's half in Bigscreen mode), so it stays on the same part of
the picture when the camera is turned, here or elsewhere. The flips come after
the turn: they mirror the picture as it is seen.
"""

from __future__ import annotations

import math
from threading import Lock
from typing import NamedTuple

from quest_link import is_quest_source

_reset_lock = Lock()
MIN_CROP = 0.1  # of the picture's width and height
WHOLE = (0.0, 0.0, 1.0, 1.0)


class NextView(NamedTuple):
    crop: tuple | None = None
    flip_h: bool = False
    flip_v: bool = False


def clean_crop(crop) -> tuple | None:
    """``crop`` moved and sized to fit in the picture; None for the whole picture
    or a value that is no crop (a hand-edited config)."""
    if not isinstance(crop, (tuple, list)) or len(crop) != 4:
        return None
    try:
        x, y, w, h = (float(v) for v in crop)
    except (TypeError, ValueError, OverflowError):
        return None
    if not all(math.isfinite(v) for v in (x, y, w, h)) or w <= 0 or h <= 0:
        return None
    w, h = min(1.0, max(MIN_CROP, w)), min(1.0, max(MIN_CROP, h))
    x, y = min(1.0 - w, max(0.0, x)), min(1.0 - h, max(0.0, y))
    rect = (x, y, w, h)
    return None if all(abs(a - b) < 1e-3 for a, b in zip(rect, WHOLE)) else rect


def next_view(settings, camera) -> NextView | None:
    """This camera's crop and flips, or None when off or when they change nothing."""
    if getattr(settings, "gui_next_crop_enabled", False) is not True:
        return None
    if is_quest_source(getattr(camera, "capture_source", None)):
        return None  # the headset sends model outputs, not pictures
    with _reset_lock:
        view = NextView(
            clean_crop(getattr(camera, "next_crop", None)),
            getattr(camera, "next_flip_h", False) is True,
            getattr(camera, "next_flip_v", False) is True,
        )
    return view if any(view) else None


def reset_view(camera):
    """Reset is the one edit that writes several fields. Never submit a half-reset frame."""
    with _reset_lock:
        camera.next_crop = None
        camera.next_flip_h = camera.next_flip_v = False


def crop_frame(frame, crop):
    """The part of ``frame`` in ``crop``, at least one pixel each way."""
    if crop is None:
        return frame
    height, width = frame.shape[:2]
    x, y, w, h = crop
    left, top = min(width - 1, round(x * width)), min(height - 1, round(y * height))
    right, bottom = max(left + 1, round((x + w) * width)), max(top + 1, round((y + h) * height))
    return frame[top:bottom, left:right]


def _flip(rect, flip_h, flip_v):
    x, y, w, h = rect
    return (1 - x - w if flip_h else x, 1 - y - h if flip_v else y, w, h)


def _turn(rect, quarter):
    """``rect`` after the picture is turned ``quarter`` degrees counter-clockwise."""
    x, y, w, h = rect
    if quarter == 90:
        return (y, 1 - x - w, h, w)
    if quarter == 180:
        return (1 - x - w, 1 - y - h, w, h)
    if quarter == 270:
        return (1 - y - h, x, h, w)
    return rect


def crop_to_seen(rect, quarter: int, flip_h: bool, flip_v: bool) -> tuple:
    """A crop of the camera's picture, on the picture as seen (turned, then flipped)."""
    return _flip(_turn(rect, quarter), flip_h, flip_v)


def crop_from_seen(rect, quarter: int, flip_h: bool, flip_v: bool) -> tuple:
    """The other way round: a box drawn on the picture as seen, as a stored crop."""
    return _turn(_flip(rect, flip_h, flip_v), -quarter % 360)
