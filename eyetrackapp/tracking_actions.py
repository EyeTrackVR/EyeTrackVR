"""The Tracking page's buttons under the camera pictures: the row they sit in,
and Recenter Eyes.

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
"""

import tkinter as tk
from tkinter import ttk

import calibration_state
from localization import tr
from quest_link import is_quest_source
from utils.tooltips import attach_tooltip


class ButtonRow(ttk.Frame):
    """Centred buttons on one line, or on more where the window is too narrow
    for that: in the longer languages three buttons are over 500 px wide. Make
    each button with the row as its parent, then ``show`` it."""

    GAP = 4  # on both sides of every button, so the group's centre is the row's

    def __init__(self, parent):
        super().__init__(parent)
        self._buttons: list = []
        self._laid_out: list = []
        self._lines: list = []
        self.bind("<Configure>", self.fit, add="+")

    def show(self, button, shown: bool = True) -> None:
        """Show or hide a button; new ones go last. Also call it after changing
        a button's text. The row asks for one line until the window has had the
        chance to grow to it (eyetrackapp's _grow_to_fit)."""
        if shown and button not in self._buttons:
            self._buttons.append(button)
        elif not shown and button in self._buttons:
            self._buttons.remove(button)
            button.pack_forget()
        self._lay_out([list(self._buttons)])
        self.after(250, self.fit)

    def lines(self, width: int) -> list:
        """The buttons, split into lines no wider than ``width``."""
        lines, used = [[]], 0
        for button in self._buttons:
            need = button.winfo_reqwidth() + 2 * self.GAP
            if lines[-1] and used + need > width:
                lines.append([])
                used = 0
            lines[-1].append(button)
            used += need
        return lines

    def fit(self, _event=None) -> None:
        try:
            width = self.winfo_width()
            if width > 1:
                self._lay_out(self.lines(width))
        except tk.TclError:
            pass  # the window is going away

    def _lay_out(self, lines: list) -> None:
        if lines == self._laid_out:
            return
        self._laid_out = lines
        for button in self._buttons:
            button.pack_forget()
        while len(self._lines) < len(lines):
            frame = ttk.Frame(self)
            frame.lower()  # the buttons are this row's children too: keep them on top
            self._lines.append(frame)
        for i, frame in enumerate(self._lines):
            if i < len(lines):
                frame.pack(anchor="center", pady=(8 if i else 0, 0))
                for button in lines[i]:
                    button.pack(in_=frame, side="left", padx=self.GAP)
            else:
                frame.pack_forget()


class RecenterButton(ttk.Button):
    """Makes where the user looks now the centre, for both eyes
    (CameraWidget.recenter_eyes). Call ``sync`` every UI tick."""

    def __init__(self, parent, eyes):
        super().__init__(parent, text=tr("tracking.recenter_btn"), command=self.press)
        self._eyes = eyes
        attach_tooltip(self, tr("tracking.recenter_btn_tip"))

    def _started(self) -> list:
        return [eye for eye in self._eyes if eye.started()]

    def press(self) -> None:
        started = self._started()
        if not started:
            calibration_state.notify_user("status.no_camera")
            return
        if self.available():
            started[0].recenter_eyes()  # one request, which every running eye answers

    def available(self) -> bool:
        """Off during a calibration, when the eyes are on its dots, and where no
        tracker runs: a Quest's passes are for NEXT only. With no camera running
        the button stays on and says so, as Start Calibration does."""
        started = self._started()
        if any(eye.calibrating() for eye in started):
            return False
        return not started or any(
            eye.ransac._next_active or not is_quest_source(eye.config.capture_source) for eye in started
        )

    def sync(self) -> None:
        available = self.available()
        if available == self.instate(["disabled"]):
            self.state(["!disabled" if available else "disabled"])
