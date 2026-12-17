import logging

import cv2
import numpy as np

from utils.next_view import crop_frame

logger = logging.getLogger(__name__)


def safe_crop(img, x, y, x2, y2, keepsize=False):
    try:
        # The order of the arguments can be reconsidered
        img_h, img_w = img.shape[:2]
        outimg = img[max(0, y) : min(img_h, y2), max(0, x) : min(img_w, x2)].copy()
        reqsize_x, reqsize_y = abs(x2 - x), abs(y2 - y)
        if keepsize and outimg.shape[:2] != (reqsize_y, reqsize_x):
            # If the size is different from the expected size (smaller by the amount that is out of range)
            outimg = cv2.resize(outimg, (reqsize_x, reqsize_y))
        return outimg
    except cv2.error as e:
        if "!ssize.empty()" in str(e):
            print("Image is None or has zero dimensions. Skipping resizing.")
        else:
            raise


# Pillow's Tk bridge is a separate native piece that can be absent even though `from PIL import ImageTk` imports fine
_imagetk_failed = False


def tk_photo_from_rgb(rgb, master, previous=None):
    # RGB uint8 [H, W, 3] -> a Tk image for `master`, or None
    global _imagetk_failed
    import tkinter as tk

    if not _imagetk_failed:
        try:
            from PIL import Image, ImageTk

            image = Image.fromarray(rgb)
            if isinstance(previous, ImageTk.PhotoImage) and (previous.width(), previous.height()) == image.size:
                previous.paste(image)
                return previous
            return ImageTk.PhotoImage(image, master=master)
        except Exception as exc:
            _imagetk_failed = True
            logger.warning(
                "Pillow's Tk image bridge is unavailable (%s); falling back to tkinter's PPM decoder for previews.",
                exc,
            )

    h, w = rgb.shape[:2]
    data = b"P6 %d %d 255 " % (w, h) + np.ascontiguousarray(rgb).tobytes()
    return tk.PhotoImage(master=master, data=data, format="ppm")


# A camera's rotation_angle is counter-clockwise (cv2.getRotationMatrix2D)
# Each quarter turn as a transpose and then a flip: (transpose, flip_h, flip_v)
_QUARTER_TURNS = {
    0: (False, False, False),
    90: (True, False, True),
    180: (False, True, True),
    270: (True, True, False),
}


def quarter_turn(angle) -> int:
    # A camera's rotation_angle as the nearest of 0, 90, 180 and 270
    try:
        return (round(float(angle) / 90.0) * 90) % 360
    except (TypeError, ValueError, OverflowError):
        return 0


def eye_frame(frame, setup_mode: str, left: bool, angle, view=None):
    # This eye's camera picture as NEXT sees it
    if setup_mode == "bigscreen":
        mid = frame.shape[1] // 2
        frame = frame[:, :mid] if left else frame[:, mid:]
    if view is not None:
        frame = crop_frame(frame, view.crop)
    # The view's flips join the turn's own flip, so mirroring never costs a pass of its own after a turn
    transpose, flip_h, flip_v = _QUARTER_TURNS[quarter_turn(angle)]
    if view is not None:
        flip_h, flip_v = flip_h != view.flip_h, flip_v != view.flip_v
    if transpose:
        frame = cv2.transpose(frame)
    if flip_h or flip_v:
        # In place only on the transposed copy: the camera's frame is shared
        frame = cv2.flip(frame, -1 if flip_h and flip_v else int(flip_h), dst=frame if transpose else None)
    return frame
