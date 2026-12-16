"""The "Camera crop (NEXT)" box on the Algorithm page's Advanced page: an
optional crop, flips and quarter turns of each camera's picture for NEXT.

One checkbox, off by default; the pictures and buttons show only while it is on.
"""

import logging
import time
import tkinter as tk
from tkinter import ttk

import cv2

import ui_icons
from eye import EyeId
from localization import tr
from quest_link import is_quest_source
from settings.modules.base_module import BaseSettingsModule, BaseValidationModel
from ui_theme import color
from utils.img_utils import eye_frame, quarter_turn, tk_photo_from_rgb
from utils.next_view import MIN_CROP, WHOLE, NextView, clean_crop, crop_from_seen, crop_to_seen, reset_view
from utils.tooltips import attach_tooltip

logger = logging.getLogger(__name__)

PREVIEW_PX = 132
FRAME_INTERVAL_S = 1 / 15


class NextCropValidationModel(BaseValidationModel):
    gui_next_crop_enabled: bool


def drag_box(box, start, now, grip_x: float, grip_y: float):
    """The crop box after a drag from ``start`` to ``now``, all in fractions of the
    picture: near an edge or a corner moves that, inside moves the box, and
    outside (or inside the whole picture, with no crop yet) draws a new one."""
    (sx, sy), (nx, ny) = start, (min(1.0, max(0.0, v)) for v in now)
    x, y, w, h = box
    # Leave the centre grabbable even at the minimum size on a short picture.
    grip_x, grip_y = min(grip_x, w / 3), min(grip_y, h / 3)
    right, bottom = x + w, y + h
    near = x - grip_x <= sx <= right + grip_x and y - grip_y <= sy <= bottom + grip_y
    at_left, at_right = near and abs(sx - x) <= grip_x, near and abs(sx - right) <= grip_x
    at_top, at_bottom = near and abs(sy - y) <= grip_y, near and abs(sy - bottom) <= grip_y
    if at_left or at_right or at_top or at_bottom:
        left, top = x, y
        if at_left:
            left = min(nx, right - MIN_CROP)
        elif at_right:
            right = max(nx, left + MIN_CROP)
        if at_top:
            top = min(ny, bottom - MIN_CROP)
        elif at_bottom:
            bottom = max(ny, top + MIN_CROP)
        return (left, top, right - left, bottom - top)
    if near and tuple(box) != WHOLE:
        return (min(1 - w, max(0.0, x + nx - sx)), min(1 - h, max(0.0, y + ny - sy)), w, h)
    new_w, new_h = max(MIN_CROP, abs(nx - sx)), max(MIN_CROP, abs(ny - sy))
    return (min(1 - new_w, min(sx, nx)), min(1 - new_h, min(sy, ny)), new_w, new_h)


