"""A short burst of confetti over a page (the end of the setup wizard).

All pieces are drawn on one canvas that lies behind the page's text: Tk repaints it
in one go, so nothing flickers or smears (separate little windows did), and it takes
no clicks from the page. The motion is the usual confetti cannon: a launch, air drag,
gravity and a sideways flutter.
"""

import math
import random
import sys
import time
import tkinter as tk

from ui_theme import color

COLORS = ("#b39df3", "#7c5cff", "#ff8fb1", "#ffd84a", "#6fe0a8", "#6cc7ff")
PIECES = 70
FRAME_MS = 16
LIFE_S = 5.0
DRAG = 1.7  # of the speed, lost per second
GRAVITY = 520.0  # pixels/s², at 100 % scaling


def animations_enabled() -> bool:
    """False when Windows is set to show no animations."""
    if sys.platform != "win32":
        return True
    import ctypes

    enabled = ctypes.c_int(1)
    SPI_GETCLIENTAREAANIMATION = 0x1042
    ctypes.windll.user32.SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, ctypes.byref(enabled), 0)
    return bool(enabled.value)


class _Piece:
    def __init__(self, canvas, left: bool, width: int, height: int, scale: float):
        # Cannons in the two bottom corners, aimed inwards. With the drag, a launch
        # speed of v gets about v / DRAG far: scaled to the page it fills any size.
        angle = math.radians(random.uniform(50, 82))
        speed = random.uniform(0.75, 1.5)
        self.vx = (1 if left else -1) * math.cos(angle) * speed * width * 2.0
        self.vy = -math.sin(angle) * speed * (height * 1.7 + 330 * scale)
        self.x, self.y = (0.0 if left else float(width)), float(height)
        self.w, self.h = random.uniform(6, 10) * scale, random.uniform(8, 14) * scale
        self.gravity = GRAVITY * scale * random.uniform(0.8, 1.1)
        self.spin, self.phase = random.uniform(5, 11), random.uniform(0, math.tau)
        self.flutter = random.uniform(15, 45) * scale
        self.tilt, self.turn = random.uniform(0, math.tau), random.uniform(-4, 4)
        self.canvas = canvas
        self.item = canvas.create_polygon(*[0] * 8, fill=random.choice(COLORS), outline="")

    def step(self, dt: float) -> None:
        keep = math.exp(-DRAG * dt)
        self.vx *= keep
        self.vy = self.vy * keep + self.gravity * dt
        self.phase += self.spin * dt
        self.tilt += self.turn * dt
        self.x += (self.vx + math.cos(self.phase) * self.flutter) * dt
        self.y += self.vy * dt

    def draw(self) -> None:
        # Tumbling: the height a turning piece shows.
        w, h = self.w / 2, max(1.0, self.h * abs(math.sin(self.phase)) / 2)
        c, s = math.cos(self.tilt), math.sin(self.tilt)
        corners = ((-w, -h), (w, -h), (w, h), (-w, h))
        points = [v for x, y in corners for v in (self.x + x * c - y * s, self.y + x * s + y * c)]
        self.canvas.coords(self.item, *points)


class Confetti:
    """``after(ms, fn)`` schedules the frames, so the page that owns them can cancel
    them. Make it before the page's other widgets: they then lie on top."""

    def __init__(self, page, after, scale: float = 1.0):
        self._after, self._scale = after, scale
        self.canvas = tk.Canvas(page, bg=color("bg"), bd=0, highlightthickness=0)
        self.canvas.place(x=0, y=0, relwidth=1, relheight=1)
        self._pieces: list[_Piece] = []
        self._run = 0
        self._started = self._last = 0.0

    def burst(self) -> None:
        self.stop()
        self.canvas.update_idletasks()  # the page was only just shown
        width, height = self.canvas.winfo_width(), self.canvas.winfo_height()
        if not self.canvas.winfo_viewable() or not animations_enabled():
            return
        self._pieces = [_Piece(self.canvas, i % 2 == 0, width, height, self._scale) for i in range(PIECES)]
        self._started = self._last = time.monotonic()
        run = self._run
        self._after(FRAME_MS, lambda: self._frame(run))

    def stop(self) -> None:
        self._run += 1  # a frame already scheduled does nothing
        self._pieces = []
        try:
            self.canvas.delete("all")
        except tk.TclError:
            pass  # the page is gone

    def _frame(self, run: int) -> None:
        if run != self._run:
            return
        now = time.monotonic()
        if now - self._started > LIFE_S:
            self.stop()
            return
        dt, self._last = min(0.05, now - self._last), now
        bottom = self.canvas.winfo_height() + 12 * self._scale
        falling = []
        for piece in self._pieces:
            piece.step(dt)
            if piece.y > bottom and piece.vy > 0:
                self.canvas.delete(piece.item)
            else:
                piece.draw()
                falling.append(piece)
        self._pieces = falling
        if falling:
            spent = (time.monotonic() - now) * 1000
            self._after(max(1, round(FRAME_MS - spent)), lambda: self._frame(run))
