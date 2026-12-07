"""
------------------------------------------------------------------------------------------------------

                                               ,@@@@@@
                                            @@@@@@@@@@@            @@@
                                          @@@@@@@@@@@@      @@@@@@@@@@@
                                        @@@@@@@@@@@@@   @@@@@@@@@@@@@@
                                      @@@@@@@/         ,@@@@@@@@@@@@@
                                         /@@@@@@@@@@@@@@@  @@@@@@@@
                                    @@@@@@@@@@@@@@@@@@@@@@@@ @@@@@
                                @@@@@@@@                @@@@@
                              ,@@@                        @@@@&
                                             @@@@@@.       @@@@
                                   @@@     @@@@@@@@@/      @@@@@
                                   ,@@@.     @@@@@@((@     @@@@(
                                   //@@@        ,,  @@@@  @@@@@
                                   @@@(                @@@@@@@
                                   @@@  @          @@@@@@@@#
                                       @@@@@@@@@@@@@@@@@
                                      @@@@@@@@@@@@@(

Haar Surround Feature: Summer, PallasNeko (Optimization)
Algorithm App Implementations and tweaks By: Prohurtz

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Summer Software Distribution License 1.0
------------------------------------------------------------------------------------------------------
"""

import logging
from functools import lru_cache

import cv2
import numpy as np
from utils.img_utils import safe_crop

logger = logging.getLogger(__name__)


# from line_profiler_pycharm import profile


calc_print_enable = False
save_video = False
skip_autoradius = False
skip_blink_detect = False

# cache param
lru_maxsize_vvs = 16
lru_maxsize_s = 128
# CV param
default_radius = 20
auto_radius_range = (default_radius - 18, default_radius + 15)  # (10,30)
auto_radius_step = 1
blink_init_frames = 60 * 3  # 60fps*3sec,Number of blink statistical frames
# step==(x,y)
default_step = (
    5,
    5,
)  # bigger the steps,lower the processing time! ofc acc also takes an impact


class CvParameters:
    # It may be a little slower because a dict named "self" is read for each function call.
    def __init__(self, radius, step):
        # self.prev_radius=radius
        self._radius = radius
        self.pad = 2 * radius
        # self.prev_step=step
        self._step = step
        self._hsf = HaarSurroundFeature(radius)

    def get_rpsh(self):
        return self._radius, self.pad, self._step, self._hsf
        # Essentially, the following would be preferable, but it would take twice as long to call.
        # return self.radius, self.pad, self.step, self.hsf

    @property
    def radius(self):
        return self._radius

    @radius.setter
    def radius(self, now_radius):
        # self.prev_radius=self._radius
        self._radius = now_radius
        self.pad = 2 * now_radius
        self.hsf = now_radius

    @property
    def step(self):
        return self._step

    @step.setter
    def step(self, now_step):
        # self.prev_step=self.step
        self._step = now_step

    @property
    def hsf(self):
        return self._hsf

    @hsf.setter
    def hsf(self, now_radius):
        self._hsf = HaarSurroundFeature(now_radius)


class HaarSurroundFeature:
    def __init__(self, r_inner, r_outer=None, val=None):
        if r_outer is None:
            r_outer = r_inner * 3
        # print(r_outer)
        r_inner2 = r_inner * r_inner
        count_inner = r_inner2
        count_outer = r_outer * r_outer - r_inner2

        if val is None:
            val_inner = 1.0 / r_inner2
            val_outer = -val_inner * count_inner / count_outer

        else:
            val_inner = val[0]
            val_outer = val[1]

        self.val_in = float(val_inner)  # np.array(val_inner, dtype=np.float64)
        self.val_out = float(val_outer)  # np.array(val_outer, dtype=np.float64)
        self.r_in = r_inner
        self.r_out = r_outer