class _EyeCrop:
    """One eye's picture with its crop box, and the buttons beside it."""

    def __init__(self, module, parent, eye, scale):
        self.module, self.eye, self.scale = module, eye, scale
        self.size = round(PREVIEW_PX * scale)
        self._photo = None
        self._picture = None  # the last picture as seen, scaled to the canvas (RGB)
        self._start = None
        self._before = None
        self._geometry = None
        self._remote = False
        self._box = None  # while dragging; else the stored crop is shown

        self.frame = ttk.Frame(parent)
        title = tr("algo_widget.left_eye") if eye.eye_id == EyeId.LEFT else tr("algo_widget.right_eye")
        ttk.Label(self.frame, text=title, style="Section.TLabel").grid(
            row=0, column=0, columnspan=2, sticky="w", pady=(0, 4)
        )
        self.canvas = tk.Canvas(
            self.frame,
            width=self.size,
            height=self.size,
            bg=color("surface"),
            bd=0,
            highlightthickness=0,
            cursor="crosshair",
        )
        self.canvas.grid(row=1, column=0, sticky="nw")
        self.canvas.bind("<ButtonPress-1>", self._press)
        self.canvas.bind("<B1-Motion>", self._drag)
        self.canvas.bind("<ButtonRelease-1>", self._release)

        buttons = self._buttons = ttk.Frame(self.frame)
        buttons.grid(row=1, column=1, sticky="w", padx=(6, 0))
        buttons.columnconfigure((0, 1), weight=1, uniform="control")
        self._flips = {}
        self._button(buttons, "turn_left", 0, 0, command=lambda: self._turn(False))
        self._button(buttons, "turn_right", 0, 1, command=lambda: self._turn(True))
        self._button(buttons, "flip_h", 1, 0, flip="next_flip_h")
        self._button(buttons, "flip_v", 1, 1, flip="next_flip_v")
        reset = ttk.Button(buttons, text=tr("next_crop.reset"), command=self._reset)
        reset.grid(row=2, column=0, columnspan=2, sticky="ew", padx=2, pady=2)
        attach_tooltip(reset, tr("next_crop.reset_tip"))
        self.draw()

    def _button(self, parent, name, row, column, command=None, flip=None):
        ink = ttk.Style(parent).lookup("TButton", "foreground") or color("fg")
        image = ui_icons.drawn(parent, name, round(18 * self.scale), ink)
        label = tr(f"next_crop.{name}")
        if flip is None:
            button = ttk.Button(parent, image=image, text=label, command=command)
        else:
            selected = ui_icons.drawn(parent, name, round(18 * self.scale), color("bg"))
            image = (image, "selected", selected)
            var = self._flips[flip] = tk.BooleanVar(parent, value=getattr(self.eye.config, flip) is True)
            button = ttk.Checkbutton(
                parent, image=image, text=label, style="Toggle.TButton", variable=var,
                command=lambda: self._set_flip(flip),
            )
        button.image = image  # Tk keeps no reference of its own
        button.grid(row=row, column=column, sticky="ew", padx=2, pady=2)
        attach_tooltip(button, label)

    # -- the stored values ---------------------------------------------------

    def _pose(self):
        config = self.eye.config
        return quarter_turn(config.rotation_angle), config.next_flip_h is True, config.next_flip_v is True

    def seen_box(self):
        """The crop box on the picture as shown."""
        return self._box or crop_to_seen(clean_crop(self.eye.config.next_crop) or WHOLE, *self._pose())

    def _turn(self, clockwise):
        from setup_wizard import next_rotation

        config = self.eye.config
        # The flips come after the turn, so one flip mirrors the way it goes.
        turn, flip_h, flip_v = self._pose()
        if flip_h != flip_v:
            clockwise = not clockwise
        config.rotation_angle = next_rotation(turn, clockwise)
        # The eye's own Rotation slider writes its value back into the config.
        rotation_var = getattr(self.eye, "rotation_var", None)
        if rotation_var is not None:
            rotation_var.set(config.rotation_angle)
        self.eye.cartesian_needs_update = True
        self._changed()

    def _set_flip(self, field):
        setattr(self.eye.config, field, bool(self._flips[field].get()))
        self._changed()

    def _reset(self):
        reset_view(self.eye.config)
        self._changed()

    def _changed(self):
        self.module.save()
        self.refresh()

    # -- dragging ------------------------------------------------------------

    def _area(self):
        """Where the picture is on the canvas: x, y, width, height."""
        if self._picture is None:
            return 0, 0, self.size, self.size
        height, width = self._picture.shape[:2]
        return (self.size - width) // 2, (self.size - height) // 2, width, height

    def _at(self, event):
        x, y, width, height = self._area()
        # The last visible pixel must be able to restore the full extent.
        dx, dy = event.x - x, event.y - y
        return (1.0 if dx == width - 1 else dx / width), (1.0 if dy == height - 1 else dy / height)

    def _press(self, event):
        if self._picture is None:
            return
        self._start = self._at(event)
        if not all(0 <= v <= 1 for v in self._start):
            self._start = None
            return
        self._before = self.seen_box()

    def _dragged_box(self, event):
        _x, _y, width, height = self._area()
        grip = 7 * self.scale
        return drag_box(self._before, self._start, self._at(event), grip / width, grip / height)

    def _drag(self, event):
        if self._start is not None:
            self._box = self._dragged_box(event)
            self.draw()

    def _release(self, event):
        # Stored once, at the end: NEXT starts its frame history again after a change.
        if self._box is None:
            self._start = None
            return
        box = self._dragged_box(event)
        self._start = self._box = None
        crop = clean_crop(crop_from_seen(box, *self._pose()))
        self.eye.config.next_crop = None if crop is None else [round(v, 4) for v in crop]
        self._changed()

    # -- the picture ---------------------------------------------------------

    def refresh(self):
        """Take the camera's latest picture."""
        config = self.eye.config
        for field, var in self._flips.items():
            value = getattr(config, field) is True
            if var.get() != value:
                var.set(value)
        remote = is_quest_source(config.capture_source)
        if self._remote != remote:
            self._remote = remote
            for button in self._buttons.winfo_children():
                button.state(["disabled" if remote else "!disabled"])

        raw = getattr(getattr(self.eye, "ransac", None), "current_raw_frame", None)
        status = getattr(self.eye, "_effective_camera_status", None)
        if remote or (status and (not self.eye.started() or status().name != "CONNECTED")):
            raw = None
        if raw is None or not raw.size:
            self._start = self._box = self._geometry = None
            if self._picture is not None:
                self._picture = None
                self.draw()
            return

        mode = self.module.config.gui_setup_mode
        turn, flip_h, flip_v = self._pose()
        geometry = (config.capture_source, mode, raw.shape, turn, flip_h, flip_v)
        if geometry != self._geometry:
            self._start = self._box = None  # the pointer was on a different picture
            self._geometry = geometry
        # Split first, then turn and flip only the thumbnail.
        frame = eye_frame(raw, mode, self.eye.eye_id == EyeId.LEFT, 0)
        scale = self.size / max(frame.shape[:2])
        size = (max(1, round(frame.shape[1] * scale)), max(1, round(frame.shape[0] * scale)))
        small = cv2.resize(frame, size, interpolation=cv2.INTER_AREA)
        seen = eye_frame(small, "standard", True, turn, NextView(None, flip_h, flip_v))
        self._picture = cv2.cvtColor(seen, cv2.COLOR_GRAY2RGB if seen.ndim == 2 else cv2.COLOR_BGR2RGB)
        self.draw()

    def draw(self):
        canvas = self.canvas
        canvas.delete("all")
        if self._picture is None:
            canvas.create_text(
                self.size / 2,
                self.size / 2,
                text=tr("next_crop.no_picture"),
                fill=color("muted"),
                width=self.size - 8,
                justify="center",
            )
            return
        left, top, width, height = self._area()
        x, y, w, h = self.seen_box()
        x0, y0, x1, y1 = round(x * width), round(y * height), round((x + w) * width), round((y + h) * height)
        shown = self._picture // 3  # dark outside the crop
        shown[y0:y1, x0:x1] = self._picture[y0:y1, x0:x1]
        self._photo = tk_photo_from_rgb(shown, canvas, self._photo)
        canvas.create_image(left, top, image=self._photo, anchor="nw")
        x0, x1, y0, y1 = left + x0, left + x1 - 1, top + y0, top + y1 - 1
        canvas.create_rectangle(x0, y0, x1, y1, outline=color("accent"), width=max(1, round(1.5 * self.scale)))
        knob = max(1, min(round(3 * self.scale), (x1 - x0) // 4, (y1 - y0) // 4))
        for corner_x in (x0, x1):
            for corner_y in (y0, y1):
                # Kept on the canvas, where the box reaches its edge.
                cx, cy = (min(self.size - knob - 1, max(knob, v)) for v in (corner_x, corner_y))
                canvas.create_rectangle(cx - knob, cy - knob, cx + knob, cy + knob, fill=color("accent"), outline="")


class NextCropModule(BaseSettingsModule):
    def __init__(self, config, widget_id, settings=None, **kwargs):
        super().__init__(config=config, widget_id=widget_id, **kwargs)
        self.validation_model = NextCropValidationModel
        self.gui_next_crop_enabled = f"-NEXTCROP{widget_id}-"
        self.main_config = settings
        self.eye_widgets = []  # set by the Algorithm page before build
        self.dpi_scale = 1.0
        self._eyes: list[_EyeCrop] = []
        self._body = None
        self._next_frame_at = 0.0

    def build(self, parent):
        enabled = tk.BooleanVar(value=self.config.gui_next_crop_enabled)
        self.tk_vars[self.gui_next_crop_enabled] = enabled

        def toggle():
            # Apply immediately like the eye controls. A quick on/off must not
            # leave an earlier "on" queued in the settings page's debounce timer.
            if self.main_config is not None:
                self.main_config.update({"gui_next_crop_enabled": enabled.get()}, save=True)

        check = ttk.Checkbutton(parent, text=tr("next_crop.enable"), variable=enabled, command=toggle)
        check.pack(anchor="w", padx=8, pady=2)
        attach_tooltip(check, tr("next_crop.enable_tip"))

        self._body = body = ttk.Frame(parent)
        row = ttk.Frame(body)
        row.pack(fill="x")
        for index, eye in enumerate(self.eye_widgets):
            crop = _EyeCrop(self, row, eye, self.dpi_scale)
            row.columnconfigure(index, weight=1, uniform="eye")
            crop.frame.grid(row=0, column=index, sticky="nw")
            self._eyes.append(crop)
        hint = ttk.Label(body, text=tr("next_crop.hint"), foreground=color("muted"), justify="left")
        hint.pack(fill="x", pady=(6, 0))
        hint.bind("<Configure>", lambda event: hint.configure(wraplength=max(200, event.width)))

        def show(*_):
            if enabled.get():
                body.pack(fill="x", padx=8, pady=(4, 8))
            else:
                body.pack_forget()

        enabled.trace_add("write", show)
        show()

    def save(self):
        if self.main_config is not None:
            self.main_config.save()

    def render_tick(self):
        """New pictures, only while they can be seen."""
        now = time.monotonic()
        if now < self._next_frame_at or self._body is None or not self._body.winfo_viewable():
            return
        self._next_frame_at = now + FRAME_INTERVAL_S
        for crop in self._eyes:
            try:
                crop.refresh()
            except Exception:
                logger.debug("Crop preview failed", exc_info=True)
