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
from queue import Empty

import cv2

from config import EyeTrackConfig
from eye import EyeId
from utils.img_utils import tk_photo_from_rgb
from localization import tr
from output_viz import OutputVisualizer

from settings.base_settings import BaseSettingsWidget
from settings.modules.advanced_tracking_algo_settings_module import (
    AdvancedTrackingAlgoSettingsModule,
)
from settings.modules.blink_algo_module import BlinkAlgoSettingsModule
from settings.modules.next_crop_module import NextCropModule
from settings.modules.tracking_algorithm_module import TrackingAlgorithmModule
from ui_theme import color
from utils import gaze_preview
from utils.tooltips import attach_tooltip

logger = logging.getLogger(__name__)


class AlgoSettingsWidget(BaseSettingsWidget):
    def __init__(self, widget_id: EyeId, main_config: EyeTrackConfig):
        settings_modules = [
            TrackingAlgorithmModule,
            BlinkAlgoSettingsModule,
            NextCropModule,
            AdvancedTrackingAlgoSettingsModule,
        ]
        super().__init__(widget_id, main_config, settings_modules)
        self._eye_widgets = []
        self._preview_labels: list[tk.Label] = []
        self._preview_photos: list = []
        self._preview_viz: list[OutputVisualizer] = []
        self._preview_dim = 120
        self._dpi_scale = 1.0
        self._preview_btn_text: tk.StringVar | None = None

    def advanced_module_types(self) -> tuple:
        return (AdvancedTrackingAlgoSettingsModule, NextCropModule)

    def build(self, parent, eye_widgets=None, dpi_scale=1.0) -> ttk.Frame:
        # Sort so Left Eye always appears first (left column).
        self._eye_widgets = sorted(
            eye_widgets or [],
            key=lambda e: 0 if e.eye_id == EyeId.LEFT else 1,
        )
        self._dpi_scale = dpi_scale
        self._preview_dim = round(120 * dpi_scale)

        self.frame = ttk.Frame(parent)
        self._crop_module = next(m for m in self.initialized_modules if isinstance(m, NextCropModule))
        self._crop_module.eye_widgets = self._eye_widgets
        self._crop_module.dpi_scale = dpi_scale
        self._build_module_sections()

        if self._eye_widgets:
            self._build_eye_preview_section()

        # After the previews: the Blink box remembers what follows it.
        self._wire_blink_visibility()

        return self.frame

    def advanced_title(self) -> str:
        return tr("algo_widget.advanced_popup_title")

    # ------------------------------------------------------------------
    # Tracker-dependent eyelid controls
    # ------------------------------------------------------------------

    def _wire_blink_visibility(self):
        """Show each eyelid control only under the trackers it applies to.

        The Blink Algorithm box only holds Redo Eyelid Calib, which restarts the
        LEAP lid calibration: shown under LEAP. The NEXT Lid checkbox (Advanced)
        is for the pupil trackers: hidden under NEXT and LEAP, which read their
        own lids. Hidden widgets stay built, so saving is unaffected."""
        algo_mod = next((m for m in self.initialized_modules if isinstance(m, TrackingAlgorithmModule)), None)
        blink_mod = next((m for m in self.initialized_modules if isinstance(m, BlinkAlgoSettingsModule)), None)
        if algo_mod is None or blink_mod is None:
            return
        section = self._module_sections.get(id(blink_mod))
        next_lid_cb = blink_mod.next_lid_checkbox
        # Whatever follows the box on the page, so it comes back in the same spot.
        slaves = self.frame.pack_slaves()
        idx = slaves.index(section) if section in slaves else -1
        anchor = slaves[idx + 1] if 0 <= idx < len(slaves) - 1 else None

        def _update(*_):
            algo = algo_mod.selected_algo.get()
            if section is not None:
                shown = section.winfo_manager() != ""
                if algo == "leap" and not shown:
                    opts = {"fill": "x", "padx": 8, "pady": 6, "anchor": "n"}
                    if anchor is not None:
                        opts["before"] = anchor
                    section.pack(**opts)
                elif algo != "leap" and shown:
                    section.pack_forget()
            if next_lid_cb is not None:
                if algo in ("next", "leap"):
                    next_lid_cb.grid_remove()
                else:
                    next_lid_cb.grid()

        algo_mod.selected_algo.trace_add("write", _update)
        _update()

    # ------------------------------------------------------------------
    # Eye preview section
    # ------------------------------------------------------------------

    def _build_eye_preview_section(self):
        dim = self._preview_dim
        section = ttk.LabelFrame(self.frame, text=tr("algo_widget.eye_preview"))
        section.pack(fill="x", padx=8, pady=6, anchor="n")
        row = ttk.Frame(section)
        row.pack(fill="x", pady=(4, 10))

        self._preview_labels = []
        self._preview_photos = []
        self._preview_viz = []

        for index, eye in enumerate(self._eye_widgets):
            row.columnconfigure(index, weight=1, uniform="eye")
            col = ttk.Frame(row)
            col.grid(row=0, column=index, sticky="nw", padx=8)
            label_text = tr("algo_widget.left_eye") if eye.eye_id == EyeId.LEFT else tr("algo_widget.right_eye")
            ttk.Label(col, text=label_text, style="Section.TLabel").pack(anchor="w", pady=(0, 6))
            pair = ttk.Frame(col)
            pair.pack(anchor="w")
            holder = tk.Frame(pair, width=dim, height=dim, bg=color("surface"), bd=0, highlightthickness=0)
            holder.pack(side="left")
            holder.pack_propagate(False)
            lbl = tk.Label(holder, bg=color("surface"), bd=0, highlightthickness=0)
            lbl.pack(fill="both", expand=True)
            # Same tracking output view as the main page, scaled down beside the preview.
            viz = OutputVisualizer(pair, dim, self._dpi_scale)
            viz.canvas.pack(side="left", anchor="n", padx=(6, 0))
            viz.hide()
            self._preview_labels.append(lbl)
            self._preview_photos.append(None)
            self._preview_viz.append(viz)

        # Shows the output gaze live in the headset, over a reference dot,
        # so tracking and calibration can be checked without VRChat.
        self._preview_btn_text = tk.StringVar(value=tr("tracking.preview_btn"))
        preview_btn = ttk.Button(section, textvariable=self._preview_btn_text, command=self._on_gaze_preview_toggle)
        preview_btn.pack(padx=8, pady=(0, 4), anchor="w")
        attach_tooltip(preview_btn, tr("tracking.preview_btn_tip"))

    def _on_gaze_preview_toggle(self):
        from overlay_calibration import gaze_preview_overlay, stop_gaze_preview

        if gaze_preview.is_running():
            stop_gaze_preview()
        else:
            gaze_preview_overlay(self.main_config.settings, notify=True)

    def _sync_gaze_preview_button(self):
        if self._preview_btn_text is None:
            return
        text = tr("tracking.stop_preview") if gaze_preview.is_running() else tr("tracking.preview_btn")
        if self._preview_btn_text.get() != text:
            self._preview_btn_text.set(text)

    def render_tick(self):
        super().render_tick()  # throttled settings validation (0.2 s)
        if self.frame.winfo_viewable():
            self._update_eye_previews()
        self._crop_module.render_tick()
        self._sync_gaze_preview_button()

    def _update_eye_previews(self):
        if not self._preview_labels:
            return
        dim = self._preview_dim
        for i, eye in enumerate(self._eye_widgets):
            lbl = self._preview_labels[i]
            frame = eye_info = None
            try:
                while True:
                    item = eye.image_queue.get_nowait()
                    frame = item[0]
                    eye_info = item[1] if len(item) > 1 else None
            except Empty:
                pass
            if frame is None:
                continue
            if eye_info is not None:
                try:
                    self._preview_viz[i].draw(eye_info)
                except Exception:
                    logger.debug("Preview overlay draw failed", exc_info=True)
            try:
                if frame.ndim == 2:
                    half_w = frame.shape[1] // 2
                    eye_img = frame[:, :half_w]
                else:
                    eye_img = frame

                interp = cv2.INTER_AREA if eye_img.shape[0] > dim else cv2.INTER_LINEAR
                preview = cv2.resize(eye_img, (dim, dim), interpolation=interp)

                if preview.ndim == 2:
                    rgb = cv2.cvtColor(preview, cv2.COLOR_GRAY2RGB)
                elif preview.shape[2] == 3:
                    rgb = cv2.cvtColor(preview, cv2.COLOR_BGR2RGB)
                else:
                    rgb = cv2.cvtColor(preview, cv2.COLOR_BGRA2RGB)

                previous = self._preview_photos[i]
                photo = tk_photo_from_rgb(rgb, lbl, previous)
                if photo is not previous:
                    self._preview_photos[i] = photo
                    lbl.configure(image=photo)
            except Exception:
                logger.debug("Preview update failed", exc_info=True)
