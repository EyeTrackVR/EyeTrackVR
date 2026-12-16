import logging

import cv2
import numpy as np

from utils.next_view import crop_frame

logger = logging.getLogger(__name__)


def safe_crop(img, x, y, x2, y2, keepsize=False):
    try:
        # The order of the arguments can be reconsidered.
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


# Pillow's Tk bridge (PIL._tkinter_finder + the PyImagingPhoto Tcl command) is a
# separate native piece that can be absent even though `from PIL import ImageTk`
# imports fine: frozen Linux builds miss it unless it is a declared hidden
# import, and some distro Pillow packages are built without it. Every call then
# raises out of the Tk callback and the whole render tick dies, so no preview is
# ever drawn. Latch the first failure and use Tk's own PPM decoder from then on.
_imagetk_failed = False


def tk_photo_from_rgb(rgb, master, previous=None):
    """RGB uint8 [H, W, 3] -> a Tk image for `master`, or None.

    Prefers PIL.ImageTk and falls back to a raw PPM handed to tkinter's own
    PhotoImage, which needs no Pillow Tk support. Bytes reach Tcl as a byte
    array, so the binary pixel data survives intact."""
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


# A camera's rotation_angle is counter-clockwise (cv2.getRotationMatrix2D).
_QUARTER_TURNS = {90: cv2.ROTATE_90_COUNTERCLOCKWISE, 180: cv2.ROTATE_180, 270: cv2.ROTATE_90_CLOCKWISE}


def quarter_turn(angle) -> int:
    """A camera's rotation_angle as the nearest of 0, 90, 180 and 270."""
    try:
        return (round(float(angle) / 90.0) * 90) % 360
    except (TypeError, ValueError, OverflowError):
        return 0


def eye_frame(frame, setup_mode: str, left: bool, angle, view=None):
    """This eye's camera picture as NEXT sees it: its half of a Bigscreen frame
    (one camera, both eyes side by side), turned upright by the camera's
    rotation in quarter turns. No ROI: NEXT gets the whole picture, unless the
    optional crop or flips are on (``view``, see utils.next_view)."""
    if setup_mode == "bigscreen":
        mid = frame.shape[1] // 2
        frame = frame[:, :mid] if left else frame[:, mid:]
    if view is not None:
        frame = crop_frame(frame, view.crop)
    turn = _QUARTER_TURNS.get(quarter_turn(angle))
    if turn is not None:
        frame = cv2.rotate(frame, turn)
    if view is not None and (view.flip_h or view.flip_v):
        frame = cv2.flip(frame, -1 if view.flip_h and view.flip_v else int(view.flip_h))
    return frame