@lru_cache(maxsize=lru_maxsize_vvs)
def _get_frameint_index_data(frame_shape, pad, x_step, y_step, r_in, r_out):
    # Only immutable geometry lives in this process-wide cache. The scratch
    # buffers built from it (get_frameint_empty_array) used to be cached here
    # too, which handed the SAME arrays to both eye threads whenever their ROIs
    # matched in size; cv2 releases the GIL, so one eye's pupil was regularly
    # computed from the other eye's image.
    row = frame_shape[0] + (pad * 2)
    col = frame_shape[1] + (pad * 2)

    y_steps_arr = np.arange(pad, row - pad, y_step, dtype=np.int16)
    x_steps_arr = np.arange(pad, col - pad, x_step, dtype=np.int16)
    len_sx, len_sy = len(x_steps_arr), len(y_steps_arr)
    y_end = pad + (y_step * (len_sy - 1))
    x_end = pad + (x_step * (len_sx - 1))

    y_rin_m = slice(pad - r_in, y_end - r_in + 1, y_step)
    y_rin_p = slice(pad + r_in, y_end + r_in + 1, y_step)
    x_rin_m = slice(pad - r_in, x_end - r_in + 1, x_step)
    x_rin_p = slice(pad + r_in, x_end + r_in + 1, x_step)

    y_ro_m = np.maximum(y_steps_arr - r_out, 0)  # [:,np.newaxis]
    x_ro_m = np.maximum(x_steps_arr - r_out, 0)  # [np.newaxis,:]
    y_ro_p = np.minimum(row, y_steps_arr + r_out)  # [:,np.newaxis]
    x_ro_p = np.minimum(col, x_steps_arr + r_out)  # [np.newaxis,:]
    for arr in (y_ro_m, x_ro_m, y_ro_p, x_ro_p):
        arr.flags.writeable = False

    return (
        row,
        col,
        (len_sy, len_sx),
        (y_rin_m, y_rin_p, x_rin_m, x_rin_p),
        (y_ro_m, x_ro_m, y_ro_p, x_ro_p),
    )


def get_frameint_empty_array(frame_shape, pad, x_step, y_step, r_in, r_out):
    """Allocate a fresh set of scratch buffers. Not cached: callers keep their
    own (per HSF instance, see HSF_cls._get_buffers) so threads never share."""
    frame_int_dtype = np.intc
    (
        row,
        col,
        len_syx,
        (y_rin_m, y_rin_p, x_rin_m, x_rin_p),
        (y_ro_m, x_ro_m, y_ro_p, x_ro_p),
    ) = _get_frameint_index_data(frame_shape, pad, x_step, y_step, r_in, r_out)
    len_sy = len_syx[0]

    frame_pad = np.empty((row, col), dtype=np.uint8)
    frame_int = np.empty((row + 1, col + 1), dtype=frame_int_dtype)

    in_p00 = frame_int[y_rin_m, x_rin_m]
    in_p11 = frame_int[y_rin_p, x_rin_p]
    in_p01 = frame_int[y_rin_m, x_rin_p]
    in_p10 = frame_int[y_rin_p, x_rin_m]

    inner_sum = np.empty(len_syx, dtype=frame_int_dtype)
    outer_sum = np.empty(len_syx, dtype=frame_int_dtype)

    out_p_temp = np.empty((len_sy, col + 1), dtype=frame_int_dtype)
    out_p00 = np.empty(len_syx, dtype=frame_int_dtype)
    out_p11 = np.empty(len_syx, dtype=frame_int_dtype)
    out_p01 = np.empty(len_syx, dtype=frame_int_dtype)
    out_p10 = np.empty(len_syx, dtype=frame_int_dtype)
    response_list = np.empty(len_syx, dtype=np.float64)  # or np.int32
    frame_conv = np.zeros(shape=(row - 2 * pad, col - 2 * pad), dtype=np.uint8)  # or np.float64
    frame_conv_stride = frame_conv[::y_step, ::x_step]

    return (
        frame_pad,
        frame_int,
        inner_sum,
        in_p00,
        in_p11,
        in_p01,
        in_p10,
        y_ro_m,
        x_ro_m,
        y_ro_p,
        x_ro_p,
        outer_sum,
        out_p_temp,
        out_p00,
        out_p11,
        out_p01,
        out_p10,
        response_list,
        frame_conv,
        frame_conv_stride,
    )


