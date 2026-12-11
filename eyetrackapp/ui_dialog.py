"""Small themed message and yes/no dialogs, in place of tkinter.messagebox.

The native alerts tkinter.messagebox shows crash the app on macOS: OpenCV bundles
SDL2, which loads Apple's GameController UI framework, and that framework traps
while releasing the alert after it closes. These dialogs are plain Tk windows in
the app's own theme instead, so they also match the rest of the app.

Each call blocks until the dialog closes (like messagebox) and returns the answer.
"""

from __future__ import annotations

import tkinter as tk
import tkinter.font as tkfont
from tkinter import ttk

import ui_icons
import ui_theme
from localization import tr

WRAP = 380


def ask_yes_no(parent, title: str, message: str, destructive: bool = False) -> bool:
    """Yes (True) or No (False); closing the window or Escape is No. ``destructive``
    makes No the default (Return) and leaves Yes unhighlighted, so a stray Return
    never deletes or resets anything."""
    buttons = ((tr("dialog.no"), False), (tr("dialog.yes"), True))
    return bool(_show(parent, title, message, buttons, default=0 if destructive else 1))


def ask_confirm(parent, title: str, heading: str, message: str, confirm: str) -> bool:
    """A question about something that cannot be undone: a warning icon, the
    question as a heading, what happens underneath it, and Cancel beside a button
    named after the action (``confirm``, in the danger colour). Cancel is the
    default, so Return, Escape and closing the window all answer False."""
    buttons = ((tr("dialog.cancel"), False), (confirm, True))
    return bool(_show(parent, title, message, buttons, default=0, heading=heading))


def show_info(parent, title: str, message: str) -> None:
    _show(parent, title, message, ((tr("dialog.ok"), True),))


# A warning or an error reads the same: the message says what happened.
show_warning = show_info
show_error = show_info


def _show(parent, title: str, message: str, buttons, default: int = -1, heading: str = "") -> object:
    """``buttons``: (label, value) pairs, left to right. ``default`` (an index; the
    last by default) is highlighted and answers Return; the first is what Escape or
    closing the window answer. ``heading`` makes it a warning (ask_confirm): an
    icon, the heading over a quieter message, and the True button in the danger colour."""
    default = default % len(buttons)
    master = _master(parent)
    window = tk.Toplevel(master)
    window.withdraw()
    window.title(title)
    window.resizable(False, False)
    try:
        window.transient(master.winfo_toplevel())
    except tk.TclError:
        pass
    result = {"value": buttons[0][1]}

    def answer(value):
        result["value"] = value
        window.destroy()

    if heading:
        body, row = _warning_body(window, heading, message)
    else:
        body = ttk.Frame(window, padding=(20, 18, 20, 16))
        body.pack(fill="both", expand=True)
        ttk.Label(body, text=message, wraplength=WRAP, justify="left").pack(anchor="w", fill="x")
        row = ttk.Frame(body)
        row.pack(anchor="e", pady=(16, 0))
    focus = None
    for index, (label, value) in enumerate(buttons):
        is_default = index == default
        if heading and value is True:
            style = "Danger.TButton"
        else:
            # Only a safe default stands out; a destructive question's No stays plain.
            style = "Accent.TButton" if is_default and value is not False else "TButton"
        button = ttk.Button(row, text=label, command=lambda v=value: answer(v), style=style)
        button.pack(side="left", padx=(0 if index == 0 else 8, 0))
        if is_default:
            focus = button
    window.protocol("WM_DELETE_WINDOW", lambda: answer(buttons[0][1]))
    window.bind("<Escape>", lambda _e: answer(buttons[0][1]))
    # Return answers the default. Kept on the window too, so it can be checked
    # without relying on how each platform delivers a simulated key press.
    window.answer_default = lambda: answer(buttons[default][1])
    window.bind("<Return>", lambda _e: window.answer_default())

    _place(window, master)
    window.deiconify()
    try:
        from contributions.native import decorate

        decorate(window)  # app icon and, on Windows, a title bar in the theme
    except Exception:
        pass
    try:
        window.grab_set()
    except tk.TclError:
        pass  # another window holds the grab: still usable, just not modal
    try:
        window.focus_force()  # keys go to the dialog, not the window behind it
    except tk.TclError:
        pass
    if focus is not None:
        focus.focus_set()
    window.wait_window()
    return result["value"]


def _warning_body(window, heading: str, message: str):
    """The warning layout: icon, heading and message, then the button row."""
    colour = ui_theme.color
    scale = max(1.0, window.winfo_fpixels("1i") / 96)  # the app sets Tk's scaling from the display

    def px(value):
        return round(value * scale)

    style = ttk.Style(window)
    style.configure("Danger.TButton", foreground=colour("danger"))
    style.map("Danger.TButton", foreground=[("disabled", colour("muted"))])
    body = ttk.Frame(window, padding=(px(22), px(20), px(22), px(18)))
    body.pack(fill="both", expand=True)
    top = ttk.Frame(body)
    top.pack(fill="x")
    icon = ui_icons.label(top, "warning", 20, bg=colour("bg"), fg=colour("danger"))
    if icon is None:  # no icon font on this system: the character from the text font
        icon = ttk.Label(top, text="\u26a0", foreground=colour("danger"), font=("", 20))
    icon.pack(side="left", anchor="n", padx=(0, px(16)), pady=(px(4), 0))
    text = ttk.Frame(top)
    text.pack(side="left", fill="x", expand=True)
    try:
        title_font = tkfont.nametofont("SunValleySubtitleFont", root=window)
    except tk.TclError:  # the theme is not loaded
        title_font = None
    title = ttk.Label(text, text=heading, foreground=colour("heading"), wraplength=px(WRAP), justify="left")
    if title_font is not None:
        title.configure(font=title_font)
    title.pack(anchor="w")
    ttk.Label(text, text=message, foreground=colour("muted"), wraplength=px(WRAP - 40), justify="left").pack(
        anchor="w", pady=(px(6), 0)
    )
    row = ttk.Frame(body)
    row.pack(anchor="e", pady=(px(20), 0))
    return body, row


def _master(parent):
    if isinstance(parent, tk.Misc):
        return parent
    master = tk._get_default_root("show a dialog")
    return master


def _place(window, master) -> None:
    """Centred over the window it belongs to, kept on screen."""
    window.update_idletasks()
    width, height = window.winfo_reqwidth(), window.winfo_reqheight()
    top = master.winfo_toplevel()
    if top.winfo_viewable():
        x = top.winfo_rootx() + (top.winfo_width() - width) // 2
        y = top.winfo_rooty() + (top.winfo_height() - height) // 3
    else:
        x = (window.winfo_screenwidth() - width) // 2
        y = (window.winfo_screenheight() - height) // 3
    x = max(0, min(x, window.winfo_screenwidth() - width))
    y = max(0, min(y, window.winfo_screenheight() - height - 40))
    window.geometry(f"+{x}+{y}")
