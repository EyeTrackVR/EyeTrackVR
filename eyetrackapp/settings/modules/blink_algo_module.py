import logging
from pydantic import field_validator

from config import DEFAULT_LID_CLOSE_THRESHOLD, DEFAULT_LID_WIDEN_THRESHOLD
from settings.modules.base_module import BaseSettingsModule, BaseValidationModel
import tkinter as tk
from tkinter import ttk

from settings.modules.common_field_validators import finite_float
from utils.runtime_state import get_value as _get_runtime_value
from utils.tooltips import attach_tooltip
from next_processing import remap_leap_lid_openness
from localization import tr
from ui_theme import color

logger = logging.getLogger(__name__)


class BlinkAlgoSettingsValidationModel(BaseValidationModel):
    gui_BLINK: bool
    gui_IBO: bool
    gui_LEAP_lid: bool
    calibration_duration: int
    leap_lid_close_threshold_left: float
    leap_lid_close_threshold_right: float
    leap_lid_widen_threshold_left: float
    leap_lid_widen_threshold_right: float
    leap_lid_min_calibration_span: float
    leap_calibration_duration: int

    @field_validator(
        "leap_lid_close_threshold_left",
        "leap_lid_close_threshold_right",
        "leap_lid_widen_threshold_left",
        "leap_lid_widen_threshold_right",
        "leap_lid_min_calibration_span",
        mode="before",
    )
    @classmethod
    def _coerce_leap_lid_threshold(cls, v):
        return finite_float(v)


# Canvas geometry for the threshold visualizer.
_VIZ_W = 280
_VIZ_H = 36
_VIZ_PAD = 4
# Draggable range: extends beyond the 0–1 output clip so thresholds can be
# pushed into the overshoot region when needed (e.g. forcing always-open).
_VIZ_RANGE_MIN = -0.3
_VIZ_RANGE_MAX = 1.3
# Min gap between close and widen so the remap range never collapses to 0.
_VIZ_MIN_GAP = 0.02
# EyeId int values used by eye_processor when publishing raw lid samples.
_EYE_ID_RIGHT = 0
_EYE_ID_LEFT = 1


