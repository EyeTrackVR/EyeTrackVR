# Algorithm App Implementations By: Prohurtz, qdot (Initial App Creator)
# Copyright (c) 2026 EyeTrackVR <3
# LICENSE: Summer Software Distribution License 1.0

import logging
import time

import cv2
import numpy as np
from utils.img_utils import safe_crop
from utils.misc_utils import clamp

logger = logging.getLogger(__name__)


def ellipse_model(data, y, f):
    # There is no need to make this process a function
    # The results may be slightly different from the lambda version due to calculation errors derived from float types
    return data.dot(y) + f


# @profile
def fit_rotated_ellipse_ransac(
    data: np.ndarray,
    rng: np.random.Generator,
    iter=45,
    sample_num=10,
    offset=80,  # 80.0, 10, 80
):  # before changing these values, please read up on the ransac algorithm
    # However if you want to change any value just know that higher iterations will make processing frames slower

    # The array contents do not change during the loop, so only one call is needed
    # Reference url: https://stackoverflow.com/questions/35547853/what-is-faster-python3s-len-or-numpys-shape
    len_data = len(data)

    if len_data < sample_num:
        return None

    # Type of calculation result
    ret_dtype = np.float64

    # Sorts a random number array of size (iter,len_data)
    rng_sample = rng.random((iter, len_data)).argsort()[:, :sample_num]

    # I don't think it looks beautiful. x,y,x2,y2,x*y,1,-1*x2
    datamod = np.concatenate(
        [
            data,
            data**2,
            (data[:, 0] * data[:, 1])[:, np.newaxis],
            np.ones((len_data, 1), dtype=ret_dtype),
            (-1 * data[:, 0] ** 2)[:, np.newaxis],
        ],
        axis=1,
        dtype=ret_dtype,
    )

    datamod_slim = np.array(datamod[:, :5], dtype=ret_dtype)

    datamod_rng = datamod[rng_sample]
    datamod_rng6 = datamod_rng[:, :, 6]
    datamod_rng_swap = datamod_rng[:, :, [4, 3, 0, 1, 5]]
    datamod_rng_swap_trans = datamod_rng_swap.transpose((0, 2, 1))

    # These two lines are one of the bottlenecks
    datamod_rng_5x5 = np.matmul(datamod_rng_swap_trans, datamod_rng_swap)
    datamod_rng_p5smp = np.matmul(np.linalg.inv(datamod_rng_5x5), datamod_rng_swap_trans)

    datamod_rng_p = np.matmul(datamod_rng_p5smp, datamod_rng6[:, :, np.newaxis]).reshape((-1, 5))

    # I don't think it looks beautiful
    ellipse_y_arr = np.asarray(
        [
            datamod_rng_p[:, 2],
            datamod_rng_p[:, 3],
            np.ones(len(datamod_rng_p)),
            datamod_rng_p[:, 1],
            datamod_rng_p[:, 0],
        ],
        dtype=ret_dtype,
    )

    ellipse_data_arr = ellipse_model(datamod_slim, ellipse_y_arr, np.asarray(datamod_rng_p[:, 4])).transpose((1, 0))
    ellipse_data_abs = np.abs(ellipse_data_arr)
    ellipse_data_index = np.argmax(np.sum(ellipse_data_abs < offset, axis=1), axis=0)
    effective_data_arr = ellipse_data_arr[ellipse_data_index]
    effective_sample_p_arr = datamod_rng_p[ellipse_data_index]

    return fit_rotated_ellipse(effective_data_arr, effective_sample_p_arr)