def conv_int(
    frame_int,
    kernel,
    inner_sum,
    in_p00,
    in_p11,
    in_p01,
    in_p10,
    y_ro_m,
    x_ro_m,
    y_ro_p,
    x_ro_p,
    outer_sum,
    out_p_temp,
    out_p00,
    out_p11,
    out_p01,
    out_p10,
    response_list,
    frame_conv_stride,
):
    # inner_sum[:, :] = in_p00 + in_p11 - in_p01 - in_p10
    cv2.add(in_p00, in_p11, dst=inner_sum)
    cv2.subtract(inner_sum, in_p01, dst=inner_sum)
    cv2.subtract(inner_sum, in_p10, dst=inner_sum)

    # p00 calc
    frame_int.take(y_ro_m, axis=0, mode="clip", out=out_p_temp)
    out_p_temp.take(x_ro_m, axis=1, mode="clip", out=out_p00)
    # p01 calc
    out_p_temp.take(x_ro_p, axis=1, mode="clip", out=out_p01)
    # p11 calc
    frame_int.take(y_ro_p, axis=0, mode="clip", out=out_p_temp)
    out_p_temp.take(x_ro_p, axis=1, mode="clip", out=out_p11)
    # p10 calc
    out_p_temp.take(x_ro_m, axis=1, mode="clip", out=out_p10)

    # outer_sum[:, :] = out_p00 + out_p11 - out_p01 - out_p10 - inner_sum
    cv2.add(out_p00, out_p11, dst=outer_sum)
    cv2.subtract(outer_sum, out_p01, dst=outer_sum)
    cv2.subtract(outer_sum, out_p10, dst=outer_sum)
    cv2.subtract(outer_sum, inner_sum, dst=outer_sum)
    # cv2.transform(np.asarray([p00, p11, -p01, -p10, -inner_sum]).transpose((1, 2, 0)), np.ones((1, 5)),
    #               dst=outer_sum)  # https://answers.opencv.org/question/3120/how-to-sum-a-3-channel-matrix-to-a-one-channel-matrix/

    # np.multiply(kernel.val_in, inner_sum, dtype=np.float64, out=response_list)
    # response_list += kernel.val_out * outer_sum
    cv2.addWeighted(
        inner_sum,
        kernel.val_in,
        outer_sum,  # or p00 + p11 - p01 - p10 - inner_sum
        kernel.val_out,
        0.0,
        dtype=cv2.CV_64F,  # or cv2.CV_32S
        dst=response_list,
    )

    min_response, _, min_loc, _ = cv2.minMaxLoc(response_list)

    frame_conv_stride[:, :] = response_list
    # or
    # frame_conv_stride[:, :] = response_list.astype(np.uint8)

    return min_response, min_loc


@lru_cache(maxsize=lru_maxsize_s)
def get_hsf_center(padding, x_step, y_step, min_loc):  # min_x,min_y):
    return (
        padding + (x_step * min_loc[0]) - padding,
        padding + (y_step * min_loc[1]) - padding,
    )


class AutoRadiusCalc(object):
    def __init__(self):
        self.response_list = []
        self.radius_cand_list = []
        self.adj_comp_flag = False

        self.radius_middle_index = None

        self.left_item = None
        self.right_item = None
        self.left_index = None
        self.right_index = None

    def get_radius(self):
        prev_res_len = len(self.response_list)
        # adjustment of radius
        if prev_res_len == 1:
            # len==1==response_list==[default_radius]
            self.adj_comp_flag = False
            return auto_radius_range[0]
        elif prev_res_len == 2:
            # len==2==response_list==[default_radius, auto_radius_range[0]]
            self.adj_comp_flag = False
            return auto_radius_range[1]
        elif prev_res_len == 3:
            # len==3==response_list==[default_radius,auto_radius_range[0],auto_radius_range[1]]
            if self.response_list[1][1] < self.response_list[2][1]:
                self.left_item = self.response_list[1]
                self.right_item = self.response_list[0]
            else:
                self.left_item = self.response_list[0]
                self.right_item = self.response_list[2]
            self.radius_cand_list = [
                i
                for i in range(
                    self.left_item[0],
                    self.right_item[0] + auto_radius_step,
                    auto_radius_step,
                )
            ]
            self.left_index = 0
            self.right_index = len(self.radius_cand_list) - 1
            self.radius_middle_index = (self.left_index + self.right_index) // 2
            self.adj_comp_flag = False
            return self.radius_cand_list[self.radius_middle_index]
        else:
            if self.left_index <= self.right_index and self.left_index != self.radius_middle_index:
                if (self.left_item[1] + self.response_list[-1][1]) < (self.right_item[1] + self.response_list[-1][1]):
                    self.right_item = self.response_list[-1]
                    self.right_index = self.radius_middle_index - 1
                    self.radius_middle_index = (self.left_index + self.right_index) // 2
                    self.adj_comp_flag = False
                    return self.radius_cand_list[self.radius_middle_index]
                if (self.left_item[1] + self.response_list[-1][1]) > (self.right_item[1] + self.response_list[-1][1]):
                    self.left_item = self.response_list[-1]
                    self.left_index = self.radius_middle_index + 1
                    self.radius_middle_index = (self.left_index + self.right_index) // 2
                    self.adj_comp_flag = False
                    return self.radius_cand_list[self.radius_middle_index]
            self.adj_comp_flag = True
            return self.radius_cand_list[self.radius_middle_index]

    def add_response(self, radius, response):
        self.response_list.append((radius, response))
        return None


