"""Tracking output visualizer: gaze dot with pupil-dilation ring, blink bar and
eyebrow bar, drawn on a Tk canvas. Shared by the main tracking page and the
algorithm settings previews; sizes scale from one width."""

import tkinter as tk

import numpy as np

from eye import EyeInfo
from eye_processor import EyeInfoOrigin
from localization import tr
from ui_theme import color


# Full-size width at 100% DPI; the main tracking page uses exactly this.
BASE_WIDTH = 200


def _layout(width):
    """(margin above and below, gap, eyelid bar, eyebrow bar, gaze panel). Across, the
    panel and the bars fill the whole width, level with the camera picture's edges."""
    unit = width / BASE_WIDTH
    pad, gap = max(3, round(8 * unit)), max(2, round(6 * unit))
    gaze = width - pad * 2 - gap * 2 - max(8, round(20 * unit)) * 2
    bars = width - 1 - gaze - gap * 2  # an outline is drawn on its far edge: 1 px in
    return pad, gap, bars // 2, bars - bars // 2, gaze


class OutputVisualizer:
    @staticmethod
    def height_for(width: int, dpi_scale: float = 1.0) -> int:
        pad, _gap, _blink, _brow, gaze = _layout(width)
        return pad * 2 + gaze

    def __init__(self, parent, width: int, dpi_scale: float = 1.0):
        self.pad, self.gap, self.blink_w, self.brow_w, self.gaze = _layout(width)
        self.width = width
        self.height = self.pad * 2 + self.gaze
        # Marker sizes (dot, ring, ticks) relative to the full-size view at this DPI,
        # so the main page is unchanged and smaller copies shrink in proportion.
        self.u = width / (BASE_WIDTH * dpi_scale)
        self._item_ids = None
        self._states: dict[str, str] = {}
        self._last_coords: dict[str, tuple] = {}
        self.canvas = tk.Canvas(parent, width=self.width, height=self.height, bg=color("bg"), highlightthickness=0)

    def hide(self) -> None:
        """Hide all visualization items inside the canvas without unpacking the canvas."""
        self._ensure_items()
        self._set_state("viz_main", "hidden")
        self._set_state("viz_fail", "hidden")

    def _set_state(self, key: str, state: str) -> None:
        if self._states.get(key) == state:
            return
        self._states[key] = state
        if key in ("viz_main", "viz_fail"):
            self.canvas.itemconfigure(key, state=state)
            if key == "viz_main":
                self._states.pop("blink_bar", None)
                self._states.pop("brow_bar", None)
        else:
            self.canvas.itemconfigure(self._item_ids[key], state=state)

    def _set_coords(self, name: str, *coords) -> None:
        if self._last_coords.get(name) == coords:
            return
        self._last_coords[name] = coords
        self.canvas.coords(self._item_ids[name], *coords)

    def _ensure_items(self) -> None:
        if self._item_ids is not None:
            return
        c = self.canvas
        W, H = self.width, self.height
        # The app theme's colours (ui_theme): the page background, raised panels,
        # the eyelid bar and pupil ring in the accent, the eyebrow bar a quieter shade.
        fail_bg = color("fail_bg")
        fail_fg = color("fail_fg")
        bg = color("bg")
        panel = color("surface")
        panel_border = color("border")
        cross = color("grid")
        track_fill = color("surface")
        track_border = color("border")
        blink_fill_col = color("accent")
        brow_fill_col = color("brow")
        tick = color("muted")
        dot = color("gaze_dot")
        ring_col = color("accent")
        c.configure(bg=bg)
        self._item_ids = {
            "fail_bg": c.create_rectangle(0, 0, W, H, outline="", fill=fail_bg, tags="viz_fail"),
            "fail_txt": c.create_text(
                W // 2,
                H // 2,
                text=tr("camera.no_track"),
                fill=fail_fg,
                font=("Segoe UI", 9 if self.u >= 0.8 else 7),
                tags="viz_fail",
            ),
            "bg": c.create_rectangle(0, 0, W, H, outline="", fill=bg, tags="viz_main"),
            "panel": c.create_rectangle(0, 0, 0, 0, outline=panel_border, width=1, fill=panel, tags="viz_main"),
            "cross_v": c.create_line(0, 0, 0, 0, fill=cross, width=1, tags="viz_main"),
            "cross_h": c.create_line(0, 0, 0, 0, fill=cross, width=1, tags="viz_main"),
            "ring": c.create_oval(0, 0, 0, 0, outline=ring_col, width=2, fill="", tags="viz_main"),
            "dot": c.create_oval(0, 0, 0, 0, fill=dot, outline=dot, tags="viz_main"),
            "blink_track": c.create_rectangle(
                0,
                0,
                0,
                0,
                outline=track_border,
                width=1,
                fill=track_fill,
                tags="viz_main",
            ),
            "blink_bar": c.create_rectangle(
                0,
                0,
                0,
                0,
                fill=blink_fill_col,
                outline="",
                tags="viz_main",
                state="hidden",
            ),
            "tick_t": c.create_line(0, 0, 0, 0, fill=tick, width=1, tags="viz_main"),
            "tick_b": c.create_line(0, 0, 0, 0, fill=tick, width=1, tags="viz_main"),
            "brow_track": c.create_rectangle(
                0, 0, 0, 0, outline=track_border, width=1, fill=track_fill, tags="viz_main"
            ),
            "brow_bar": c.create_rectangle(0, 0, 0, 0, fill=brow_fill_col, outline="", tags="viz_main", state="hidden"),
            "tick_brow_t": c.create_line(0, 0, 0, 0, fill=tick, width=1, tags="viz_main"),
            "tick_brow_b": c.create_line(0, 0, 0, 0, fill=tick, width=1, tags="viz_main"),
        }
        c.itemconfigure("viz_fail", state="hidden")
        self._states = {"viz_fail": "hidden", "blink_bar": "hidden", "brow_bar": "hidden"}
        self._last_coords = {}
        self._place_static_items()

    def _place_static_items(self) -> None:
        """Geometry that only depends on the (fixed) canvas size: set once, not per frame."""
        c = self.canvas
        ids = self._item_ids
        W, H = self.width, self.height
        pad, G, gap, bw, ew = self.pad, self.gaze, self.gap, self.blink_w, self.brow_w
        u = self.u
        gx0, gy0 = 0, pad
        bx0 = gx0 + G + gap
        by0, bh = gy0, G
        ex0 = bx0 + bw + gap
        gc_x, gc_y = gx0 + G // 2, gy0 + G // 2
        edge = round(5 * u)
        inset = max(2, round(3 * u))
        t = max(2, round(4 * u))

        c.coords(ids["fail_bg"], 0, 0, W, H)
        c.coords(ids["fail_txt"], W // 2, H // 2)
        c.coords(ids["bg"], 0, 0, W, H)
        c.coords(ids["panel"], gx0, gy0, gx0 + G, gy0 + G)
        c.coords(ids["cross_v"], gc_x, gy0 + edge, gc_x, gy0 + G - edge)
        c.coords(ids["cross_h"], gx0 + edge, gc_y, gx0 + G - edge, gc_y)
        c.coords(ids["blink_track"], bx0, by0, bx0 + bw, by0 + bh)
        c.coords(ids["tick_t"], bx0 + bw // 2 - t, by0 + inset, bx0 + bw // 2 + t, by0 + inset)
        c.coords(ids["tick_b"], bx0 + bw // 2 - t, by0 + bh - inset, bx0 + bw // 2 + t, by0 + bh - inset)
        c.coords(ids["brow_track"], ex0, by0, ex0 + ew, by0 + bh)
        c.coords(ids["tick_brow_t"], ex0 + ew // 2 - t, by0 + inset, ex0 + ew // 2 + t, by0 + inset)
        c.coords(ids["tick_brow_b"], ex0 + ew // 2 - t, by0 + bh - inset, ex0 + ew // 2 + t, by0 + bh - inset)

    def draw(self, eye_info: EyeInfo) -> None:
        """Compact gaze dot, then the vertical eyelid and eyebrow bars (right)."""
        self._ensure_items()
        pad = self.pad
        G = self.gaze
        gap = self.gap
        bw = self.blink_w
        ew = self.brow_w

        if eye_info.info_type == EyeInfoOrigin.FAILURE:
            self._set_state("viz_main", "hidden")
            self._set_state("viz_fail", "normal")
            return

        self._set_state("viz_fail", "hidden")
        self._set_state("viz_main", "normal")

        gx0, gy0 = 0, pad
        bx0 = gx0 + G + gap
        by0, bh = gy0, G

        gc_x = gx0 + G // 2
        gc_y = gy0 + G // 2
        u = self.u

        half = max(12.0 * u, (G / 2) - 10.0 * u)
        # NEXT gaze is a fraction of the configured gaze limits (+-1 = gui_gaze_yaw_max_deg
        # / _pitch_up_deg / _pitch_down_deg), so the panel edge is that limit. The
        # classic trackers keep the old magnification: at 2.75 a NEXT gaze of 0.36
        # (about 17 degrees of yaw) already sat on the edge.
        gaze_gain = 1.0 if eye_info.info_type == EyeInfoOrigin.NEXT else 2.75
        if not np.isnan(eye_info.x) and not np.isnan(eye_info.y):
            cx = int(round(gc_x - float(eye_info.x) * half * gaze_gain))
            cy = int(round(gc_y - float(eye_info.y) * half * gaze_gain))
        else:
            cx, cy = gc_x, gc_y

        margin = max(3, round(7 * u))
        cx = int(np.clip(cx, gx0 + margin, gx0 + G - margin))
        cy = int(np.clip(cy, gy0 + margin, gy0 + G - margin))

        try:
            pd_raw = float(eye_info.pupil_dilation)
        except (TypeError, ValueError):
            pd_raw = float("nan")
        if np.isfinite(pd_raw):
            # EBPD / OSC use ~0..1; clamp for ring so the viz matches shipped dilation semantics.
            pd = float(np.clip(pd_raw, 0.0, 1.0))
        else:
            pd = 0.5
        r_ring = int(round((7 + pd * 34) * u))
        r_max = min(cx - gx0, gx0 + G - cx, cy - gy0, gy0 + G - cy) - 2
        r_ring = min(r_ring, max(round(8 * u), r_max))
        self._set_coords("ring", cx - r_ring, cy - r_ring, cx + r_ring, cy + r_ring)

        r = max(2, round(5 * u))
        self._set_coords("dot", cx - r, cy - r, cx + r, cy + r)

        inset = max(2, round(3 * u))
        if not np.isnan(eye_info.blink):
            b = float(np.clip(eye_info.blink, 0.0, 1.0))
            inner_h = bh - inset * 2
            fill_h = max(2, int(round(b * inner_h)))
            y_top = by0 + bh - inset - fill_h
            y_bot = by0 + bh - inset
            self._set_coords("blink_bar", bx0 + inset, y_top, bx0 + bw - inset, y_bot)
            self._set_state("blink_bar", "normal")
        else:
            self._set_state("blink_bar", "hidden")

        ex0 = bx0 + bw + gap
        brow_val = float(np.clip(eye_info.eyebrow, 0.0, 1.0)) if not np.isnan(eye_info.eyebrow) else 0.5
        inner_h = bh - inset * 2
        fill_h = max(2, int(round(brow_val * inner_h)))
        y_top = by0 + bh - inset - fill_h
        y_bot = by0 + bh - inset
        self._set_coords("brow_bar", ex0 + inset, y_top, ex0 + ew - inset, y_bot)
        self._set_state("brow_bar", "normal")