# @profile
def fit_rotated_ellipse(data, P):
    a = 1.0
    b = P[0]
    c = P[1]
    d = P[2]
    e = P[3]
    f = P[4]
    # The cost of trigonometric functions is high
    cxy = b**2 - 4 * a * c
    if not np.isfinite(cxy) or cxy >= 0:
        return None
    theta = 0.5 * np.arctan2(b, a - c, dtype=np.float64)
    theta_sin = np.sin(theta, dtype=np.float64)
    theta_cos = np.cos(theta, dtype=np.float64)
    tc2 = theta_cos**2
    ts2 = theta_sin**2
    b_tcs = b * theta_cos * theta_sin

    # Do the calculation only once
    cx = (2 * c * d - b * e) / cxy
    cy = (2 * a * e - b * d) / cxy

    cu = a * cx**2 + b * cx * cy + c * cy**2 - f
    cu_r = np.array([(a * tc2 + b_tcs + c * ts2), (a * ts2 - b_tcs + c * tc2)])
    if not cu > 1 or not np.all(cu_r > 0):  # negatives can get thrown which cause errors, just ignore them
        return None
    wh = np.sqrt(cu / cu_r)

    w, h = wh[0], wh[1]
    if not np.all(np.isfinite((cx, cy, w, h, theta))):
        return None

    return (cx, cy, w, h, theta)


def get_center_noclamp(center_xy, radius):
    center_x, center_y = center_xy
    upper_x = center_x + radius
    lower_x = center_x - radius
    upper_y = center_y + radius
    lower_y = center_y - radius

    ransac_upper_x = center_x + max(20, radius)
    ransac_lower_x = center_x - max(20, radius)
    ransac_upper_y = center_y + max(20, radius)
    ransac_lower_y = center_y - max(20, radius)
    ransac_xy_offset = (ransac_lower_x, ransac_lower_y)
    return (
        center_x,
        center_y,
        upper_x,
        lower_x,
        upper_y,
        lower_y,
        ransac_lower_x,
        ransac_lower_y,
        ransac_upper_x,
        ransac_upper_y,
        ransac_xy_offset,
    )