class BlinkDetector(object):
    def __init__(self):
        self.response_list = []
        self.response_max = None
        self.enable_detect_flg = False
        self.quartile_1 = None

    def calc_thresh(self):
        # Calculate response_max by computing interquartile range, IQR
        # self.response_listo = np.array(self.response_listo)
        # 25%,75%
        # This value may need to be adjusted depending on the environment.
        # quartile_1, quartile_3 = np.percentile(self.response_listo, [25, 75])
        # iqr = quartile_3 - quartile_1
        # self.response_maxo = quartile_3 + (iqr * 1.5)

        # quartile_1, quartile_3 = np.percentile(self.response_list, [25, 75])
        # or
        quartile_1, quartile_3 = np.percentile(np.array(self.response_list), [25, 75])
        self.quartile_1 = quartile_1
        iqr = quartile_3 - quartile_1
        # response_min = quartile_1 - (iqr * 1.5)

        self.response_max = float(quartile_3 + (iqr * 1.5))
        # or
        # self.response_max = quartile_3 + (iqr * 1.5)

        self.enable_detect_flg = True
        return None

    def detect(self, now_response):
        return now_response > self.response_max

    def add_response(self, response):
        self.response_list.append(response)
        return None

    def response_len(self):
        return len(self.response_list)


class HSF_cls(object):
    def __init__(self, skip_autoradius_flg=None, radius=None):
        self.rng = np.random.default_rng()
        self.skip_autoradius = skip_autoradius if skip_autoradius_flg is None else bool(skip_autoradius_flg)
        start_radius = radius if self.skip_autoradius and radius is not None else default_radius
        self.cvparam = CvParameters(start_radius, default_step)

        self.cv_modeo = ["first_frame", "radius_adjust", "blink_adjust", "normal"]
        self.now_modeo = self.cv_modeo[0]

        self.auto_radius_calc = AutoRadiusCalc()
        self.blink_detector = BlinkDetector()

        # Scratch buffers for the integral-image convolution, owned by this
        # instance (one per eye thread) and rebuilt only when the geometry
        # changes. Small dict because radius_adjust cycles through radii.
        self._buffers: dict = {}

    def _get_buffers(self, frame_shape, pad, x_step, y_step, r_in, r_out):
        key = (frame_shape, pad, x_step, y_step, r_in, r_out)
        bufs = self._buffers.get(key)
        if bufs is None:
            if len(self._buffers) >= lru_maxsize_vvs:
                self._buffers.clear()
            bufs = get_frameint_empty_array(*key)
            self._buffers[key] = bufs
        return bufs

    cct = 300
    ransac_lower_x = 100
    ransac_lower_y = 100
    cx = 0
    cy = 0

    def single_run(self):
        # Temporary implementation to run

        ## default_radius = 14

        # cropbox=[] # debug code

        frame = self.current_image_gray
        if self.now_modeo == self.cv_modeo[1]:
            # adjustment of radius

            # debug print
            # if calc_print_enable:
            #     temp_radius = self.auto_radius_calc.get_radius()
            #     print('Now radius:', temp_radius)
            #     self.cvparam.radius = temp_radius

            self.cvparam.radius = self.auto_radius_calc.get_radius()
            if self.auto_radius_calc.adj_comp_flag:
                self.now_modeo = self.cv_modeo[2] if not skip_blink_detect else self.cv_modeo[3]

        radius, pad, step, hsf = self.cvparam.get_rpsh()

        gray_frame = frame

        # Calculate the integral image of the frame
        (
            frame_pad,
            frame_int,
            inner_sum,
            in_p00,
            in_p11,
            in_p01,
            in_p10,
            y_ro_m,
            x_ro_m,
            y_ro_p,
            x_ro_p,
            outer_sum,
            out_p_temp,
            out_p00,
            out_p11,
            out_p01,
            out_p10,
            response_list,
            frame_conv,
            frame_conv_stride,
        ) = self._get_buffers(gray_frame.shape, pad, step[0], step[1], hsf.r_in, hsf.r_out)
        # BORDER_CONSTANT is faster than BORDER_REPLICATE There seems to be almost no negative impact when BORDER_CONSTANT is used.
        cv2.copyMakeBorder(gray_frame, pad, pad, pad, pad, cv2.BORDER_CONSTANT, dst=frame_pad)
        cv2.integral(frame_pad, sum=frame_int, sdepth=cv2.CV_32S)

        # Convolve the feature with the integral image
        response, hsf_min_loc = conv_int(
            frame_int,
            hsf,
            inner_sum,
            in_p00,
            in_p11,
            in_p01,
            in_p10,
            y_ro_m,
            x_ro_m,
            y_ro_p,
            x_ro_p,
            outer_sum,
            out_p_temp,
            out_p00,
            out_p11,
            out_p01,
            out_p10,
            response_list,
            frame_conv_stride,
        )
        center_xy = get_hsf_center(pad, step[0], step[1], hsf_min_loc)

        # Define the center point and radius
        center_x, center_y = center_xy
        upper_x = center_x + radius
        lower_x = center_x - radius
        upper_y = center_y + radius
        lower_y = center_y - radius

        # Crop the image using the calculated bounds

        cropped_image = safe_crop(gray_frame, lower_x, lower_y, upper_x, upper_y)

        # cropbox = [clamp(val, 0, gray_frame.shape[i]) for i, val in
        #            zip([1, 0, 1, 0], [lower_x, lower_y, upper_x, upper_y])]  # debug code

        if self.now_modeo == self.cv_modeo[0] or self.now_modeo == self.cv_modeo[1]:
            # If mode is first_frame or radius_adjust, record current radius and response
            self.auto_radius_calc.add_response(radius, response)
        elif self.now_modeo == self.cv_modeo[2]:
            # Statistics for blink detection
            if self.blink_detector.response_len() < blink_init_frames:
                self.blink_detector.add_response(cv2.mean(cropped_image)[0])
            else:
                self.blink_detector.calc_thresh()
                self.now_modeo = self.cv_modeo[3]
        else:
            if 0 in cropped_image.shape:
                # If shape contains 0, it is not detected well.
                logger.debug(
                    "HSF cropped_image has zero dimension (shape=%s); skipping detection.",
                    cropped_image.shape,
                )
            else:
                cv2.circle(frame, (center_x, center_y), 6, (0, 0, 255), -1)
                cv2.circle(frame, (center_x, center_y), 3, (255, 0, 0), -1)

        # If you want to update response_max. it may be more cost-effective to rewrite response_list in the following way
        # https://stackoverflow.com/questions/42771110/fastest-way-to-left-cycle-a-numpy-array-like-pop-push-for-a-queue

        # if calc_print_enable:
        # the lower the response the better the likelyhood of there being a pupil. you can adujst the radius and steps accordingly
        #    print('Kernel response:', response)
        #   print('Pixel position:', center_xy)

        if self.now_modeo == self.cv_modeo[0]:
            # Moving from first_frame to the next mode
            if self.skip_autoradius and skip_blink_detect:
                self.now_modeo = self.cv_modeo[3]
            elif self.skip_autoradius:
                self.now_modeo = self.cv_modeo[2]
            else:
                self.now_modeo = self.cv_modeo[1]

        # debug code
        # return center_x,center_y,cropbox,frame
        return center_x, center_y, frame, radius


class External_Run_HSF(object):
    def __init__(self, skip_autoradius_flg=False, radius=20):
        self.algo = HSF_cls(skip_autoradius_flg, radius)

    def run(self, current_image_gray):
        self.algo.current_image_gray = current_image_gray
        # debug code
        # center_x, center_y,cropbox, frame = self.algo.single_run()
        # return center_x, center_y,cropbox, frame
        center_x, center_y, frame, radius = self.algo.single_run()
        return center_x, center_y, frame, radius
