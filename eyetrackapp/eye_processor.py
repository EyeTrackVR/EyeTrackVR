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

Algorithm App Implementations By: Prohurtz, qdot (GUI, Initial Implementations), PallasNeko (Optimizations), Summer (Algorithim Engineer)

Additional Contributors: [Assassin], Summer404NotFound, lorow, ZanzyTHEbar

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
------------------------------------------------------------------------------------------------------
"""

import logging
import sys
import os
import threading
import time
from collections import deque
from config import (
    EyeTrackCameraConfig,
    EyeTrackConfig,
    EyeTrackSettingsConfig,
)
from pye3d.camera import CameraModel
from pye3d.detector_3d import Detector3D, DetectorMode
import queue

import cv2
import numpy as np

from next_processing import NextProcessingMixin, leap_lid_thresholds_for_eye, remap_leap_lid_openness
from osc_calibrate_filter import cal
from next_smartcal import (
    next_smartcal_transform_is_sane,
)
from daddy import External_Run_DADDY
from leap import External_Run_LEAP
from next_model import External_Run_NEXT, variant_from_settings
from next_stereo_model import get_stereo_coordinator
from quest_link import is_quest_source
from frame_eye import models_paused_for_recording
from haar_surround_feature import External_Run_HSF
from ransac import RANSAC3D
from blink import BLINK
from utils.img_utils import circle_crop
from eye import EyeId, EyeInfo, EyeInfoOrigin
from intensity_based_openness import IntensityBasedOpeness
from ellipse_based_pupil_dilation import EllipseBasedPupilDilation
from one_euro_filter import OneEuroFilter
from osc.osc_message import OSCMessageType, OSCMessage
from utils.calibration_elipse import CalibrationEllipse
from utils.runtime_state import set_value as _set_runtime_value


os.environ["OMP_NUM_THREADS"] = "1"
sys.path.append(".")

logger = logging.getLogger(__name__)

# Stand-in gray image for NEXT-only frames (see EyeProcessor.run). Read-only so
# no eye thread can draw into the instance both share.
_NEXT_GRAY_PLACEHOLDER = np.zeros((1, 1), dtype=np.uint8)
_NEXT_GRAY_PLACEHOLDER.setflags(write=False)


class EyeProcessor(NextProcessingMixin):
    def __init__(
        self,
        config: "EyeTrackCameraConfig",
        settings: "EyeTrackSettingsConfig",
        baseconfig: "EyeTrackConfig",
        cancellation_event: "threading.Event",
        capture_event: "threading.Event",
        capture_queue_incoming: "queue.Queue(maxsize=2)",
        image_queue_outgoing: "queue.Queue(maxsize=2)",
        eye_id,
        osc_queue: queue.Queue,
    ):
        self.config = config
        self.settings = settings
        self.eye_id = eye_id
        # Cross-thread communication management
        self.capture_queue_incoming = capture_queue_incoming
        self.image_queue_outgoing = image_queue_outgoing
        self.cancellation_event = cancellation_event
        self.capture_event = capture_event
        # When True, camera feeds roi_queue only; GUI paces capture_event, do not signal from this thread.
        self.suppress_auto_capture_signal = False
        self.eye_id = eye_id
        self.baseconfig = baseconfig
        self.osc_queue = osc_queue

        # Cross-algorithm state
        self.last_projected_sphere = None
        self.circle_crop_center_x = 20
        self.circle_crop_center_y = 20
        self.circle_crop_radius = 40

        # Image state
        self.previous_image = None
        self.current_image = None
        self.current_image_gray = None
        self.current_frame_number = None
        self.current_fps = None
        self.current_capture_ts: float | None = None
        # Tracking-output metrics. Both are time-windowed (last N seconds) so
        # the readout is stable and matches what the eye can perceive, not a
        # noisy single-frame number. output_fps = iterations / window; latency
        # = mean of per-frame (tracking_done_ts - capture_push_ts).
        self._metrics_window_s: float = 3.0
        self._tracking_tick_times: deque = deque()
        # Each entry: (sample_time, latency_ms_for_that_frame).
        self._tracking_latency_samples: deque = deque()
        self.output_fps: float = 0.0
        self.output_latency_ms: float = 0.0
        self.threshold_image = None
        self.thresh = None
        # Calibration Values
        # Keep large in order to recenter correctly
        self.calibration_start_time = None
        self.calibration_3d_frame_counter = None
        self.should_print_calibration_warning = True
        self.grab_3d_point = False
        self.xmax = -69420
        self.xmin = 69420
        self.ymax = -69420
        self.ymin = 69420
        # Time-based warmup gates (previously frame counters tuned for a 50 fps
        # source). Frame-counter versions silently broke on high-fps cameras
        # (e.g. 120 fps cut the warmup in half) and low-fps files.
        self._circle_crop_warmup_s = 4.0  # was circle_crop_delay_frames = 200 @ 50 fps
        self._circle_crop_ready_at = time.perf_counter() + self._circle_crop_warmup_s
        self._recenter_delay_s = 0.2  # was recenter_delay_frames = 10 @ 50 fps
        self._recenter_armed_at = None  # perf_counter when recenter was requested
        # NEXT-model recenter: a fixed, in-memory gaze offset applied to the raw
        # NEXT output so the recenter button can zero it without calibration and
        # without persisting anything to disk.
        self._next_recenter_offset_x = 0.0
        self._next_recenter_offset_y = 0.0
        self._next_recenter_armed_at = None  # perf_counter when NEXT recenter was requested
        # NEXT Smart Calibration state.
        #   _next_smartcal_trace: every frame of a Smart Calib or range check
        #     run as (monotonic time, raw_gaze_x, raw_gaze_y, raw_lid,
        #     raw_brow), or None when none runs (see gaze_capture).
        #   _next_smartcal_samples: {dot -> [(raw_gaze_x, raw_gaze_y, raw_lid,
        #     raw_brow), ...]}, the frames that captured each dot. Gaze is
        #     medianed per dot; lid/brow are pooled across all dots (the face
        #     is neutral for the whole sequence).
        #   _next_smartcal_unrested: the dots of the last run captured from
        #     a gaze that did not rest on them (next_smartcal.unrested_dots).
        #   _next_smartcal_lid_neutral / _brow_neutral: the captured resting
        #     readings those two channels are re-anchored against, or None.
        #   _next_smartcal_w / _b: the fitted gaze transform (loaded from
        #     config) applied to the raw model gaze each frame, or None.
        #   _next_smartcal_warp: the space that fit lives in ("angle" = true
        #     gaze angle, what Smart Calib fits now; None / "atanh" = legacy
        #     affines onto output gaze from older builds). See next_smartcal.
        self._next_smartcal_samples = {}
        self._next_smartcal_unrested = []
        self._next_smartcal_trace = None
        self._next_smartcal_w = (
            list(self.config.next_smartcal_w) if getattr(self.config, "next_smartcal_w", None) is not None else None
        )
        self._next_smartcal_b = (
            list(self.config.next_smartcal_b) if getattr(self.config, "next_smartcal_b", None) is not None else None
        )
        self._next_smartcal_warp = getattr(self.config, "next_smartcal_warp", None)
        # Which kind of model gaze the fit was made on (None = overlay positions).
        self._next_smartcal_gaze_space = getattr(self.config, "next_smartcal_gaze_space", None)
        self._next_smartcal_lid_neutral = getattr(self.config, "next_smartcal_lid_neutral", None)
        self._next_smartcal_brow_neutral = getattr(self.config, "next_smartcal_brow_neutral", None)
        # Validate transforms persisted by older builds (which saved fits with
        # no sanity checks): a degenerate transform pins the clipped gaze output
        # to the corners, which reads as "tracking completely broken". Ignore
        # and clear such transforms instead of applying them.
        if self._next_smartcal_w is not None and not next_smartcal_transform_is_sane(
            self._next_smartcal_w, self._next_smartcal_b, self._next_smartcal_warp
        ):
            logger.warning(
                "NEXT smart cal (eye %s): stored transform W=%s B=%s warp=%s is "
                "degenerate - ignoring it. Re-run NEXT Smart Calib to fit a new one.",
                self.eye_id,
                self._next_smartcal_w,
                self._next_smartcal_b,
                self._next_smartcal_warp,
            )
            self._next_smartcal_w = None
            self._next_smartcal_b = None
            self._next_smartcal_warp = None
            self.config.next_smartcal_w = None
            self.config.next_smartcal_b = None
            self.config.next_smartcal_warp = None
        self.previous_rotation = self.config.rotation_angle
        self.camera_model = None
        self.detector_3d = None
        self.hsf_runner = None
        self.daddy_runner = None
        self.leap_runner = None
        self.next_runner = None
        # None until the first NEXT frame picks mono or stereo; only used to
        # log the transitions.
        self._next_stereo_engaged: bool | None = None
        self.current_raw_frame: np.ndarray | None = None
        self.next_eyebrow: float = float("nan")
        self.next_pupil: float | None = None
        self.ibo = IntensityBasedOpeness(self.eye_id)
        self.ebpd = EllipseBasedPupilDilation(self.eye_id)
        self.roi_include_set = {"rotation_angle", "roi_window_x", "roi_window_y"}
        self.failed = 0
        self._last_tracking_pull_mono: float = 0.0
        self.out_y = 0.0
        self.out_x = 0.0
        # Calibrated but unfiltered gaze for foveated rendering (EyeInfo.dfr_x);
        # None until a tracker has produced one.
        self.dfr_x: float | None = None
        self.dfr_y: float | None = None
        self.rawx = 0.0
        self.rawy = 0.0
        self.eyeopen = 0.9
        self.max_ints = []
        self.max_int = 0
        # Sentinel for "no minimum seen yet"; previously a magic 4e12 literal.
        self.min_int = float("inf")
        self.frames = 0
        # Preview output is for the GUI only; throttle to 60 Hz so trackers
        # running >60 fps don't waste cycles on cv2.resize / concatenate /
        # queue churn that the user can never see.
        self._preview_min_interval_s = 1.0 / 60.0
        self._preview_last_emit_ts = 0.0
        self.blinkvalue = False
        self.radius = 10
        self.past_blink = 0.7
        self.prev_x = None
        self.prev_y = 0.1
        self.prev_x_list = []
        self.prev_y_list = []
        self.blink_list = []
        self.ran_blink_check_for_file = True
        self.bd_blink = False
        self.current_algo = EyeInfoOrigin.HSRAC
        self.current_algorithm = EyeInfoOrigin.HSRAC
        self.pupil_width = 0.0
        self.pupil_height = 0.0
        self.avg_velocity = 0.0
        self.angle = 621
        self.ahsf_runner = None
        self.cal = CalibrationEllipse()
        self.squeeze = 0.0
        # Built on first use: AHSF pulls in numba (~0.5 s, ~36 MB) at import.
        self.ahsf_detector = None

        try:
            min_cutoff = float(self.settings.gui_min_cutoff)  # 0.0004
            beta = float(self.settings.gui_speed_coefficient)  # 0.9
        except (TypeError, ValueError):
            logger.warning("OneEuroFilter values must be a legal number.")
            min_cutoff = 0.0004
            beta = 0.9
        noisy_point = np.array([1, 1])
        self.one_euro_filter = OneEuroFilter(noisy_point, min_cutoff=min_cutoff, beta=beta)
        self._crop_geom_cache_key = None
        self._crop_matrix = None
        self._crop_fits_in_bounds = None
        # Built in run(); pre-set so ALGOSELECT can run safely before then.
        self._algorithm_slots: list = [None] * 8

    def _needs_gray_clean_copy(self) -> bool:
        s = self.settings
        if s.gui_BLINK or s.gui_LEAP or s.gui_LEAP_lid:
            return True
        if s.gui_HSRAC or s.gui_AHRAC or s.gui_RANSAC3D:
            return True
        return False

    def _classical_tracker_selected(self) -> bool:
        """Any tracker that reads the gray working images. The GUI selects one
        tracker, but a hand-edited config can enable several."""
        s = self.settings
        return bool(
            s.gui_AHRAC or s.gui_AHSF or s.gui_HSF or s.gui_HSRAC or s.gui_DADDY or s.gui_LEAP or s.gui_RANSAC3D
        )

    def _record_tracking_metrics(self):
        now = time.perf_counter()
        cutoff = now - self._metrics_window_s

        self._tracking_tick_times.append(now)
        while self._tracking_tick_times and self._tracking_tick_times[0] < cutoff:
            self._tracking_tick_times.popleft()
        if len(self._tracking_tick_times) >= 2:
            span = self._tracking_tick_times[-1] - self._tracking_tick_times[0]
            if span > 0:
                self.output_fps = (len(self._tracking_tick_times) - 1) / span

        if self.current_capture_ts is not None:
            latency_ms = (now - self.current_capture_ts) * 1000.0
            # Guard against absurd values from clock anomalies / first frame
            # after a long stall; keep them out of the moving average so the
            # readout isn't anchored to an outlier for the rest of the window.
            if 0.0 <= latency_ms < 10_000.0:
                self._tracking_latency_samples.append((now, latency_ms))
            while self._tracking_latency_samples and self._tracking_latency_samples[0][0] < cutoff:
                self._tracking_latency_samples.popleft()
            if self._tracking_latency_samples:
                self.output_latency_ms = sum(s[1] for s in self._tracking_latency_samples) / len(
                    self._tracking_latency_samples
                )

    def output_images_and_update(self, threshold_image, output_information: EyeInfo):
        if self.image_queue_outgoing.qsize() > 0:
            return

        # Throttle preview emit to ~60 Hz independent of tracking rate. Two
        # cv2.resize calls + concatenate + queue put on a 120 fps tracker
        # was costing measurable time for a UI that can't render that fast.
        now = time.perf_counter()
        if now - self._preview_last_emit_ts < self._preview_min_interval_s:
            self.previous_image = self.current_image
            self.previous_rotation = self.config.rotation_angle
            return
        self._preview_last_emit_ts = now

        preview_image = self.current_image_gray
        if self._next_active and self.current_raw_frame is not None:
            # NEXT bypasses the classical ROI but honours the camera rotation
            # (eye_frame). Show its visualizer that same input instead of the
            # cropped working image of the classical algorithms. The saved ROI is
            # left alone: selecting a non-NEXT tracker again restores its view.
            preview_frame = self._next_preview_frame()
            preview_image = cv2.resize(
                cv2.cvtColor(preview_frame, cv2.COLOR_BGR2GRAY), (150, 150), interpolation=cv2.INTER_AREA
            )
            # NEXT has no threshold image. Its old threshold panel was merely a
            # copy of the cropped working image, so keep both panels consistent
            # with the model input while NEXT is active.
            threshold_image = preview_image
        else:
            preview_image = cv2.resize(preview_image, (150, 150), interpolation=cv2.INTER_AREA)
            if threshold_image is self.current_image_gray:
                threshold_image = preview_image
            else:
                threshold_image = cv2.resize(threshold_image, (150, 150), interpolation=cv2.INTER_AREA)
        image_stack = np.concatenate((preview_image, threshold_image), axis=1)

        try:
            self.image_queue_outgoing.put_nowait((image_stack, output_information))
        except queue.Full:
            pass

        self.previous_image = self.current_image
        self.previous_rotation = self.config.rotation_angle

    def _maybe_apply_bigscreen_default_crop(self) -> None:
        """On the very first frame in bigscreen mode, default the ROI to this eye's half of the frame."""
        # NEXT splits the raw Bigscreen frame itself and must not overwrite the
        # crop saved for whichever classical tracker the user returns to.
        if self._next_active or self.settings.gui_setup_mode != "bigscreen":
            return
        if self.config.bigscreen_auto_crop_frame is not None:
            return
        h, w = self.current_image.shape[:2]
        half_w = w // 2
        if self.eye_id == EyeId.LEFT:
            self.config.roi_window_x = 0
            self.config.roi_window_y = 0
            self.config.roi_window_w = half_w
            self.config.roi_window_h = h
        else:
            self.config.roi_window_x = half_w
            self.config.roi_window_y = 0
            self.config.roi_window_w = w - half_w
            self.config.roi_window_h = h
        self.config.bigscreen_auto_crop_frame = [w, h]
        try:
            self.baseconfig.save()
        except Exception:
            logger.warning("Could not save the auto-crop region", exc_info=True)

    def capture_crop_rotate_image(self):
        roi_info = {
            "rotation_angle": self.config.rotation_angle,
            "roi_window_x": self.config.roi_window_x,
            "roi_window_y": self.config.roi_window_y,
        }
        self.ibo.change_roi(roi_info)
        self.ebpd.change_roi(roi_info)
        roi_x = self.config.roi_window_x
        roi_y = self.config.roi_window_y
        roi_w = self.config.roi_window_w
        roi_h = self.config.roi_window_h

        img_h, img_w = self.current_image.shape[:2]

        try:
            # Apply rotation to cropped area. For any rotation area outside of the bounds of the image,
            # fill with avg color + 10.
            # fill with white (self.current_image_white) and average in-bounds color (self.current_image).
            normalized_rotation = float(self.config.rotation_angle) % 360.0
            no_rotation = normalized_rotation < 1e-6 or 360.0 - normalized_rotation < 1e-6
            integer_roi = all(float(v).is_integer() for v in (roi_x, roi_y, roi_w, roi_h))
            if no_rotation and integer_roi:
                x0 = int(roi_x)
                y0 = int(roi_y)
                x1 = x0 + int(roi_w)
                y1 = y0 + int(roi_h)
                if 0 <= x0 and 0 <= y0 and x1 <= img_w and y1 <= img_h:
                    cropped = self.current_image[y0:y1, x0:x1].copy()
                    self.current_image_white = cropped
                    self.current_image = cropped
                    return True

            geom_key = (
                roi_x,
                roi_y,
                roi_w,
                roi_h,
                int(self.config.rotation_angle),
                img_w,
                img_h,
            )
            if self._crop_geom_cache_key != geom_key:
                crop_matrix = np.float32([[1, 0, -roi_x], [0, 1, -roi_y], [0, 0, 1]])
                img_center = (roi_w / 2, roi_h / 2)
                rotation_matrix = cv2.getRotationMatrix2D(img_center, self.config.rotation_angle, 1)
                matrix = np.matmul(rotation_matrix, crop_matrix)
                inv_matrix = np.linalg.inv(np.vstack((matrix, [0, 0, 1])))[:-1]
                corners = np.matmul(
                    [[0, 0, 1], [roi_w, 0, 1], [0, roi_h, 1], [roi_w, roi_h, 1]],
                    np.transpose(inv_matrix),
                )
                fits_in_bounds = all(0 <= x <= img_w and 0 <= y <= img_h for (x, y) in corners)
                self._crop_geom_cache_key = geom_key
                self._crop_matrix = matrix
                self._crop_fits_in_bounds = fits_in_bounds
            else:
                matrix = self._crop_matrix
                fits_in_bounds = self._crop_fits_in_bounds

            if fits_in_bounds:
                # crop is entirely within original image bounds so average color and white are identical
                self.current_image_white = cv2.warpAffine(
                    self.current_image,
                    matrix,
                    (roi_w, roi_h),
                    borderMode=cv2.BORDER_CONSTANT,
                    borderValue=(255, 255, 255),
                )
                self.current_image = self.current_image_white
                return True

            # image does not fit in bounds, so warp, calculate average color of covered pixels, and apply that to the outside region.

            # warp image with alpha (use fresh BGR frame; do not mutate the alpha-warp input across calls)
            bgra = cv2.cvtColor(self.current_image, cv2.COLOR_BGR2BGRA)
            warped = cv2.warpAffine(
                bgra,
                matrix,
                (roi_w, roi_h),
                borderMode=cv2.BORDER_CONSTANT,
                borderValue=(0, 0, 0, 0),
            )

            avg_color = cv2.mean(warped)
            alpha_avg = float(avg_color[3])
            if alpha_avg < 1e-6:
                ar, ag, ab = 0.0, 0.0, 0.0
            else:
                ar, ag, ab = np.clip(np.asarray(avg_color[0:3]) / alpha_avg, 0.0, 1.0)

            rgb_ch = np.ascontiguousarray(warped[:, :, :3])
            inv_alpha_ch = 255 - warped[:, :, 3]
            self.current_image_white = cv2.add(rgb_ch, cv2.merge((inv_alpha_ch, inv_alpha_ch, inv_alpha_ch)))
            self.current_image = cv2.add(
                rgb_ch,
                np.stack(
                    np.uint8([inv_alpha_ch * ar, inv_alpha_ch * ag, inv_alpha_ch * ab]),
                    axis=-1,
                ),
            )

            return True
        except (cv2.error, ValueError, IndexError, AttributeError) as e:
            logger.debug("RGBA border blend failed: %s", e)

    def _ensure_pupil_axes_for_dilation(self) -> None:
        """EBPD expects ellipse axes in pixels; RANSAC3D sets pupil_width/height, other trackers only set radius."""
        # Only trust stored axes when this frame's tracker measured them
        # (RANSAC3D / HSRAC / AHRAC). Otherwise they are left over from an
        # earlier frame or tracker and would freeze the dilation input, so
        # re-derive them from the current radius every frame.
        if (
            self.current_algorithm in (EyeInfoOrigin.RANSAC, EyeInfoOrigin.HSRAC)
            and self.pupil_width > 1e-3
            and self.pupil_height > 1e-3
        ):
            return
        try:
            r = float(abs(self.radius))
        except (TypeError, ValueError):
            r = 0.0
        if r < 1.0:
            r = 10.0
        d = 2.0 * r
        self.pupil_width = d
        self.pupil_height = d

    def _enqueue_osc_message(self, osc_message: OSCMessage) -> None:
        try:
            self.osc_queue.put_nowait(osc_message)
            return
        except queue.Full:
            pass

        try:
            self.osc_queue.get_nowait()
        except queue.Empty:
            pass

        try:
            self.osc_queue.put_nowait(osc_message)
        except queue.Full:
            pass

    def _apply_circular_crop_if_enabled(self) -> None:
        circular_crop_enabled = (self.eye_id == EyeId.LEFT and self.settings.gui_circular_crop_left) or (
            self.eye_id == EyeId.RIGHT and self.settings.gui_circular_crop_right
        )
        if not circular_crop_enabled:
            return

        if time.perf_counter() < self._circle_crop_ready_at:
            return

        self.current_image_gray = circle_crop(
            self.current_image_gray,
            self.circle_crop_center_x,
            self.circle_crop_center_y,
            self.circle_crop_radius,
        )

    def _ibo_filter_samples(self) -> int:
        """IBO filter window size in frames, derived from the Eyelid
        Calibration Duration (seconds) at the current capture FPS. Previously
        a hand-tuned ``ibo_filter_samples`` field; folding it into the
        calibration duration eliminates a duplicated setting and makes the
        window track the actual frame rate (a 50 fps tune was silently too
        short at 120 fps and too long at 30 fps). 60 fps is used as a safe
        default before the first capture has set ``current_fps``."""
        fps = self.current_fps if self.current_fps and self.current_fps > 0 else 60.0
        seconds = max(1.0, float(self.settings.calibration_duration))
        return max(30, int(round(seconds * float(fps))))

    @property
    def _next_active(self) -> bool:
        """True when NEXT is the tracker (mono or stereo: NEXTM picks per frame).
        It produces its own gaze/eyelid/squeeze/eyebrow end-to-end, so the
        classical BLINK/IBO/LEAP-lid estimators must be bypassed. gui_NEXT_BSB is the retired stereo tracker flag, kept here so
        an unmigrated config still reads as NEXT."""
        return bool(self.settings.gui_NEXT or self.settings.gui_NEXT_BSB)

    def UPDATE(self):
        self.current_algo = self.current_algorithm
        next_frame = self._next_active or self.current_image_gray is _NEXT_GRAY_PLACEHOLDER

        # NEXT produces its own eyelid openness (already remapped against the
        # close/widen thresholds in NEXTM). The image-intensity BLINK/IBO
        # estimators run on the eye-crop grayscale, which for NEXT is the full
        # uncropped frame; feeding that here would overwrite the model's
        # calibrated eyelid with garbage. Skip them for NEXT, mirroring the
        # existing `not gui_NEXT` guard on the LEAP-lid block below.
        if self.settings.gui_BLINK and not next_frame:
            self.eyeopen = BLINK(self)

        if self.settings.gui_IBO and self.eyeopen != 0.0 and not next_frame:
            # TODO: Separate RANSAC blink state from the shared eye openness guard.
            self.eyeopen = self.ibo.intense(
                self.rawx,
                self.rawy,
                self.current_image_white,
                self._ibo_filter_samples(),
                self.settings.ibo_average_output_samples,
            )
            # Share the per-eye Lid Close Threshold with LEAP Lid, formerly a
            # separate ibo_fully_close_eye_threshold field, now consolidated.
            ibo_close_t, _ = leap_lid_thresholds_for_eye(self.settings, self.eye_id)
            if self.eyeopen < ibo_close_t:
                self.eyeopen = 0.0

            if self.bd_blink:
                logger.debug("Blink detected")

        if (
            self.settings.gui_LEAP_lid
            and self.eyeopen != 0.0
            and not self.settings.gui_LEAP
            and not next_frame
            and self.leap_runner is not None
        ):
            (
                self.current_image_gray,
                leap_x,
                leap_y,
                leap_lid,
            ) = self.leap_runner.run(
                self.current_image_gray,
                self.current_image_gray_clean,
                self.settings.gui_use_gpu,
            )
            # None = LEAP has produced no result yet: keep the current values.
            if leap_lid is not None:
                self.rawx, self.rawy = leap_x, leap_y
                close_t, wide_t = leap_lid_thresholds_for_eye(self.settings, self.eye_id)
                self.eyeopen = remap_leap_lid_openness(leap_lid, close_t, wide_t)

        if len(self.prev_y_list) >= 100:
            self.prev_y_list.pop(0)
            self.prev_y_list.append(self.out_y)
        else:
            self.prev_y_list.append(self.out_y)

        blink_vec = min(abs(self.eyeopen - self.past_blink), 1)  # clamp to 1

        # Hold Y through a blink for the pupil trackers, whose Y jumps when the
        # lid covers the pupil. NEXT is trained to keep gaze through blinks
        # (blinkdot frames supervise it), and its lid output is the fastest
        # filtered channel, so a brow raise or squint (lid moves >= 0.18 in a
        # frame) froze vertical gaze to a 100-frame average instead.
        if blink_vec >= 0.18 and not self._next_active:
            # self.out_x = sum(self.prev_x_list) / len(self.prev_x_list)
            self.out_y = sum(self.prev_y_list) / len(self.prev_y_list)

        model_pupil = self.next_pupil if self._next_active else None
        if model_pupil is not None:
            # NEXT's pupil head (ETVR exports) measures dilation directly from
            # the eye image, already smoothed and held through blinks.
            self.pupil_dilation = model_pupil
        elif self.settings.gui_pupil_dilation:
            self._ensure_pupil_axes_for_dilation()
            self.pupil_dilation = self.ebpd.intense(
                self.pupil_width,
                self.pupil_height,
                self.rawx,
                self.rawy,
                self.current_image_white,
                self._ibo_filter_samples(),
                self.settings.ibo_average_output_samples,
            )
        else:
            self.pupil_dilation = 0.5

        self.past_blink = self.eyeopen
        self.prev_x = self.out_x
        self.prev_y = self.out_y

        _brow = self._current_eyebrow()
        self.output_images_and_update(
            self.thresh,
            EyeInfo(
                self.current_algo,
                self.out_x,
                self.out_y,
                self.pupil_dilation,
                self.eyeopen,
                self.avg_velocity,
                _brow,
                self.squeeze,
            ),
        )

        osc_message = OSCMessage(
            type=OSCMessageType.EYE_INFO,
            data=(
                self.eye_id,
                EyeInfo(
                    self.current_algo,
                    self.out_x,
                    self.out_y,
                    self.pupil_dilation,
                    self.eyeopen,
                    self.avg_velocity,
                    _brow,
                    self.squeeze,
                    self.current_capture_ts,
                    dfr_x=self.dfr_x,
                    dfr_y=self.dfr_y,
                ),
            ),
        )
        self._enqueue_osc_message(osc_message)
        # TODO: Remove this reset after callers handle 0.0 openness explicitly.
        self.eyeopen = 0.8

    def BLINKM(self):
        self.eyeopen = BLINK(self)

    def LEAPM(self):
        if self.leap_runner is None:
            self.failed += 1
            return
        (
            self.current_image_gray,
            leap_x,
            leap_y,
            eyeopen,
        ) = self.leap_runner.run(
            self.current_image_gray,
            self.current_image_gray_clean,
            self.settings.gui_use_gpu,
        )
        self.current_algorithm = EyeInfoOrigin.LEAP
        if eyeopen is None:
            # No LEAP result yet (only before the very first inference): keep
            # the previous gaze and the neutral default lid instead of
            # reporting a fake blink and a corner gaze through cal_osc(0, 0).
            self.thresh = self.current_image_gray
            return
        self.rawx, self.rawy = leap_x, leap_y
        # Publish raw lid (pre-remap) so the settings UI visualizer can show
        # where the user's eye currently sits relative to the close/widen markers.
        _set_runtime_value(f"raw_lid_{int(self.eye_id)}", float(eyeopen))
        if self.settings.gui_LEAP_lid:
            close_t, wide_t = leap_lid_thresholds_for_eye(self.settings, self.eye_id)
            self.eyeopen = remap_leap_lid_openness(eyeopen, close_t, wide_t)
        self.thresh = self.current_image_gray
        self.out_x, self.out_y, self.avg_velocity = cal.cal_osc(self, self.rawx, self.rawy, self.angle)

    def DADDYM(self):
        self.thresh = self.current_image_gray.copy()
        self.rawx, self.rawy = self.daddy_runner.run(self.current_image_gray)
        self.out_x, self.out_y, self.avg_velocity = cal.cal_osc(self, self.rawx, self.rawy, self.angle)
        self.current_algorithm = EyeInfoOrigin.DADDY

    def AHRACM(self):
        self._apply_circular_crop_if_enabled()

        (
            self.current_image_gray,
            resize_img,
            self.rawx,
            self.rawy,
            self.radius,
        ) = self.ahsf_runner.detect_etvr(self.current_image_gray)
        self.current_image_gray_clean = resize_img.copy()

        self.thresh = resize_img
        (
            self.rawx,
            self.rawy,
            self.angle,
            self.thresh,
            ranblink,
            self.pupil_width,
            self.pupil_height,
        ) = RANSAC3D(self, True)
        if self.settings.gui_RANSACBLINK:  # might be redundant
            self.eyeopen = ranblink

        self.out_x, self.out_y, self.avg_velocity = cal.cal_osc(self, self.rawx, self.rawy, self.angle)
        self.current_algorithm = EyeInfoOrigin.HSRAC

    def HSRACM(self):
        self._apply_circular_crop_if_enabled()

        self.rawx, self.rawy, self.thresh, self.radius = self.hsf_runner.run(self.current_image_gray)
        (
            self.rawx,
            self.rawy,
            self.angle,
            self.thresh,
            ranblink,
            self.pupil_width,
            self.pupil_height,
        ) = RANSAC3D(self, True)
        if self.settings.gui_RANSACBLINK:  # might be redundant
            self.eyeopen = ranblink

        self.out_x, self.out_y, self.avg_velocity = cal.cal_osc(self, self.rawx, self.rawy, self.angle)
        self.current_algorithm = EyeInfoOrigin.HSRAC

    def HSFM(self):
        self._apply_circular_crop_if_enabled()
        # TODO: Reinitialize the HSF runner when the ROI resolution changes.
        self.rawx, self.rawy, self.thresh, self.radius = self.hsf_runner.run(self.current_image_gray)
        self.out_x, self.out_y, self.avg_velocity = cal.cal_osc(self, self.rawx, self.rawy, self.angle)
        self.current_algorithm = EyeInfoOrigin.HSF

    def RANSAC3DM(self):
        self._apply_circular_crop_if_enabled()
        (
            self.rawx,
            self.rawy,
            self.angle,
            self.thresh,
            ranblink,
            self.pupil_width,
            self.pupil_height,
        ) = RANSAC3D(self, False)  # whole frame: no HSF estimate to crop around
        if self.settings.gui_RANSACBLINK:
            self.eyeopen = ranblink
        self.out_x, self.out_y, self.avg_velocity = cal.cal_osc(self, self.rawx, self.rawy, self.angle)
        self.current_algorithm = EyeInfoOrigin.RANSAC

    def AHSFM(self):
        self._apply_circular_crop_if_enabled()
        (
            self.current_image_gray,
            resize_img,
            self.rawx,
            self.rawy,
            self.radius,
        ) = self.ahsf_runner.detect_etvr(self.current_image_gray)
        self.thresh = self.current_image_gray
        self.out_x, self.out_y, self.avg_velocity = cal.cal_osc(self, self.rawx, self.rawy, self.angle)
        self.current_algorithm = EyeInfoOrigin.HSF

    def ALGOSELECT(self):
        # Replaces an 8-way if/elif chain. Semantics preserved:
        # - Run the algorithm at slot self.failed (skipping None slots).
        # - The algorithm signals failure by incrementing self.failed, which
        #   causes the next non-None slot to run as a same-frame fallback.
        # - Success leaves self.failed unchanged (or sets it to 0).
        # - After walking past the last slot, wrap to 0.
        slots = self._algorithm_slots
        n = len(slots)
        for _ in range(n):
            if self.failed < 0 or self.failed >= n:
                self.failed = 0
            algo = slots[self.failed]
            if algo is None:
                self.failed += 1
                continue
            prev_failed = self.failed
            algo()
            if self.failed == prev_failed:
                # Algorithm did not advance: treat as success and stop.
                return
            # Algorithm advanced self.failed (failure): loop and try next slot.
        # Walked past the end without success: reset for next frame.
        self.failed = 0

    def _ahsf(self):
        if getattr(self, "ahsf_detector", None) is None:
            from ahsf import PupilDetectorHaar

            self.ahsf_detector = PupilDetectorHaar()
        return self.ahsf_detector

    def _rebuild_algorithm_slots(self) -> None:
        """Rebuild _algorithm_slots from current settings. Called whenever the
        tracker settings change so algo changes take effect immediately without a thread restart. Runner
        objects lazy-init on first use and are freed when their algo is disabled."""
        algorithm_slots: list = [None] * 8
        enabled_algorithms = []

        if self.settings.gui_AHRAC:
            if self.ahsf_runner is None:
                self.ahsf_runner = self._ahsf()
            enabled_algorithms.append(self.AHRACM)

        if self.settings.gui_AHSF:
            if self.ahsf_runner is None:
                self.ahsf_runner = self._ahsf()
            enabled_algorithms.append(self.AHSFM)

        if self.settings.gui_HSF:
            if self.hsf_runner is None:
                if self.eye_id in [EyeId.LEFT]:
                    self.hsf_runner = External_Run_HSF(
                        self.settings.gui_skip_autoradius,
                        self.settings.gui_HSF_radius_left,
                    )
                if self.eye_id in [EyeId.RIGHT]:
                    self.hsf_runner = External_Run_HSF(
                        self.settings.gui_skip_autoradius,
                        self.settings.gui_HSF_radius_right,
                    )
            enabled_algorithms.append(self.HSFM)
        else:
            if self.hsf_runner is not None:
                self.hsf_runner = None

        if self.settings.gui_HSRAC:
            if self.hsf_runner is None:
                if self.eye_id in [EyeId.LEFT]:
                    self.hsf_runner = External_Run_HSF(
                        self.settings.gui_skip_autoradius,
                        self.settings.gui_HSF_radius_left,
                    )
                if self.eye_id in [EyeId.RIGHT]:
                    self.hsf_runner = External_Run_HSF(
                        self.settings.gui_skip_autoradius,
                        self.settings.gui_HSF_radius_right,
                    )
            enabled_algorithms.append(self.HSRACM)
        else:
            if not self.settings.gui_HSF and self.hsf_runner is not None:
                self.hsf_runner = None

        if self.settings.gui_DADDY:
            if self.daddy_runner is None:
                self.daddy_runner = External_Run_DADDY()
            enabled_algorithms.append(self.DADDYM)
        else:
            if self.daddy_runner is not None:
                self.daddy_runner = None

        # NEXT uses native single/dual-eye Hybrid for ETVR, BSB and PSVR, and
        # separate mono/stereo builds for legacy variants. gui_NEXT_BSB is the
        # retired "NEXT BSB (stereo)" tracker; configs that still carry it are
        # migrated on load, and it's honored here so a stale flag can never
        # leave the user with no tracker at all.
        if self.settings.gui_NEXT or self.settings.gui_NEXT_BSB:
            variant = variant_from_settings(self.settings)
            use_gpu = bool(self.settings.gui_use_gpu)
            coord = get_stereo_coordinator(variant, use_gpu)
            if coord is not None and coord.supports_single_eye:
                # Both eye threads share this session, including in mono mode.
                # Avoid also allocating two unused per-eye model sessions.
                self.next_runner = None
            else:
                if self.next_runner is not None and (
                    getattr(self.next_runner, "variant", None) != variant
                    or getattr(self.next_runner, "use_gpu", None) != use_gpu
                ):
                    self.next_runner = None
                if self.next_runner is None:
                    self.next_runner = External_Run_NEXT(variant, use_gpu, self.eye_id)
            enabled_algorithms.append(self.NEXTM)
        else:
            if self.next_runner is not None:
                self.next_runner = None

        if self.settings.gui_LEAP or self.settings.gui_LEAP_lid:
            if self.leap_runner is None:
                self.leap_runner = External_Run_LEAP(self.config, self.baseconfig)
            if self.settings.gui_LEAP:
                enabled_algorithms.append(self.LEAPM)
        else:
            if self.leap_runner is not None:
                self.leap_runner.shutdown()
                self.leap_runner = None

        if self.settings.gui_RANSAC3D:
            enabled_algorithms.append(self.RANSAC3DM)

        for idx, algo in enumerate(enabled_algorithms[:8]):
            algorithm_slots[idx] = algo
        self._algorithm_slots = algorithm_slots

    def _algorithm_slots_key(self) -> tuple:
        s = self.settings
        return (
            s.gui_AHRAC,
            s.gui_AHSF,
            s.gui_HSF,
            s.gui_HSRAC,
            s.gui_DADDY,
            s.gui_NEXT,
            s.gui_NEXT_BSB,
            s.gui_LEAP,
            s.gui_LEAP_lid,
            s.gui_RANSAC3D,
            s.gui_skip_autoradius,
            s.gui_HSF_radius_left,
            s.gui_HSF_radius_right,
            variant_from_settings(s) if (s.gui_NEXT or s.gui_NEXT_BSB) else None,
            bool(s.gui_use_gpu),
        )

    def _refresh_algorithm_slots(self) -> None:
        key = self._algorithm_slots_key()
        if key != getattr(self, "_algorithm_slots_cache_key", None):
            self._rebuild_algorithm_slots()
            self._algorithm_slots_cache_key = key

    def _classical_slot_selected(self) -> bool:
        return any(slot is not None and slot != self.NEXTM for slot in self._algorithm_slots)

    def _current_eyebrow(self) -> float:
        """Eyebrow value for EyeInfo. Only NEXT tracks eyebrows: NaN (no value)
        under the classical trackers."""
        return self.next_eyebrow if self._next_active else float("nan")

    def run(self):
        # Reset HSF runner on each thread start so a fresh runner is built from
        # current settings rather than inheriting stale state from a prior run.
        self.hsf_runner = None
        self._algorithm_slots_cache_key = None
        self._last_frame_error_log = -1e9
        try:
            self._run_loop()
        finally:
            self._next_coord_cache = None
            self._next_frame = None
            if self.leap_runner is not None:
                self.leap_runner.shutdown()
                self.leap_runner = None
                self._algorithm_slots_cache_key = None

    def _run_loop(self):
        while True:
            if self.cancellation_event.is_set():
                logger.info("Exiting tracking thread")
                return

            if not self._next_active and (self.config.roi_window_w <= 0 or self.config.roi_window_h <= 0):
                # At this point, we're waiting for the user to set up the ROI window in the GUI.
                if self.cancellation_event.wait(0.1):
                    return
                continue
            if not self._next_active and (
                self.camera_model is None
                or self.detector_3d is None
                or self.camera_model.resolution
                != (
                    self.config.roi_window_w,
                    self.config.roi_window_h,
                )
            ):
                self.camera_model = CameraModel(
                    focal_length=self.config.focal_length,
                    resolution=(self.config.roi_window_w, self.config.roi_window_h),
                )
                self.detector_3d = Detector3D(camera=self.camera_model, long_term_mode=DetectorMode.blocking)

            try:
                (
                    self.current_image,
                    self.current_frame_number,
                    self.current_fps,
                    self.current_capture_ts,
                ) = self.capture_queue_incoming.get(block=True, timeout=0.1)

                # [Limiter lag fix] We simply drain the queue to ensure we're processing the latest frame.
                try:
                    while True:
                        (
                            self.current_image,
                            self.current_frame_number,
                            self.current_fps,
                            self.current_capture_ts,
                        ) = self.capture_queue_incoming.get_nowait()
                except queue.Empty:
                    pass
            except queue.Empty:
                continue

            if models_paused_for_recording.is_set():
                continue  # data collection is recording on a Steam Frame
            if not self._next_active and is_quest_source(self.config.capture_source):
                continue  # a Quest pass has no picture: only NEXT can use it

            # Enforce tracking Hz limit
            max_hz = getattr(self.settings, "gui_max_tracking_speed", 0)
            if max_hz > 0:
                min_interval = 1.0 / max_hz
                now = time.perf_counter()
                elapsed = now - self._last_tracking_pull_mono
                if elapsed < min_interval:
                    time.sleep(min_interval - elapsed)
                    # We slept, which means a fresher frame might have arrived. Drain the queue again.
                    try:
                        while True:
                            (
                                self.current_image,
                                self.current_frame_number,
                                self.current_fps,
                                self.current_capture_ts,
                            ) = self.capture_queue_incoming.get_nowait()
                    except queue.Empty:
                        pass
            self._last_tracking_pull_mono = time.perf_counter()

            # One bad frame (or a model error such as a GPU device reset) must not end
            # the thread: the UI would keep showing "tracking" on a frozen gaze.
            try:
                raw_frame = self.current_image
                self.current_raw_frame = raw_frame

                self._maybe_apply_bigscreen_default_crop()

                if self._next_active:
                    # NEXT takes the whole camera frame: the classical ROI stays in
                    # config but is not applied. NEXTM turns the frame upright by the
                    # camera rotation itself (eye_frame).
                    self.current_image_white = self.current_image
                elif not self.capture_crop_rotate_image():
                    continue

                if self._next_active and not self._classical_tracker_selected():
                    # NEXT works on the colour frame and the preview converts its
                    # own, so the full-frame gray conversion and copies were never
                    # read. NEXTM still hands current_image_gray on as thresh
                    # (unused for NEXT), hence a 1x1 stand-in rather than None.
                    self.current_image_gray = _NEXT_GRAY_PLACEHOLDER
                    self.current_image_gray_clean = _NEXT_GRAY_PLACEHOLDER
                else:
                    self.current_image_gray = cv2.cvtColor(self.current_image, cv2.COLOR_BGR2GRAY)
                    if self._needs_gray_clean_copy():
                        self.current_image_gray_clean = self.current_image_gray.copy()
                    else:
                        self.current_image_gray_clean = self.current_image_gray

                if self.cancellation_event.is_set():
                    logger.info("Exiting tracking thread")
                    return
                else:
                    self._refresh_algorithm_slots()
                    if self.current_image_gray is _NEXT_GRAY_PLACEHOLDER and self._classical_slot_selected():
                        continue
                    self.ALGOSELECT()
                    self.UPDATE()
                    self._record_tracking_metrics()
            except Exception:
                now = time.monotonic()
                if now - self._last_frame_error_log >= 5.0:
                    self._last_frame_error_log = now
                    logger.exception("Tracking failed on a frame (%s); continuing", self.eye_id)
                if self.cancellation_event.wait(0.01):
                    return
