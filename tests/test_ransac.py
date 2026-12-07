"""RANSAC3D tracker: failed fits, the ellipse axes it reports, pye3d
timestamps, and what it draws on."""

from types import SimpleNamespace

import cv2
import numpy as np

import ransac
from eye import EyeId


def _processor(eye_id, *, detect=None):
    """An eye processor looking at a dark pupil ellipse at (40, 40) next to a
    second, differently shaped dark blob."""
    img = np.full((80, 80), 220, dtype=np.uint8)
    cv2.ellipse(img, (40, 40), (14, 8), 0, 0, 360, 0, -1)
    cv2.rectangle(img, (4, 4), (18, 34), 0, -1)
    if detect is None:

        def detect(*_):
            raise KeyError("x")

    return SimpleNamespace(
        eye_id=eye_id,
        rawx=40,
        rawy=40,
        radius=10,
        current_image_gray=img.copy(),
        current_image_gray_clean=img.copy(),
        settings=SimpleNamespace(gui_thresh_add=20),
        failed=0,
        detector_3d=SimpleNamespace(update_and_detect=detect),
        last_projected_sphere={},
        current_frame_number=1,
        current_fps=60,
    )


def _fit_at(monkeypatch, *ellipse):
    monkeypatch.setattr(ransac, "fit_rotated_ellipse_ransac", lambda data, rng: ellipse)


# ── tracking output ──────────────────────────────────────────────────────────


def test_failed_fit_keeps_previous_point_and_lets_the_next_tracker_run(monkeypatch):
    monkeypatch.setattr(ransac, "fit_rotated_ellipse_ransac", lambda data, rng: None)
    proc = _processor(EyeId.LEFT)
    proc.rawx, proc.rawy = 33, 21

    cx, cy, *_ = ransac.RANSAC3D(proc, False)

    # (0, 0) here became a corner gaze for the frame.
    assert (cx, cy) == (33, 21)
    assert proc.failed == 1


def test_ransac_returns_ellipse_axes(monkeypatch):
    _fit_at(monkeypatch, 40.0, 40.0, 7.5, 4.25, 0.0)

    proc = _processor(EyeId.LEFT)
    *_, w, h = ransac.RANSAC3D(proc, False)

    assert (w, h) == (7.5, 4.25)


def test_pye3d_gets_the_capture_timestamp(monkeypatch):
    _fit_at(monkeypatch, 40.0, 40.0, 7.0, 4.0, 0.0)
    seen = []
    proc = _processor(EyeId.LEFT, detect=lambda result, _img: seen.append(result["timestamp"]) or {})
    proc.current_fps = 0.0  # first frame: the fps average is not known yet
    proc.current_capture_ts = 12.5

    ransac.RANSAC3D(proc, False)

    assert seen == [12.5]


def test_ransac_leaves_the_clean_frame_unmodified(monkeypatch):
    """It draws only on the image it shows; the working frame it searched (in
    whole-frame mode, current_image_gray_clean itself) stays untouched."""
    sphere = {"center": (40.0, 40.0), "axes": (30.0, 30.0), "angle": 0.0}
    detected = {"ellipse": {"center": (42.0, 41.0)}, "projected_sphere": sphere, "diameter_3d": 3.0}
    proc = _processor(EyeId.RIGHT, detect=lambda *_: detected)
    img = proc.current_image_gray.copy()
    clean = proc.current_image_gray_clean
    _fit_at(monkeypatch, 40.0, 40.0, 14.0, 8.0, 0.0)

    cx, cy, *_ = ransac.RANSAC3D(proc, False)

    assert (cx, cy) == (40.0, 40.0)
    assert np.array_equal(clean, img)  # nothing drawn onto the searched frame
    # The shown image is a copy of the working image with the eyeball outline on it.
    assert proc.current_image_gray is not clean
    assert not np.array_equal(proc.current_image_gray, img)

