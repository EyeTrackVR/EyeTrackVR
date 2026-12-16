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

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
------------------------------------------------------------------------------------------------------
"""

import logging
import tkinter as tk
from tkinter import ttk
from config import EyeTrackConfig, http_source_url
from threading import Event, Lock, Thread, current_thread, main_thread
import math
import time
from eye import EyeId, EyeInfo
from eye_processor import EyeProcessor
from queue import Queue, Empty
from camera import Camera, CameraState
from frame_eye import frame_eye_service, is_frame_capture_source
import calibration_state
import quest_next
from quest_link import is_quest_source
import psvr2_toolkit
import cv2
from osc.osc_message import OSCMessage
from utils.misc_utils import PlaySound, SND_FILENAME, SND_ASYNC, resource_path
from utils.img_utils import tk_photo_from_rgb
from localization import tr
from output_viz import OutputVisualizer
import numpy as np
from ui_theme import color

logger = logging.getLogger(__name__)

# What the PSVR2 Toolkit source says when it has no picture.
_PSVR2_STATUS = {
    psvr2_toolkit.NOT_SUPPORTED: "camera.status_psvr2_windows_only",
    psvr2_toolkit.NO_TOOLKIT: "camera.status_psvr2_no_toolkit",
    psvr2_toolkit.NOT_RUNNING: "camera.status_psvr2_not_running",
    psvr2_toolkit.BLOCKED: "camera.status_psvr2_blocked",
    psvr2_toolkit.NO_PICTURES: "camera.status_psvr2_no_pictures",
    psvr2_toolkit.INCOMPATIBLE: "camera.status_psvr2_incompatible",
}


# for clarity when indexing
X = 0
Y = 1


class CameraWidget:
    def __init__(self, widget_id: EyeId, main_config: EyeTrackConfig, osc_queue: Queue):
        self.gui_camera_addr = f"-CAMERAADDR{widget_id}-"
        self.gui_rotation_slider = f"-ROTATIONSLIDER{widget_id}-"
        self.gui_rotation_ui_padding = f"-ROTATIONUIPADDING{widget_id}-"
        self.gui_roi_button = f"-ROIMODE{widget_id}-"
        self.gui_roi_layout = f"-ROILAYOUT{widget_id}-"
        self.gui_roi_selection = f"-GRAPH{widget_id}-"
        self.gui_tracking_button = f"-TRACKINGMODE{widget_id}-"
        self.gui_save_tracking_button = f"-SAVETRACKINGBUTTON{widget_id}-"
        self.gui_tracking_layout = f"-TRACKINGLAYOUT{widget_id}-"
        self.gui_tracking_image = f"-IMAGE{widget_id}-"
        self.gui_tracking_fps = f"-TRACKINGFPS{widget_id}-"
        self.gui_tracking_bps = f"-TRACKINGBPS{widget_id}-"
        self.gui_output_graph = f"-OUTPUTGRAPH{widget_id}-"
        self.gui_restart_calibration = f"-RESTARTCALIBRATION{widget_id}-"
        self.gui_stop_calibration = f"-STOPCALIBRATION{widget_id}-"
        self.gui_recenter_eyes = f"-RECENTEREYES{widget_id}-"
        self.gui_mode_readout = f"-APPMODE{widget_id}-"
        self.gui_roi_message = f"-ROIMESSAGE{widget_id}-"
        self.last_eye_info = None
        self.osc_queue = osc_queue
        self.main_config = main_config
        self.eye_id = widget_id
        self.settings_config = main_config.settings
        self.settings = main_config.settings
        if self.eye_id == EyeId.RIGHT:
            self.config = main_config.right_eye
        elif self.eye_id == EyeId.LEFT:
            self.config = main_config.left_eye
        else:
            raise RuntimeError("\033[91m[WARN] Cannot have a camera widget represent both eyes!\033[0m")

        self.cancellation_event = Event()
        # Set the event until start is called, otherwise we can block if shutdown is called.
        self.cancellation_event.set()
        self.capture_event = Event()
        self.capture_queue = Queue(maxsize=2)
        self.roi_queue = Queue(maxsize=2)

        self.image_queue = Queue(maxsize=2)
        self.uses_shared_capture_event = False
        # When sharing a capture thread (Bigscreen / dual-eye on one source),
        # this widget's own ``self.camera`` never runs; its camera_status
        # stays at CONNECTING and the readout would lie. Track the upstream
        # camera here so the mode readout can read its real status.
        self._shared_capture_source: "Camera | None" = None

        self.ransac = EyeProcessor(
            self.config,
            self.settings_config,
            main_config,
            self.cancellation_event,
            self.capture_event,
            self.capture_queue,
            self.image_queue,
            self.eye_id,
            self.osc_queue,
        )

        self.camera_status_queue = Queue()
        self.camera = Camera(
            self.config,
            self.settings,
            0,
            self.cancellation_event,
            self.capture_event,
            self.camera_status_queue,
            self.capture_queue,
        )

        self.hover = None

        # cartesian co-ordinates in widget space are used during selection
        self.xy0 = None
        self.xy1 = None
        self.cartesian_needs_update = False
        # polar co-ordinates from the image center are the canonical representation
        self.cr, self.ca = None, None
        self.roi_size = None
        self.clip_size = None
        self.clip_pos = None
        self.padded_size = [244, 244]
        self.img_pos = None
        self.roi_image_center = None

        self.is_mouse_up = True
        self.hover_pos = None
        self.in_roi_mode = False
        self._roi_photo = None
        self.frame = None
        self._config_save_after_id = None
        self._last_fps_readout = ""
        self._last_latency_readout = ""
        self._last_mode_readout = ""
        self._last_calibration_btn_text = None
        self._roi_canvas_image_id = None
        self._last_roi_padded_size = None
        self._roi_overlay_tag = "roi_overlay"
        # Display scale used to fit the (warped/padded) ROI image into a
        # compact preview canvas. xy0/xy1 are kept in IMAGE coordinates; we
        # multiply by this when drawing on the canvas and divide by it when
        # translating mouse events back to image space. 1.0 = native.
        # Sized so both eyes can sit side-by-side in cropping mode without
        # overflowing typical window widths; it roughly matches the tracking
        # preview's longest side.
        self._roi_display_scale = 1.0
        self._ROI_CANVAS_MAX_DIM = 320
        self._dpi_scale = 1.0
        self._preview_dim = 200
        self._eye_preview_photo = None
        # 'new' while drawing a fresh box; a handle id ('tl','tr','bl','br','t','b','l','r') while resizing
        self._drag_handle = "new"
        self._resize_anchor = None  # fixed corner (np.array) for corner drags
        self._resize_edge_state = None  # (x0,x1,y_fixed) or (y0,y1,x_fixed) for edge drags
        self.camera_thread: Thread | None = None
        self.tracking_thread: Thread | None = None
        # Workers from an earlier run that outlived stop()'s join (e.g. stuck in
        # a network cam.open). start() waits for them; see _start_after_stale_exit.
        self._stale_threads: list[Thread] = []
        self._start_lock = Lock()
        # Bumped by start() and request_stop() so a deferred start that has
        # been superseded or cancelled never fires.
        self._start_generation = 0
        self._run_camera_thread = True
        # Called on the GUI thread as fn(eye_id, new_source) after the capture
        # thread rebinds a uvc:Name@Address source to a new device address, so
        # the app can update its own source fields (which would otherwise write
        # the stale address back to config on the next apply_camera_inputs).
        self.on_capture_source_rebound = None

    def build(self, parent, show_camera_controls=True, dpi_scale=1.0):
        self._dpi_scale = dpi_scale
        self._roi_photo = None
        self._eye_preview_photo = None
        self.frame = ttk.Frame(parent)

        if show_camera_controls:
            top_row = ttk.Frame(self.frame)
            top_row.pack(fill="x", padx=8, pady=4)
            ttk.Label(top_row, text=tr("camera.address")).pack(side="left")
            initial_source = self.config.capture_source
            self.camera_addr_var = tk.StringVar(
                value="" if initial_source is None or initial_source == "" else str(initial_source)
            )
            ttk.Entry(top_row, textvariable=self.camera_addr_var, width=36).pack(side="left", padx=8)
            ttk.Button(top_row, text=tr("camera.save_restart"), command=self._save_tracking).pack(side="left", padx=8)

        # Tracking/Cropping mode buttons are now global (one pair in
        # eyetrackapp.py drives both eyes together) instead of per-eye.

        self.tracking_frame = ttk.Frame(self.frame)
        self.roi_frame = ttk.Frame(self.frame)
        self.tracking_frame.pack(fill="both", expand=True)

        # Per-eye Start Calibration / Recenter buttons used to live here; they're
        # now a single global pair in eyetrackapp.py (below the tracking row) so
        # both eyes calibrate together. _calibration_toggle_btn stays unset and
        # _sync_calibration_toggle_button() no-ops via its getattr guard.

        eye_title = tr("tracking.left_eye_btn" if self.eye_id == EyeId.LEFT else "tracking.right_eye_btn")
        ttk.Label(self.tracking_frame, text=eye_title, style="Section.TLabel").pack()
        # Centred above the camera feed, like the feed and the visualizer below it.
        status_row = ttk.Frame(self.tracking_frame)
        status_row.pack(padx=4, pady=2, anchor="center")
        no_source = self.config.capture_source in (None, "")
        self.mode_var = tk.StringVar(value=tr("camera.status_no_camera" if no_source else "camera.status_connecting"))
        self.fps_var = tk.StringVar(value="")
        self.latency_var = tk.StringVar(value="")
        # Layout: [mode  tracking_fps  latency_ms                     ]
        # fps reports tracker output rate (includes camera + algo cost); latency
        # is end-to-end frame-in → tracking-out, both moving-averaged in
        # eye_processor. Widths sized for the worst-case readouts:
        #   fps     - "120 Fps"     (7 chars)
        #   latency - "999 ms lat"  (10 chars)
        # Long states ("Waiting for SteamVR eye tracking to start") wrap to the
        # feed's width instead of widening this eye's panel.
        self._mode_label = ttk.Label(
            status_row,
            textvariable=self.mode_var,
            foreground=color("muted"),
            wraplength=round(200 * dpi_scale),
            justify="center",
        )
        self._mode_label.pack(side="left")
        self._mode_shown = True
        # Shown only while there is a reading (tracking): empty, their fixed widths
        # would keep a long status from wrapping to the feed's width.
        self._fps_label = ttk.Label(status_row, textvariable=self.fps_var, width=8, anchor="w")
        self._latency_label = ttk.Label(status_row, textvariable=self.latency_var, width=11, anchor="w")
        self._rates_shown = False

        # Source stack from processor is 300×150; compact display for dual-eye layout
        self._tracking_display_size = (round(380 * dpi_scale), round(190 * dpi_scale))
        self._preview_dim = round(200 * dpi_scale)

        # Output visualizer fills the preview width; its height follows (see output_viz).
        self._viz_canvas_w = self._preview_dim
        self._viz_canvas_h = OutputVisualizer.height_for(self._preview_dim, dpi_scale)
        self._ROI_CANVAS_MAX_DIM = self._tracking_display_size[0] - round(16 * dpi_scale)

        # Small always-visible eye preview (left half of the image stack = processed eye image).
        _dim = self._preview_dim
        self._eye_preview_holder = tk.Frame(
            self.tracking_frame,
            width=_dim,
            height=_dim,
            bg=color("surface"),
            highlightthickness=0,
            bd=0,
        )
        # The camera preview, and below it the visualizer, centred in the eye's panel.
        self._eye_preview_holder.pack(padx=4, pady=2, anchor="center")
        self._eye_preview_holder.pack_propagate(False)
        self._eye_preview_widget = tk.Label(
            self._eye_preview_holder,
            bg=color("surface"),
            bd=0,
            highlightthickness=0,
        )
        self._eye_preview_widget.pack(fill="both", expand=True)

        # Keep the viz row at a fixed height regardless of whether the canvas, the ROI
        # placeholder message, or nothing is visible. pack_propagate(False) means children
        # can't resize the row, so showing/hiding them no longer reflows the layout.
        graph_row = ttk.Frame(self.tracking_frame, height=self._viz_canvas_h)
        graph_row.pack(fill="x", padx=4, pady=2)
        graph_row.pack_propagate(False)
        self._graph_row = graph_row
        self._output_viz = OutputVisualizer(graph_row, self._viz_canvas_w, dpi_scale)
        self.output_canvas = self._output_viz.canvas
        # Centred in the row (expand), leaving room beside it for the ROI message.
        self.output_canvas.pack(side="left", expand=True)
        self.roi_message_var = tk.StringVar(value=tr("camera.roi_prompt"))
        self.roi_message_label = ttk.Label(graph_row, textvariable=self.roi_message_var)
        self._roi_message_shown = False
        # roi_message_label is packed/unpacked dynamically in render_tick; the fixed-height
        # parent absorbs the change so nothing downstream moves.

        roi_controls = ttk.Frame(self.roi_frame)
        roi_controls.pack(fill="x", padx=8, pady=4)
        ttk.Label(roi_controls, text=tr("camera.rotation")).pack(side="left")
        self.rotation_var = tk.IntVar(value=int(self.config.rotation_angle))
        ttk.Scale(
            roi_controls,
            from_=0,
            to=360,
            variable=self.rotation_var,
            orient="horizontal",
            length=round(160 * dpi_scale),
        ).pack(side="left", padx=8)
        self.rotation_readout_var = tk.StringVar(value=str(int(self.rotation_var.get())))

        def sync_rotation_readout(*_args):
            self.rotation_readout_var.set(str(int(round(float(self.rotation_var.get())))))

        def bump_rotation(delta):
            next_val = int(round(float(self.rotation_var.get()))) + delta
            next_val = max(0, min(360, next_val))
            self.rotation_var.set(next_val)

        ttk.Button(roi_controls, text="-", width=2, command=lambda: bump_rotation(-1)).pack(side="left", padx=(4, 2))
        ttk.Label(
            roi_controls,
            textvariable=self.rotation_readout_var,
            width=6,
            anchor="center",
        ).pack(side="left", padx=2)
        ttk.Button(roi_controls, text="+", width=2, command=lambda: bump_rotation(1)).pack(side="left", padx=(2, 8))
        self.rotation_var.trace_add("write", sync_rotation_readout)
        self.padding_var = tk.BooleanVar(value=bool(self.config.gui_rotation_ui_padding))
        roi_padding_row = ttk.Frame(self.roi_frame)
        roi_padding_row.pack(fill="x", padx=8, pady=(0, 4))
        ttk.Checkbutton(
            roi_padding_row,
            text=tr("camera.widget_padding"),
            variable=self.padding_var,
        ).pack(side="left")

        # Canvas auto-resizes to the scaled padded_size in render_tick once
        # the first frame arrives. Initial size is a small placeholder ~2x
        # tracking preview so the tab doesn't open with a huge empty box.
        self.roi_canvas = tk.Canvas(
            self.roi_frame,
            width=self._ROI_CANVAS_MAX_DIM,
            height=self._ROI_CANVAS_MAX_DIM // 2,
            bg=color("surface"),
            highlightthickness=0,
        )
        self.roi_canvas.pack(padx=8, pady=4, anchor="w")
        self.roi_canvas.bind("<ButtonPress-1>", self._on_roi_mouse_down)
        self.roi_canvas.bind("<B1-Motion>", self._on_roi_mouse_drag)
        self.roi_canvas.bind("<ButtonRelease-1>", self._on_roi_mouse_up)
        self.roi_canvas.bind("<Motion>", self._on_roi_mouse_move)

        # Create viz items up-front and hide them so the canvas shows as a clean dark
        # rectangle at launch (same as its final "waiting for first frame" look), rather
        # than briefly exposing unfilled primitives when items are first created mid-run.
        self._hide_output_viz()
        return self.frame

    def _sync_mode_tab_buttons(self) -> None:
        """No-op: mode buttons moved to a global pair in eyetrackapp.py."""
        return

    def _set_roi_message_shown(self, shown: bool) -> None:
        if shown == self._roi_message_shown:
            return
        self._roi_message_shown = shown
        if shown:
            self.roi_message_label.pack(side="left", padx=10)
        else:
            self.roi_message_label.pack_forget()

    def _tk_photo_from_bgr(self, image: np.ndarray, master: tk.Misc, previous=None):
        if image is None or image.size == 0 or image.shape[0] < 1 or image.shape[1] < 1:
            return None
        try:
            if image.ndim == 2:
                rgb = cv2.cvtColor(image, cv2.COLOR_GRAY2RGB)
            elif image.ndim == 3 and image.shape[2] == 4:
                rgb = cv2.cvtColor(image, cv2.COLOR_BGRA2RGB)
            elif image.ndim == 3 and image.shape[2] == 3:
                rgb = cv2.cvtColor(image, cv2.COLOR_BGR2RGB)
            else:
                return None
            return tk_photo_from_rgb(rgb, master, previous)
        except (ValueError, TypeError, tk.TclError):
            return None

    def _hide_output_viz(self) -> None:
        self._output_viz.hide()

    def _draw_output_visualization(self, eye_info: EyeInfo) -> None:
        self._output_viz.draw(eye_info)

    def _effective_camera(self) -> "Camera":
        """The camera that actually produces frames for this widget.
        In bigscreen the secondary eye reuses the primary eye's camera;
        its own ``self.camera`` never runs (apply_camera_inputs sets
        ``run_camera_thread=False``)."""
        if self.uses_shared_capture_event and self._shared_capture_source is not None:
            return self._shared_capture_source
        return self.camera

    def _set_roi_tap(self, enabled: bool) -> None:
        """Add (or remove) this widget's roi_queue to the *effective* camera's
        extra output queues. ROI mode is now a TAP, not a reroute: the
        tracker's capture_queue keeps being fed throughout, so exiting ROI
        mode doesn't need to wake or unblock anything; the tracker has been
        running continuously. This eliminates the "one eye frozen after exit"
        race the rerouting version had.

        Preserves any pre-existing extras (e.g. the secondary eye's
        capture_queue in bigscreen), so toggling crop mode for one eye
        doesn't disturb the other eye's frame flow.
        """
        cam = self._effective_camera()
        current = list(cam._extra_output_queues)
        # Remove our roi_queue first so toggling is idempotent.
        current = [q for q in current if q is not self.roi_queue]
        if enabled:
            current.append(self.roi_queue)
        cam.set_extra_output_queues(current)

    def _set_tracking_mode(self):
        logger.info("Moving to tracking mode")
        self._set_roi_tap(False)
        self._drain_queue(self.roi_queue)
        self.in_roi_mode = False
        self.roi_frame.pack_forget()
        self.tracking_frame.pack(fill="both", expand=True)
        self._sync_mode_tab_buttons()

    def _set_roi_mode(self):
        logger.info("Moving to ROI mode")
        self._set_roi_tap(True)
        self.in_roi_mode = True
        self.tracking_frame.pack_forget()
        self.roi_frame.pack(fill="both", expand=True)
        self._sync_mode_tab_buttons()

    @staticmethod
    def _drain_queue(q: "Queue") -> None:
        try:
            while True:
                q.get_nowait()
        except Empty:
            pass

    def _save_tracking(self):
        value = self.camera_addr_var.get()
        # Render the current source identically to the initial-value population above so the
        # "no change" comparison handles UVC index 0 (which is falsy in Python) correctly.
        current_source = self.config.capture_source
        current_str = "" if current_source is None or current_source == "" else str(current_source)
        if value == current_str:
            return
        try:
            new_source = int(value)
        except ValueError:
            lower_value = value.lower()
            if value == "":
                new_source = None
            elif (
                len(value) > 5
                and "://" not in value
                and not value.startswith(("COM", "/dev", "uvc:"))
                and not lower_value.endswith((".mp4", ".avi", ".mkv", ".mov"))
            ):
                new_source = http_source_url(value)
            else:
                new_source = value

        if new_source == self.config.capture_source:
            return

        logger.info("New capture source value: %s", new_source)

        # Run the apply/restart off the Tk thread: update_eye_model_config notifies listeners
        # (including on_config_update, which stops/starts the camera), and stop() joins the
        # camera thread, which can block briefly on close/open. We don't want to freeze the GUI.
        def _apply():
            try:
                self.main_config.update_eye_model_config(self.eye_id, {"capture_source": new_source})
            except Exception as exc:
                logger.warning("Failed to apply new capture source: %s", exc)

        Thread(target=_apply, daemon=True, name=f"CameraSourceApply-{self.eye_id}").start()

    def _stop_calibration(self):
        self.ransac.calibration_start_time = None
        self._sync_calibration_toggle_button()

    def _effective_camera_status(self):
        if self.uses_shared_capture_event and self._shared_capture_source is not None:
            return self._shared_capture_source.camera_status
        return self.camera.camera_status

    def _usb_conflict(self) -> bool:
        """This eye's USB camera keeps failing to open while the other one runs."""
        return getattr(self._effective_camera(), "usb_conflict", False)

    def _psvr2_status(self) -> str:
        """The text for a PSVR2 Toolkit source without a picture, else ""."""
        key = _PSVR2_STATUS.get(getattr(self._effective_camera(), "psvr2_problem", ""))
        return tr(key) if key else ""

    def detach_shared_capture_event(self) -> None:
        if not self.uses_shared_capture_event:
            return
        ev = Event()
        self.capture_event = ev
        self.ransac.capture_event = ev
        self.uses_shared_capture_event = False
        self._shared_capture_source = None

    def _schedule_main_config_save(self) -> None:
        if self.frame is None:
            return
        top = self.frame.winfo_toplevel()
        if self._config_save_after_id is not None:
            try:
                top.after_cancel(self._config_save_after_id)
            except tk.TclError:
                pass

        def _flush():
            self._config_save_after_id = None
            self.main_config.save()

        self._config_save_after_id = top.after(450, _flush)

    def _sync_calibration_toggle_button(self) -> None:
        btn = getattr(self, "_calibration_toggle_btn", None)
        if btn is None:
            return
        if self.ransac.calibration_start_time is not None:
            text = "Stop Calibration"
        else:
            text = "Start Calibration"
        if text != self._last_calibration_btn_text:
            self._last_calibration_btn_text = text
            btn.configure(text=text)

    def _on_calibration_toggle(self) -> None:
        if self.ransac.calibration_start_time is not None:
            self._stop_calibration()
        else:
            self.recalibrate_eyes()

    def _event_to_image_xy(self, event) -> np.ndarray:
        """Convert a canvas-space Tk event to image-space coordinates. xy0/xy1
        are stored in image space so the existing rotation / clip / config-save
        math is invariant to the display scale."""
        s = self._roi_display_scale or 1.0
        return np.array((event.x / s, event.y / s))

    def _get_bbox_image(self):
        """Normalized (x0,y0,x1,y1) of the crop box in image coords, or None."""
        if self.xy0 is None or self.xy1 is None:
            return None
        return (
            min(self.xy0[X], self.xy1[X]),
            min(self.xy0[Y], self.xy1[Y]),
            max(self.xy0[X], self.xy1[X]),
            max(self.xy0[Y], self.xy1[Y]),
        )

    def _get_handle_at(self, cx, cy):
        """Return the handle id under canvas point (cx,cy), or None for empty canvas."""
        bbox = self._get_bbox_image()
        if bbox is None:
            return None
        s = self._roi_display_scale or 1.0
        tol = round(self._dpi_scale * 10)
        x0, y0, x1, y1 = (v * s for v in bbox)

        def near(ax, ay):
            return abs(cx - ax) <= tol and abs(cy - ay) <= tol

        if near(x0, y0):
            return "tl"
        if near(x1, y0):
            return "tr"
        if near(x0, y1):
            return "bl"
        if near(x1, y1):
            return "br"
        if abs(cy - y0) <= tol and x0 - tol <= cx <= x1 + tol:
            return "t"
        if abs(cy - y1) <= tol and x0 - tol <= cx <= x1 + tol:
            return "b"
        if abs(cx - x0) <= tol and y0 - tol <= cy <= y1 + tol:
            return "l"
        if abs(cx - x1) <= tol and y0 - tol <= cy <= y1 + tol:
            return "r"
        return None

    def _on_roi_mouse_down(self, event):
        self.hover_pos = None
        self.is_mouse_up = False
        handle = self._get_handle_at(event.x, event.y)
        if handle is not None:
            self._drag_handle = handle
            bbox = self._get_bbox_image()
            x0, y0, x1, y1 = bbox
            if handle == "tl":
                self._resize_anchor = np.array([x1, y1])
            elif handle == "tr":
                self._resize_anchor = np.array([x0, y1])
            elif handle == "bl":
                self._resize_anchor = np.array([x1, y0])
            elif handle == "br":
                self._resize_anchor = np.array([x0, y0])
            elif handle == "t":
                self._resize_edge_state = (x0, x1, y1)
            elif handle == "b":
                self._resize_edge_state = (x0, x1, y0)
            elif handle == "l":
                self._resize_edge_state = (y0, y1, x1)
            elif handle == "r":
                self._resize_edge_state = (y0, y1, x0)
        else:
            self._drag_handle = "new"
            self._resize_anchor = None
            self._resize_edge_state = None
            self.xy0 = self._event_to_image_xy(event)
            self.xy1 = self.xy0.copy()
            self._cartesian_to_polar()

    def _on_roi_mouse_drag(self, event):
        self.hover_pos = None
        pos = self._event_to_image_xy(event)
        h = self._drag_handle
        if h == "new":
            self.xy1 = pos
        elif h in ("tl", "tr", "bl", "br"):
            self.xy0 = self._resize_anchor.copy()
            self.xy1 = pos
        elif h == "t":
            a0, a1, y_fixed = self._resize_edge_state
            self.xy0 = np.array([a0, pos[Y]])
            self.xy1 = np.array([a1, y_fixed])
        elif h == "b":
            a0, a1, y_fixed = self._resize_edge_state
            self.xy0 = np.array([a0, y_fixed])
            self.xy1 = np.array([a1, pos[Y]])
        elif h == "l":
            a0, a1, x_fixed = self._resize_edge_state
            self.xy0 = np.array([pos[X], a0])
            self.xy1 = np.array([x_fixed, a1])
        elif h == "r":
            a0, a1, x_fixed = self._resize_edge_state
            self.xy0 = np.array([x_fixed, a0])
            self.xy1 = np.array([pos[X], a1])
        self._cartesian_to_polar()

    def _save_roi(self):
        """Clip xy0/xy1 to valid image area and persist to config."""
        if self.xy0 is None or self.clip_pos is None or self.clip_size is None:
            return
        self.xy0 = np.clip(self.xy0, self.clip_pos, self.clip_pos + self.clip_size)
        self.xy1 = np.clip(self.xy1, self.clip_pos, self.clip_pos + self.clip_size)
        self._cartesian_to_polar()
        if all(abs(self.xy0 - self.xy1) != 0):
            xy0, xy1 = self._polar_to_cartesian_at_angle(0)
            # Cast to int: cv2.warpAffine needs integer (w,h); floats raise and
            # are swallowed by the broad except, freezing the preview.
            roi_xy = (np.minimum(xy0, xy1) - self.img_pos).astype(int).tolist()
            roi_wh = np.abs(xy0 - xy1).astype(int).tolist()
            self.config.roi_window_x, self.config.roi_window_y = roi_xy
            self.config.roi_window_w, self.config.roi_window_h = roi_wh
            self._schedule_main_config_save()

    def _on_roi_mouse_up(self, event):
        self.is_mouse_up = True
        if self._drag_handle == "new":
            self.xy1 = self._event_to_image_xy(event)
        self._save_roi()

    def _on_roi_mouse_move(self, event):
        if not self.is_mouse_up:
            return
        self.hover_pos = self._event_to_image_xy(event)
        if self.padded_size is not None and any(self.hover_pos > self.padded_size):
            self.hover_pos = None
        handle = self._get_handle_at(event.x, event.y)
        cursors = {
            "tl": "top_left_corner",
            "tr": "top_right_corner",
            "bl": "bottom_left_corner",
            "br": "bottom_right_corner",
            "t": "sb_v_double_arrow",
            "b": "sb_v_double_arrow",
            "l": "sb_h_double_arrow",
            "r": "sb_h_double_arrow",
        }
        self.roi_canvas.configure(cursor=cursors.get(handle, "crosshair"))

    def clear_crop(self):
        """Reset the crop box for this eye."""
        self.xy0 = None
        self.xy1 = None
        self.cr = None
        self.ca = None
        self.roi_size = None
        self.config.roi_window_x = 0
        self.config.roi_window_y = 0
        self.config.roi_window_w = 0
        self.config.roi_window_h = 0
        self._schedule_main_config_save()

    def _format_fps(self, fps):
        return f"{round(fps)} FPS"

    def _format_latency(self, latency_ms):
        # Tracking pipeline can be sub-ms when algos are light, so show one
        # decimal under 10ms and round above; that keeps the readout honest.
        if latency_ms < 10.0:
            return f"{latency_ms:.1f} ms lat"
        return f"{latency_ms:.0f} ms lat"

    def _cartesian_to_polar(self):
        # roi_image_center is None until the first ROI-mode frame populates it
        # in render_tick. In bigscreen mode the right eye widget can stay None
        # past the first user click (shared-camera roi_queue ordering), so a
        # drag in that window used to crash with `float - NoneType`. Defer the
        # conversion to the next event with a valid center.
        if self.xy0 is None or self.xy1 is None or self.roi_image_center is None:
            return
        roi_center = (self.xy0 + self.xy1) / 2 - self.roi_image_center
        self.cr = np.linalg.norm(roi_center)
        self.ca = math.atan2(roi_center[Y], roi_center[X]) + math.radians(self.config.rotation_angle)
        self.roi_size = np.abs(self.xy1 - self.xy0)

    def _polar_to_cartesian_at_angle(self, rotation_angle_radians):
        if self.cr is None or self.ca is None or self.roi_size is None or self.roi_image_center is None:
            return (None, None)
        ca = self.ca - rotation_angle_radians
        cx = math.cos(ca) * self.cr + self.roi_image_center[X]
        cy = math.sin(ca) * self.cr + self.roi_image_center[Y]
        roi_pos = np.array((int(cx), int(cy))) - self.roi_size // 2
        return (roi_pos, roi_pos + self.roi_size)

    def _polar_to_cartesian(self):
        if not (self.cr is None or self.ca is None or self.roi_size is None):
            (self.xy0), (self.xy1) = self._polar_to_cartesian_at_angle(math.radians(self.config.rotation_angle))

    def started(self):
        return not self.cancellation_event.is_set()

    def start(self, run_camera_thread: bool = True):
        with self._start_lock:
            # If we're already running, bail
            if not self.cancellation_event.is_set():
                return
            self._start_generation += 1
            generation = self._start_generation
            self._run_camera_thread = run_camera_thread
            self._stale_threads = [t for t in self._stale_threads if t.is_alive()]
            stale = list(self._stale_threads)
            if not stale:
                self._start_threads(run_camera_thread)
                return
        # A worker from the previous run is still alive. Camera and EyeProcessor
        # read self.cancellation_event on every loop, so clearing it now would
        # un-cancel that worker and leave two run() loops sharing
        # self.cv2_camera. Wait for it off the GUI thread, then start.
        logger.warning(
            "Previous %s worker still running; deferring start until it exits",
            self.eye_id,
        )
        Thread(
            target=self._start_after_stale_exit,
            args=(stale, generation, run_camera_thread),
            daemon=True,
        ).start()

    def _start_threads(self, run_camera_thread: bool):
        # Caller holds _start_lock.
        self.cancellation_event.clear()
        self.tracking_thread = Thread(target=self.ransac.run)
        self.tracking_thread.start()
        if run_camera_thread:
            self.camera_thread = Thread(target=self.camera.run)
            self.camera_thread.start()
        else:
            self.camera_thread = None

    def _start_after_stale_exit(self, stale, generation, run_camera_thread):
        for t in stale:
            t.join()
        with self._start_lock:
            self._stale_threads = [t for t in self._stale_threads if t.is_alive()]
            # Superseded by a later start(), or stop() was requested meanwhile.
            if generation != self._start_generation or not self.cancellation_event.is_set():
                return
            self._start_threads(run_camera_thread)

    def request_stop(self):
        """Signal camera/tracking workers without waiting for native I/O.

        Network VideoCapture calls cannot be interrupted reliably on every
        OpenCV/FFmpeg build.  Keeping signalling separate lets application
        shutdown cancel both eyes before it waits for either one.
        """
        with self._start_lock:
            # Cancel any start() still waiting on a previous run's worker.
            self._start_generation += 1
        self.detach_shared_capture_event()
        self.camera.set_extra_output_queues([])
        self.cancellation_event.set()
        # Wake processors that may be waiting for the next captured frame.
        self.capture_event.set()

    def stop(self, join_timeout: float = 5.0, warn_if_alive: bool = True):
        self.request_stop()
        deadline = time.monotonic() + max(0.0, join_timeout)
        if self.tracking_thread is not None:
            self.tracking_thread.join(timeout=max(0.0, deadline - time.monotonic()))
            if self.tracking_thread.is_alive():
                if warn_if_alive:
                    logger.warning("Tracking thread (%s) did not exit within timeout", self.eye_id)
                self._remember_stale_thread(self.tracking_thread)
            self.tracking_thread = None
        if self.camera_thread is not None:
            self.camera_thread.join(timeout=max(0.0, deadline - time.monotonic()))
            if self.camera_thread.is_alive():
                if warn_if_alive:
                    logger.warning("Camera thread (%s) did not exit within timeout", self.eye_id)
                self._remember_stale_thread(self.camera_thread)
            self.camera_thread = None

    def _remember_stale_thread(self, thread: Thread) -> None:
        # Still cancelled; it exits once its blocking call returns. Until then
        # start() must not clear the shared cancellation_event.
        with self._start_lock:
            self._stale_threads.append(thread)

    def on_config_update(self, data):
        if not set(self.config.model_fields.keys()).intersection(data.keys()):
            return
        if not self.started():
            self.stop()
            self.start()
            return
        run_camera_thread = self._run_camera_thread
        shared_source = self._shared_capture_source if self.uses_shared_capture_event else None
        if (
            shared_source is not None
            and "capture_source" in data
            and self.config.capture_source != shared_source.config.capture_source
        ):
            shared_source.remove_extra_output_queue(self.capture_queue)
            shared_source = None
            run_camera_thread = True
        shared_event = self.capture_event
        extra_queues = list(self.camera._extra_output_queues)
        self.stop()
        if shared_source is not None:
            self.capture_event = shared_event
            self.ransac.capture_event = shared_event
            self.uses_shared_capture_event = True
            self._shared_capture_source = shared_source
        self.camera.set_extra_output_queues(extra_queues)
        self.start(run_camera_thread=run_camera_thread)

    def calibrating(self) -> bool:
        """A calibration run of any kind has this eye following its dots."""
        return (
            calibration_state.var.overlay_run is not None
            or self.ransac.calibration_start_time is not None
            or bool(getattr(self.ransac, "_ellipse_collect_active", False))
        )

    def recenter_eyes(self):
        """Make where the eyes look now the centre (both eyes, see
        calibration_state.request_recenter). Also the in-VR OSC trigger."""
        if self.calibrating():
            # The eyes are on a dot, not straight ahead.
            logger.info("Recenter ignored: a calibration is running.")
            return
        calibration_state.request_recenter(self.settings)

    def recalibrate_eyes(self):
        self.ransac.cal.xs = []
        self.ransac.cal.ys = []
        self.ransac.cal.fitted = False
        self.ransac.calibration_start_time = time.time()
        PlaySound(resource_path("assets/audio/start.wav"), SND_FILENAME | SND_ASYNC)
        if current_thread() is main_thread():
            self._sync_calibration_toggle_button()

    def osc_recenter_eyes(self, osc_message: OSCMessage):
        if not isinstance(osc_message.data, bool):
            return  # just incase we get anything other than bool

        if osc_message.data:
            self.recenter_eyes()

    def render_tick(self):
        changed = False

        # The capture thread rebound our uvc:name@address source to a fresh device
        # address (camera replugged into a different USB port) and rewrote
        # config.capture_source in place. Persist it to disk here (on the GUI
        # thread, debounced, and only once frames are confirmed flowing) so the
        # rebind survives restarts without the user re-selecting anything.
        if getattr(self.camera, "uvc_rebind_pending", False) and self.camera.camera_status == CameraState.CONNECTED:
            self.camera.uvc_rebind_pending = False
            addr_var = getattr(self, "camera_addr_var", None)
            new_source = self.config.capture_source
            if addr_var is not None and new_source:
                addr_var.set(str(new_source))
            # The main window builds widgets without camera_addr_var; its own
            # source comboboxes must hear about the new address too.
            if self.on_capture_source_rebound is not None and new_source:
                try:
                    self.on_capture_source_rebound(self.eye_id, new_source)
                except Exception:
                    logger.exception("Capture source rebind listener failed")
            self._schedule_main_config_save()
            logger.info(
                "Persisted auto-rebound capture source for %s: %s",
                self.eye_id,
                new_source,
            )

        if self.config.rotation_angle != int(self.rotation_var.get()):
            self.config.rotation_angle = int(self.rotation_var.get())
            changed = True
            self.cartesian_needs_update = True

        if self.config.gui_rotation_ui_padding != bool(self.padding_var.get()):
            self.config.gui_rotation_ui_padding = bool(self.padding_var.get())
            changed = True
            self.cartesian_needs_update = True

        if changed:
            self._schedule_main_config_save()

        needs_roi_set = self.config.roi_window_h <= 0 or self.config.roi_window_w <= 0

        mode_readout = ""
        fps_readout = ""
        latency_readout = ""
        if self.config.capture_source is None or self.config.capture_source == "":
            mode_readout = tr("camera.status_no_camera")
            self._set_roi_message_shown(False)
            # Don't pack_forget the canvas: the fixed-height graph_row absorbs size
            # changes but the canvas would still briefly vanish and reappear, which
            # reads as "the widget is moving" when it's not. Hide its viz contents
            # instead so the area stays reserved and visually stable.
            self._hide_output_viz()
        elif is_quest_source(self.config.capture_source):
            connected = self._effective_camera_status() == CameraState.CONNECTED
            settings = self.main_config.settings
            if not (settings.gui_NEXT or settings.gui_NEXT_BSB):
                mode_readout = tr("camera.status_quest_needs_next")
            elif connected and quest_next.model_mismatch:
                mode_readout = tr("camera.status_quest_model")
            else:
                mode_readout = tr("camera.status_quest_tracking" if connected else "camera.status_quest_waiting")
            self._set_roi_message_shown(False)
            if not connected:
                self._hide_output_viz()
        elif self._effective_camera_status() == CameraState.CONNECTING:
            if is_frame_capture_source(self.config.capture_source) and frame_eye_service.waiting:
                mode_readout = tr("camera.status_frame_waiting")
            elif self._usb_conflict():
                mode_readout = tr("camera.status_usb_conflict")
            else:
                mode_readout = tr("camera.status_connecting")
        elif self._effective_camera_status() == CameraState.DISCONNECTED:
            if is_frame_capture_source(self.config.capture_source) and frame_eye_service.eye_tracking_off:
                mode_readout = tr("camera.status_frame_eye_tracking_off")
            elif is_frame_capture_source(self.config.capture_source) and frame_eye_service.not_ready:
                mode_readout = tr("camera.status_frame_not_ready")
            elif psvr2_status := self._psvr2_status():
                mode_readout = psvr2_status
            elif self._usb_conflict():
                mode_readout = tr("camera.status_usb_conflict")
            else:
                mode_readout = tr("camera.status_reconnecting")
        elif needs_roi_set:
            mode_readout = tr("camera.status_awaiting_crop")
        elif self.ransac.calibration_start_time is not None:
            mode_readout = tr("camera.status_calibration")
        else:
            mode_readout = ""  # tracking: the FPS and latency say it all
            fps_readout = self._format_fps(self.ransac.output_fps)
            latency_readout = self._format_latency(self.ransac.output_latency_ms)

        if mode_readout != self._last_mode_readout:
            self._last_mode_readout = mode_readout
            self.mode_var.set(mode_readout)
        if fps_readout != self._last_fps_readout:
            self._last_fps_readout = fps_readout
            self.fps_var.set(fps_readout)
        if latency_readout != self._last_latency_readout:
            self._last_latency_readout = latency_readout
            self.latency_var.set(latency_readout)
        # Only what has something to say: no empty label leaves a gap.
        if bool(mode_readout) != self._mode_shown:
            self._mode_shown = bool(mode_readout)
            if self._mode_shown:
                self._mode_label.pack(side="left", before=self._fps_label if self._rates_shown else None)
            else:
                self._mode_label.pack_forget()
        rates = bool(fps_readout or latency_readout)
        if rates != self._rates_shown:
            self._rates_shown = rates
            for label in (self._fps_label, self._latency_label):
                if rates:
                    # The first shown item needs no gap before it.
                    first = label is self._fps_label and not self._mode_shown
                    label.pack(side="left", padx=(0 if first else 4, 0))
                else:
                    label.pack_forget()

        self._sync_calibration_toggle_button()

        if self.in_roi_mode:
            # Drain to latest frame: tracking thread does not consume capture_queue in ROI mode, but it was
            # still calling capture_event.set() every loop while capture_queue stayed empty, flooding this queue.
            # Single try/except cuts ~one Empty-throw per drained frame vs. the nested form.
            maybe_image = None
            try:
                while True:
                    maybe_image = self.roi_queue.get_nowait()
            except Empty:
                pass
            try:
                if maybe_image:
                    image = maybe_image[0]

                    img_h, img_w = image.shape[:2]

                    hyp = math.ceil((img_w**2 + img_h**2) ** 0.5)
                    rotation_matrix = cv2.getRotationMatrix2D(((img_w / 2), (img_h / 2)), self.config.rotation_angle, 1)

                    x_coords, y_coords = np.matmul(
                        rotation_matrix,
                        np.transpose(
                            [
                                [0, 0, 1],
                                [img_w, 0, 1],
                                [0, img_h, 1],
                                [img_w, img_h, 1],
                            ]
                        ),
                    )

                    self.clip_size = np.array(
                        [
                            math.ceil(max(x_coords) - min(x_coords)),
                            math.ceil(max(y_coords) - min(y_coords)),
                        ]
                    )
                    if self.config.gui_rotation_ui_padding:
                        self.padded_size = np.array([hyp, hyp])

                    else:
                        self.padded_size = self.clip_size

                    self.img_pos = ((self.padded_size - (img_w, img_h)) / 2).astype(np.int32)

                    self.clip_pos = ((self.padded_size - self.clip_size) / 2).astype(np.int32)

                    self.roi_image_center = self.padded_size / 2

                    # deferred to after roi_image_center is updated
                    if self.cartesian_needs_update:
                        self._polar_to_cartesian()
                        self.cartesian_needs_update = False

                    pad_matrix = np.float32(
                        [
                            [1, 0, self.img_pos[X]],
                            [0, 1, self.img_pos[Y]],
                            [0, 0, 1],
                        ]
                    )
                    rotation_matrix_padded = cv2.getRotationMatrix2D(
                        self.roi_image_center, self.config.rotation_angle, 1
                    )
                    matrix = np.matmul(rotation_matrix_padded, pad_matrix)

                    image = cv2.warpAffine(
                        image,
                        matrix,
                        self.padded_size,
                        borderMode=cv2.BORDER_CONSTANT,
                        borderValue=(128, 128, 128),
                    )

                    # Fit the (possibly large) warped image into the compact
                    # ROI canvas. Scale uniformly so longest side == cap,
                    # upscaling small cameras to fill the preview area.
                    # xy0/xy1 stay in image coords; only displayed pixels scale.
                    ps_img = tuple(int(x) for x in self.padded_size)
                    max_dim = max(ps_img) if max(ps_img) > 0 else 1
                    scale = self._ROI_CANVAS_MAX_DIM / max_dim
                    canvas_size = (
                        max(1, int(round(ps_img[0] * scale))),
                        max(1, int(round(ps_img[1] * scale))),
                    )
                    if scale != 1.0:
                        interp = cv2.INTER_AREA if scale < 1.0 else cv2.INTER_LINEAR
                        image = cv2.resize(image, canvas_size, interpolation=interp)
                    self._roi_display_scale = scale

                    maybe_image = (image, *maybe_image[1:])

                    if self._last_roi_padded_size != canvas_size:
                        self.roi_canvas.delete("all")
                        self._roi_canvas_image_id = None
                        self._last_roi_padded_size = canvas_size
                        self.roi_canvas.configure(width=canvas_size[0], height=canvas_size[1])
                    else:
                        self.roi_canvas.delete(self._roi_overlay_tag)

                    photo = self._tk_photo_from_bgr(maybe_image[0], self.roi_canvas, self._roi_photo)
                    if photo is not None and (photo is not self._roi_photo or self._roi_canvas_image_id is None):
                        self._roi_photo = photo
                        if self._roi_canvas_image_id is None:
                            self._roi_canvas_image_id = self.roi_canvas.create_image(
                                0, 0, image=self._roi_photo, anchor="nw"
                            )
                        else:
                            self.roi_canvas.itemconfigure(self._roi_canvas_image_id, image=self._roi_photo)

                    if self.xy0 is None or self.xy1 is None:
                        # roi_window rotates around roi center, we rotate around image center
                        roi_window_pos = (
                            self.config.roi_window_x,
                            self.config.roi_window_y,
                        )
                        roi_window_size = (
                            self.config.roi_window_w,
                            self.config.roi_window_h,
                        )
                        self.xy0 = roi_window_pos + self.img_pos
                        self.xy1 = self.xy0 + roi_window_size
                        self._cartesian_to_polar()
                        self.ca -= math.radians(self.config.rotation_angle)
                        self._polar_to_cartesian()

                    # xy0/xy1/hover_pos are in image coords; multiply by
                    # _roi_display_scale to land on canvas pixels.
                    s = self._roi_display_scale
                    if self.xy0 is not None and self.xy1 is not None:
                        bx0 = int(min(self.xy0[X], self.xy1[X]) * s)
                        by0 = int(min(self.xy0[Y], self.xy1[Y]) * s)
                        bx1 = int(max(self.xy0[X], self.xy1[X]) * s)
                        by1 = int(max(self.xy0[Y], self.xy1[Y]) * s)
                        self.roi_canvas.create_rectangle(
                            bx0,
                            by0,
                            bx1,
                            by1,
                            outline="#7f78ff",
                            tags=self._roi_overlay_tag,
                        )
                        # draw resize handles at corners and edge midpoints
                        hr = max(3, round(4 * self._dpi_scale))
                        mx, my = (bx0 + bx1) // 2, (by0 + by1) // 2
                        for hx, hy in [
                            (bx0, by0),
                            (bx1, by0),
                            (bx0, by1),
                            (bx1, by1),
                            (mx, by0),
                            (mx, by1),
                            (bx0, my),
                            (bx1, my),
                        ]:
                            self.roi_canvas.create_rectangle(
                                hx - hr,
                                hy - hr,
                                hx + hr,
                                hy + hr,
                                outline="#ffffff",
                                fill="#7f78ff",
                                tags=self._roi_overlay_tag,
                            )
                    if self.is_mouse_up and self.hover_pos is not None:
                        hx = int(self.hover_pos[X] * s)
                        hy = int(self.hover_pos[Y] * s)
                        self.roi_canvas.create_line(
                            hx,
                            0,
                            hx,
                            canvas_size[1],
                            fill="#ffffff",
                            tags=self._roi_overlay_tag,
                        )
                        self.roi_canvas.create_line(
                            0,
                            hy,
                            canvas_size[0],
                            hy,
                            fill="#ffffff",
                            tags=self._roi_overlay_tag,
                        )
            finally:
                # Pace the capture thread to the GUI tick; only the ROI branch should signal while in ROI mode.
                self.capture_event.set()
        else:
            if needs_roi_set and not is_quest_source(self.config.capture_source):
                # Keep the canvas mapped (fixed-height row, no layout shift). Hide its
                # viz contents and show the hint label next to it.
                self._hide_output_viz()
                self._set_roi_message_shown(True)
                return
            self._set_roi_message_shown(False)
            latest = None
            try:
                while True:
                    latest = self.image_queue.get_nowait()
            except Empty:
                pass
            if latest is not None:
                (maybe_image, eye_info) = latest

                # Always update the small eye preview (left half = processed eye image).
                _dim = self._preview_dim
                _eye_img = maybe_image[:, : maybe_image.shape[1] // 2] if maybe_image.ndim == 2 else maybe_image
                _interp = cv2.INTER_AREA if _eye_img.shape[0] > _dim else cv2.INTER_LINEAR
                _preview = cv2.resize(_eye_img, (_dim, _dim), interpolation=_interp)
                _preview_photo = self._tk_photo_from_bgr(_preview, self._eye_preview_widget, self._eye_preview_photo)
                if _preview_photo is not None and _preview_photo is not self._eye_preview_photo:
                    self._eye_preview_photo = _preview_photo
                    self._eye_preview_widget.configure(image=self._eye_preview_photo)

                self._draw_output_visualization(eye_info)