def RANSAC3D(self, hsrac_en):
    ranf = False
    angle = 0
    # Initialize fit outputs so a failed ellipse fit below can't raise NameError later
    cx = cy = 0
    w = h = 0
    theta = 0.0

    if hsrac_en:
        (
            center_x,
            center_y,
            upper_x,
            lower_x,
            upper_y,
            lower_y,
            ransac_lower_x,
            ransac_lower_y,
            ransac_upper_x,
            ransac_upper_y,
            ransac_xy_offset,
        ) = get_center_noclamp((self.rawx, self.rawy), self.radius)

        frame = safe_crop(
            self.current_image_gray_clean,
            int(ransac_lower_x),
            int(ransac_lower_y),
            int(ransac_upper_x),
            int(ransac_upper_y),
            1,
        )

    else:
        frame = self.current_image_gray_clean
    kernel = getattr(self, "_ransac_morph_kernel", None)
    if kernel is None:
        kernel = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (3, 3))
        self._ransac_morph_kernel = kernel

    rng = getattr(self, "_ransac_rng", None)
    if rng is None:
        rng = np.random.default_rng()
        self._ransac_rng = rng
    newFrame2 = self.current_image_gray.copy()
    # Convert the image to grayscale, and set up thresholding

    # Crop first to reduce the amount of data to process

    # frame = self.current_image_gray
    if frame is None or frame.size == 0:
        logger.warning("RANSAC frame is empty")
        self.failed = self.failed + 1  # we have failed, move onto next algo
        return self.rawx, self.rawy, 0, newFrame2, 0, 0
    else:
        frame_gray = cv2.GaussianBlur(frame, (9, 9), 10)

    # This threshold depends on hardware, IR brightness, camera position, and lensing
    min_val, max_val, min_loc, max_loc = cv2.minMaxLoc(frame_gray)

    threshold_value = min_val + self.settings.gui_thresh_add

    _, thresh = cv2.threshold(frame_gray, threshold_value, 255, cv2.THRESH_BINARY)
    try:
        opening = cv2.morphologyEx(thresh, cv2.MORPH_OPEN, kernel)
        closing = cv2.morphologyEx(opening, cv2.MORPH_CLOSE, kernel)
        th_frame = 255 - closing
    except cv2.error as e:
        logger.debug("Morphology failed, falling back to raw threshold: %s", e)
        th_frame = 255 - frame_gray

    contours, _ = cv2.findContours(th_frame, cv2.RETR_TREE, cv2.CHAIN_APPROX_NONE)
    maxcnt = None
    max_area = -1.0
    for cnt in contours:
        hull = cv2.convexHull(cnt, False)
        area = cv2.contourArea(hull)
        if area > max_area:
            max_area = area
            maxcnt = hull
    try:
        if maxcnt is None:
            raise ValueError("No contours found")
        ransac_data = fit_rotated_ellipse_ransac(maxcnt.reshape(-1, 2), rng)
        if ransac_data is None:
            raise ValueError("RANSAC fit returned no data")
        cx, cy, w, h, theta = ransac_data
        if not np.all(np.isfinite((cx, cy, w, h, theta))):
            cx = cy = 0
            w = h = 0
            theta = 0.0
            raise ValueError("RANSAC fit is not finite")
    except (ValueError, TypeError, cv2.error) as e:
        logger.debug("RANSAC ellipse fit failed: %s", e)
        ranf = True

    self.current_image_gray = frame

    # However eyes are annoyingly three dimensional
    try:
        # Get axis and angle of the ellipse, using pupil labs 2d algos
        result_2d = {}
        result_2d_final = {}
        result_2d["center"] = (cx, cy)
        result_2d["axes"] = (w, h)
        result_2d["angle"] = theta * 180.0 / np.pi
        angle = result_2d["angle"]
        result_2d_final["ellipse"] = result_2d
        result_2d_final["diameter"] = w
        result_2d_final["location"] = (cx, cy)
        result_2d_final["confidence"] = 0.99
        # pye3d needs monotonic seconds. frame_number / fps was neither and divided by zero on the first frame
        capture_ts = getattr(self, "current_capture_ts", None)
        result_2d_final["timestamp"] = capture_ts if capture_ts is not None else time.perf_counter()
        # Black magic happens here, but after this we have our reprojected pupil/eye

        result_3d = self.detector_3d.update_and_detect(result_2d_final, self.current_image_gray)

        # Now we have our pupil
        ellipse_3d = result_3d["ellipse"]
        # And our eyeball that the pupil is on the surface of
        self.last_projected_sphere = result_3d["projected_sphere"]

        # Record our pupil center
        _exm = ellipse_3d["center"][0]
        _eym = ellipse_3d["center"][1]
        _d = result_3d["diameter_3d"]

    except (KeyError, ValueError, TypeError, ZeroDivisionError, cv2.error) as e:
        logger.debug("3D pupil detection failed: %s", e)

    csy = newFrame2.shape[0]
    csx = newFrame2.shape[1]
    if hsrac_en:
        if ranf:
            cx = self.rawx
            cy = self.rawy
        else:
            cx = int(clamp(cx + ransac_lower_x, 0, csx))
            cy = int(clamp(cy + ransac_lower_y, 0, csy))

    # Only newFrame2 is shown
    try:
        cv2.ellipse(
            newFrame2,
            tuple(int(v) for v in self.last_projected_sphere["center"]),
            tuple(int(v) for v in self.last_projected_sphere["axes"]),
            self.last_projected_sphere["angle"],
            0,
            360,  # start/end angle for drawing
            (0, 255, 0),  # color (BGR): red
        )
    except (KeyError, TypeError, ValueError, NameError, cv2.error) as e:
        logger.debug("Sphere/ellipse overlay draw failed: %s", e)

    self.current_image_gray = newFrame2
    y, x = self.current_image_gray.shape
    thresh = cv2.resize(thresh, (x, y))
    if ranf and not hsrac_en:
        # No fit and no AHSF estimate to fall back on: (0, 0) would become a corner gaze
        self.failed = self.failed + 1
        return self.rawx, self.rawy, angle, thresh, w, h
    self.failed = 0  # we have succeded, continue with this
    return cx, cy, angle, thresh, w, h