class BlinkAlgoSettingsModule(BaseSettingsModule):
    def __init__(self, config, widget_id, **kwargs):
        super().__init__(config=config, widget_id=widget_id, **kwargs)
        self.validation_model = BlinkAlgoSettingsValidationModel
        # The settings widget passes the full EyeTrackConfig as `settings`;
        # we need it to bump per-eye recalibration counters from the Redo button.
        self._main_config = kwargs.get("settings")

        self.gui_BLINK = f"-BLINK{widget_id}-"
        self.gui_IBO = f"-IBO{widget_id}-"
        self.gui_LEAP_lid = f"-LEAPLID{widget_id}-"
        self.calibration_duration = f"-CALIBRATIONDURATION{widget_id}-"
        self.leap_lid_close_threshold_left = f"-LEAPLIDCLOSELEFT{widget_id}-"
        self.leap_lid_close_threshold_right = f"-LEAPLIDCLOSERIGHT{widget_id}-"
        self.leap_lid_widen_threshold_left = f"-LEAPLIDWIDENLEFT{widget_id}-"
        self.leap_lid_widen_threshold_right = f"-LEAPLIDWIDENRIGHT{widget_id}-"
        self.leap_lid_min_calibration_span = f"-LEAPLIDMINCALSPAN{widget_id}-"
        self.leap_calibration_duration = f"-LEAPCALIBRATION{widget_id}-"

        # Tracks the marker currently being dragged: (canvas, "close" | "widen").
        self._viz_drag = None
        # Per-canvas state polled by _tick_viz to redraw + update readouts.
        # Items: (canvas, eye_id, close_var, widen_var, readout_label).
        self._viz = []
        self._viz_items = {}
        self._viz_after_id = None
        self._manual_threshold_vars = ()

    def _build_threshold_entry(self, parent, var, step=0.05):
        """Entry field with - / + bump buttons matching slider control styling."""
        frame = ttk.Frame(parent)

        def bump(delta):
            try:
                current = float(var.get())
            except (ValueError, TypeError):
                current = 0.0
            next_val = round(current + (delta * step), 2)
            var.set(f"{next_val:.2f}")

        ttk.Entry(frame, textvariable=var, width=6).grid(row=0, column=0, sticky="w")
        ttk.Button(frame, text="-", width=2, command=lambda: bump(-1)).grid(row=0, column=1, sticky="w", padx=(4, 2))
        ttk.Button(frame, text="+", width=2, command=lambda: bump(1)).grid(row=0, column=2, sticky="w", padx=(2, 0))
        return frame

    @staticmethod
    def _viz_x_to_value(x):
        span_px = (_VIZ_W - _VIZ_PAD) - _VIZ_PAD
        if span_px <= 0:
            return _VIZ_RANGE_MIN
        v = _VIZ_RANGE_MIN + (x - _VIZ_PAD) / span_px * (_VIZ_RANGE_MAX - _VIZ_RANGE_MIN)
        return max(_VIZ_RANGE_MIN, min(_VIZ_RANGE_MAX, v))

    @staticmethod
    def _viz_value_to_x(v):
        v = max(_VIZ_RANGE_MIN, min(_VIZ_RANGE_MAX, v))
        span_px = (_VIZ_W - _VIZ_PAD) - _VIZ_PAD
        return _VIZ_PAD + (v - _VIZ_RANGE_MIN) / (_VIZ_RANGE_MAX - _VIZ_RANGE_MIN) * span_px

    @staticmethod
    def _safe_float(var, default):
        try:
            return float(var.get())
        except (ValueError, TypeError, tk.TclError):
            return default

    def _build_viz_canvas(self, parent, eye_id, close_var, widen_var):
        """Compact horizontal bar showing close/widen markers + live raw lid.
        Markers are click-draggable: pressing near a marker grabs it; motion
        updates the underlying StringVar in real time. A polling tick (~12 Hz)
        keeps the live ▼ indicator and numeric readout fresh."""
        wrap = ttk.Frame(parent)
        canvas = tk.Canvas(
            wrap,
            width=_VIZ_W,
            height=_VIZ_H,
            highlightthickness=0,
            bd=0,
            bg=color("surface"),
            cursor="hand2",
        )
        canvas.grid(row=0, column=0, sticky="w")
        readout_frame = ttk.Frame(wrap)
        readout_frame.grid(row=0, column=1, sticky="w", padx=(6, 0))
        raw_readout = ttk.Label(
            readout_frame, text=tr("algo_blink.readout_raw", value="--"), width=10, foreground=color("muted")
        )
        raw_readout.pack(anchor="w")
        adj_readout = ttk.Label(
            readout_frame, text=tr("algo_blink.readout_adj", value="--"), width=10, foreground=color("accent")
        )
        adj_readout.pack(anchor="w")
        canvas.bind(
            "<ButtonPress-1>",
            lambda e: self._on_viz_press(e, canvas, close_var, widen_var),
        )
        canvas.bind(
            "<B1-Motion>",
            lambda e: self._on_viz_drag(e, canvas, close_var, widen_var),
        )
        canvas.bind(
            "<ButtonRelease-1>",
            lambda e: self._on_viz_release(canvas),
        )
        self._viz.append((canvas, eye_id, close_var, widen_var, raw_readout, adj_readout))
        return wrap

    def _create_viz_items(self, canvas) -> dict:
        h = _VIZ_H
        inner_left = _VIZ_PAD
        inner_right = _VIZ_W - _VIZ_PAD
        x_zero = self._viz_value_to_x(0.0)
        x_one = self._viz_value_to_x(1.0)
        bar_top = 4
        bar_bot = h - 12  # leave 12 px at bottom for "0" / "1" labels

        ids = {
            "zone_close": canvas.create_rectangle(0, 0, 0, 0, fill=color("blink_zone"), outline=""),
            "zone_neutral": canvas.create_rectangle(0, 0, 0, 0, fill=color("panel"), outline=""),
            "zone_wide": canvas.create_rectangle(0, 0, 0, 0, fill=color("wide_zone"), outline=""),
        }

        # Overshoot overlays: distinct dark tint over the regions outside 0–1.
        canvas.create_rectangle(inner_left, bar_top, x_zero, bar_bot, fill=color("off_scale"), outline="")
        canvas.create_rectangle(x_one, bar_top, inner_right, bar_bot, fill=color("off_scale"), outline="")

        # Boundary lines and labels at 0.0 and 1.0.
        for bx, lbl in ((x_zero, "0"), (x_one, "1")):
            canvas.create_line(bx, bar_top, bx, bar_bot + 2, fill=color("muted"), width=1)
            canvas.create_text(
                bx,
                bar_bot + 4,
                text=lbl,
                fill=color("muted"),
                font=("Segoe UI", 7),
                anchor="n",
            )

        # Threshold markers with grab-handle nubs, drawn on top of all zones.
        ids["close_line"] = canvas.create_line(0, 0, 0, 0, fill=color("blink_point"), width=3)
        ids["close_nub"] = canvas.create_rectangle(0, 0, 0, 0, fill=color("blink_point"), outline="")
        ids["widen_line"] = canvas.create_line(0, 0, 0, 0, fill=color("wide_point"), width=3)
        ids["widen_nub"] = canvas.create_rectangle(0, 0, 0, 0, fill=color("wide_point"), outline="")

        # Live raw lid indicator (yellow ▼ on top + thin vertical guide).
        ids["live_marker"] = canvas.create_polygon(0, 0, 0, 0, 0, 0, fill=color("live"), outline="", state="hidden")
        ids["live_line"] = canvas.create_line(0, 0, 0, 0, fill=color("live"), width=1, state="hidden")
        return {"ids": ids, "key": None, "live_shown": False}

    def _redraw_viz(self, canvas, close_t, widen_t, raw) -> bool:
        state = self._viz_items.get(canvas)
        if state is None:
            state = self._viz_items[canvas] = self._create_viz_items(canvas)
        key = (close_t, widen_t, raw)
        if state["key"] == key:
            return False
        state["key"] = key
        ids = state["ids"]
        inner_left = _VIZ_PAD
        inner_right = _VIZ_W - _VIZ_PAD
        close_x = self._viz_value_to_x(close_t)
        widen_x = self._viz_value_to_x(widen_t)
        bar_top = 4
        bar_bot = _VIZ_H - 12

        canvas.coords(ids["zone_close"], inner_left, bar_top, close_x, bar_bot)
        canvas.coords(ids["zone_neutral"], close_x, bar_top, widen_x, bar_bot)
        canvas.coords(ids["zone_wide"], widen_x, bar_top, inner_right, bar_bot)
        canvas.coords(ids["close_line"], close_x, 1, close_x, bar_bot)
        canvas.coords(ids["close_nub"], close_x - 3, 0, close_x + 3, bar_top)
        canvas.coords(ids["widen_line"], widen_x, 1, widen_x, bar_bot)
        canvas.coords(ids["widen_nub"], widen_x - 3, 0, widen_x + 3, bar_top)

        live_shown = raw is not None
        if live_shown:
            rx = self._viz_value_to_x(raw)
            canvas.coords(ids["live_marker"], rx - 4, 0, rx + 4, 0, rx, 7)
            canvas.coords(ids["live_line"], rx, 6, rx, bar_bot)
        if live_shown != state["live_shown"]:
            state["live_shown"] = live_shown
            live_state = "normal" if live_shown else "hidden"
            canvas.itemconfigure(ids["live_marker"], state=live_state)
            canvas.itemconfigure(ids["live_line"], state=live_state)
        return True

    def _tick_viz(self):
        if not self._viz:
            return
        try:
            if not self._viz[0][0].winfo_exists():
                self._viz_after_id = None
                return
        except tk.TclError:
            self._viz_after_id = None
            return

        for canvas, eye_id, close_var, widen_var, raw_readout, adj_readout in self._viz:
            if not canvas.winfo_viewable():
                continue  # another tab, or the panel is collapsed
            close_t = self._safe_float(close_var, 0.1)
            widen_t = self._safe_float(widen_var, 0.9)
            raw = _get_runtime_value(f"raw_lid_{eye_id}", None)
            if not self._redraw_viz(canvas, close_t, widen_t, raw):
                continue
            if raw is not None:
                adj = remap_leap_lid_openness(raw, close_t, widen_t)
                raw_readout.config(text=tr("algo_blink.readout_raw", value=f"{raw:.2f}"))
                adj_readout.config(text=tr("algo_blink.readout_adj", value=f"{adj:.2f}"))
            else:
                raw_readout.config(text=tr("algo_blink.readout_raw", value="--"))
                adj_readout.config(text=tr("algo_blink.readout_adj", value="--"))

        self._viz_after_id = self._viz[0][0].after(80, self._tick_viz)

    def _on_viz_press(self, event, canvas, close_var, widen_var):
        close_t = self._safe_float(close_var, 0.1)
        widen_t = self._safe_float(widen_var, 0.9)
        close_x = self._viz_value_to_x(close_t)
        widen_x = self._viz_value_to_x(widen_t)
        d_close = abs(event.x - close_x)
        d_widen = abs(event.x - widen_x)
        if d_close < d_widen or (d_close == d_widen and event.x <= (close_x + widen_x) / 2):
            self._viz_drag = (canvas, "close")
        else:
            self._viz_drag = (canvas, "widen")
        self._on_viz_drag(event, canvas, close_var, widen_var)

    def _on_viz_drag(self, event, canvas, close_var, widen_var):
        active = self._viz_drag
        if active is None or active[0] is not canvas:
            return
        v = self._viz_x_to_value(event.x)
        close_t = self._safe_float(close_var, 0.1)
        widen_t = self._safe_float(widen_var, 0.9)
        if active[1] == "close":
            v = max(_VIZ_RANGE_MIN, min(v, widen_t - _VIZ_MIN_GAP))
            close_var.set(f"{v:.2f}")
        else:
            v = min(_VIZ_RANGE_MAX, max(v, close_t + _VIZ_MIN_GAP))
            widen_var.set(f"{v:.2f}")

    def _on_viz_release(self, canvas):
        if self._viz_drag is not None and self._viz_drag[0] is canvas:
            self._viz_drag = None

    def _build_eye_column(self, parent, label, eye_id, close_var, widen_var):
        """One eye's column: heading + the two threshold rows + visualizer."""
        col = ttk.Frame(parent)
        ttk.Label(col, text=label, font=("Segoe UI", 9, "bold")).grid(
            row=0, column=0, columnspan=2, sticky="w", pady=(0, 4)
        )
        blink_lbl = ttk.Label(col, text=tr("algo_blink.blink_point"))
        blink_lbl.grid(row=1, column=0, sticky="w", padx=(0, 8), pady=2)
        attach_tooltip(blink_lbl, tr("algo_blink.blink_point_tip"))
        self._build_threshold_entry(col, close_var).grid(row=1, column=1, sticky="w", pady=2)
        wide_lbl = ttk.Label(col, text=tr("algo_blink.wide_eye_point"))
        wide_lbl.grid(row=2, column=0, sticky="w", padx=(0, 8), pady=2)
        attach_tooltip(wide_lbl, tr("algo_blink.wide_eye_point_tip"))
        self._build_threshold_entry(col, widen_var).grid(row=2, column=1, sticky="w", pady=2)
        self._build_viz_canvas(col, eye_id, close_var, widen_var).grid(
            row=3, column=0, columnspan=2, sticky="w", pady=(6, 0)
        )
        return col

    def build(self, parent):
        # The LEAP Lid algorithm toggle and Manual Eyelid Tuning live
        # on the Advanced page (see build_advanced). The settings widget builds it
        # eagerly, so validation and the LEAP auto-check wiring find their tk vars
        # whether or not the page has been opened.

        # Build manual threshold variables eagerly so validation and live model
        # updates work whether or not the Advanced page has been opened.
        left_close = tk.StringVar(value=f"{float(self.config.leap_lid_close_threshold_left):.2f}")
        left_widen = tk.StringVar(value=f"{float(self.config.leap_lid_widen_threshold_left):.2f}")
        right_close = tk.StringVar(value=f"{float(self.config.leap_lid_close_threshold_right):.2f}")
        right_widen = tk.StringVar(value=f"{float(self.config.leap_lid_widen_threshold_right):.2f}")
        self.tk_vars[self.leap_lid_close_threshold_left] = left_close
        self.tk_vars[self.leap_lid_widen_threshold_left] = left_widen
        self.tk_vars[self.leap_lid_close_threshold_right] = right_close
        self.tk_vars[self.leap_lid_widen_threshold_right] = right_widen
        self._manual_threshold_vars = (
            left_close,
            left_widen,
            right_close,
            right_widen,
        )

        def _live_float(cfg, field, var):
            def _cb(*_):
                try:
                    value = finite_float(var.get())
                except ValueError:
                    return  # half-typed, or no finite number: validation reports it
                setattr(cfg, field, value)
                self.live_changes[field] = value  # or nothing would ever save it

            return _cb

        left_close.trace_add(
            "write",
            _live_float(self.config, "leap_lid_close_threshold_left", left_close),
        )
        left_widen.trace_add(
            "write",
            _live_float(self.config, "leap_lid_widen_threshold_left", left_widen),
        )
        right_close.trace_add(
            "write",
            _live_float(self.config, "leap_lid_close_threshold_right", right_close),
        )
        right_widen.trace_add(
            "write",
            _live_float(self.config, "leap_lid_widen_threshold_right", right_widen),
        )

        # Row 3: the Redo button lives where the calibration entries used to.
        # Calibration duration + min blink size now live under Advanced; the
        # tk vars are created here so they exist for the validation model
        # whether or not the user has expanded the Advanced section.
        self._eyelid_duration_var = tk.StringVar(value=str(self.config.calibration_duration))
        self.tk_vars[self.leap_calibration_duration] = self._eyelid_duration_var
        self.tk_vars[self.calibration_duration] = self._eyelid_duration_var

        self._leap_min_span_var = tk.StringVar(value=str(self.config.leap_lid_min_calibration_span))
        self.tk_vars[self.leap_lid_min_calibration_span] = self._leap_min_span_var

        cal_frame = ttk.Frame(parent)
        cal_frame.grid(row=3, column=0, columnspan=3, sticky="ew", padx=8, pady=(6, 2))
        self._redo_button = ttk.Button(
            cal_frame,
            text=tr("algo_blink.redo_eyelid_calib"),
            command=self._on_redo_eyelid_calib,
        )
        self._redo_button.grid(row=0, column=0, sticky="w", pady=2)
        attach_tooltip(self._redo_button, tr("algo_blink.redo_eyelid_calib_tip"))

    def _reset_manual_eyelid_tuning(self):
        if len(self._manual_threshold_vars) != 4:
            return
        left_close, left_widen, right_close, right_widen = self._manual_threshold_vars
        left_close.set(f"{DEFAULT_LID_CLOSE_THRESHOLD:.2f}")
        left_widen.set(f"{DEFAULT_LID_WIDEN_THRESHOLD:.2f}")
        right_close.set(f"{DEFAULT_LID_CLOSE_THRESHOLD:.2f}")
        right_widen.set(f"{DEFAULT_LID_WIDEN_THRESHOLD:.2f}")

    def build_advanced(self, parent):
        # Row 0: the LEAP Lid algorithm toggle, moved off the main
        # page. Built here (eagerly, page shown or not) so their tk vars exist for
        # validation and for the LEAP -> LEAP Lid auto-check wiring.
        for idx, (key, default, label, tip) in enumerate(
            [
                (self.gui_LEAP_lid, self.config.gui_LEAP_lid, tr("algo_blink.leap_lid"), tr("algo_blink.leap_lid_tip")),
            ]
        ):
            var = tk.BooleanVar(value=default)
            self.tk_vars[key] = var
            cb = ttk.Checkbutton(parent, text=label, variable=var)
            cb.grid(row=0, column=idx, sticky="w", padx=8, pady=2)
            attach_tooltip(cb, tip)

        blink_var = tk.BooleanVar(value=self.config.gui_BLINK)
        ibo_var = tk.BooleanVar(value=self.config.gui_IBO)
        self.tk_vars[self.gui_BLINK] = blink_var
        self.tk_vars[self.gui_IBO] = ibo_var
        ttk.Checkbutton(
            parent,
            text=tr("algo_advanced.binary_blink"),
            variable=blink_var,
        ).grid(row=1, column=0, sticky="w", padx=8, pady=2)
        ibo_cb = ttk.Checkbutton(
            parent,
            text=tr("algo_blink.intensity_based_openness"),
            variable=ibo_var,
        )
        ibo_cb.grid(row=1, column=1, sticky="w", padx=8, pady=2)
        attach_tooltip(ibo_cb, tr("algo_blink.intensity_based_openness_tip"))

        ttk.Label(parent, text=tr("algo_blink.advanced_heading")).grid(
            row=2, column=0, columnspan=2, sticky="w", padx=8, pady=(8, 4)
        )
        cal_dur_lbl = ttk.Label(parent, text=tr("algo_blink.calibration_duration"))
        cal_dur_lbl.grid(row=3, column=0, sticky="w", padx=8, pady=2)
        attach_tooltip(cal_dur_lbl, tr("algo_blink.calibration_duration_tip"))
        ttk.Entry(parent, textvariable=self._eyelid_duration_var, width=8).grid(row=3, column=1, sticky="w", pady=2)
        min_span_lbl = ttk.Label(parent, text=tr("algo_blink.min_blink_size"))
        min_span_lbl.grid(row=4, column=0, sticky="w", padx=8, pady=2)
        attach_tooltip(min_span_lbl, tr("algo_blink.min_blink_size_tip"))
        ttk.Entry(parent, textvariable=self._leap_min_span_var, width=8).grid(row=4, column=1, sticky="w", pady=2)

        self._build_manual_tuning(parent, row=5)

    def _build_manual_tuning(self, parent, row):
        """Manual eyelid thresholds, per eye, on the Advanced page."""
        left_close, left_widen, right_close, right_widen = self._manual_threshold_vars
        ttk.Label(parent, text=tr("algo_blink.manual_tuning")).grid(
            row=row, column=0, columnspan=3, sticky="w", padx=8, pady=(10, 2)
        )
        manual = ttk.Frame(parent)
        manual.grid(row=row + 1, column=0, columnspan=3, sticky="w")

        # Hint text applies to both eye columns below.
        ttk.Label(
            manual,
            text=tr("algo_blink.hint"),
            foreground=color("muted"),
        ).grid(row=0, column=0, columnspan=3, sticky="w", padx=8, pady=(0, 4))

        self._build_eye_column(manual, tr("algo_blink.left_eye"), _EYE_ID_LEFT, left_close, left_widen).grid(
            row=1, column=0, sticky="nw", padx=(8, 12), pady=4
        )
        ttk.Separator(manual, orient="vertical").grid(row=1, column=1, sticky="ns", pady=4)
        self._build_eye_column(manual, tr("algo_blink.right_eye"), _EYE_ID_RIGHT, right_close, right_widen).grid(
            row=1, column=2, sticky="nw", padx=(12, 8), pady=4
        )
        ttk.Button(
            manual,
            text=tr("algo_blink.reset_defaults"),
            command=self._reset_manual_eyelid_tuning,
        ).grid(row=2, column=0, columnspan=3, sticky="w", padx=8, pady=(6, 2))

        # Kick off polling now that all canvases exist.
        self._tick_viz()

    def _on_redo_eyelid_calib(self):
        """Bump every eye's recalibration sequence so LEAP_C resets its
        sampling window on the next frame. We bump all three (left/right/bsb2e)
        because the per-eye instance that's actually running depends on the
        current capture mode, and missing one would leave a stale calibration
        in place if the user switches modes later."""
        cfg = self._main_config
        if cfg is None:
            return
        bumped = False
        for attr in ("left_eye", "right_eye", "bsb2e"):
            eye = getattr(cfg, attr, None)
            if eye is None:
                continue
            current = int(getattr(eye, "leap_calib_request_seq", 0))
            eye.leap_calib_request_seq = current + 1
            eye.leap_calibrated = False
            eye.leap_calibration_percentile_90 = 0
            eye.leap_calibration_percentile_2 = 0
            bumped = True
        if bumped:
            try:
                cfg.save()
            except Exception:
                logger.warning("Could not save the eyelid calibration reset", exc_info=True)
            self._flash_redo_button()

    def _flash_redo_button(self):
        """Briefly swap the button label so the click registers visually."""
        btn = getattr(self, "_redo_button", None)
        if btn is None:
            return
        try:
            btn.config(text=tr("algo_blink.restarting"), state="disabled")
            btn.after(
                1200,
                lambda: btn.config(text=tr("algo_blink.redo_eyelid_calib"), state="normal"),
            )
        except tk.TclError:
            pass
