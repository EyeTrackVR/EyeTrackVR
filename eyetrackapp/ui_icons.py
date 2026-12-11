"""Icons drawn from the system's icon font (navigation buttons, dialogs).

Windows ships one: Segoe Fluent Icons on 11, Segoe MDL2 Assets on 10, with the
same code points. Other systems have none, so ``label`` and ``photo`` return
None there and the caller goes without the icon.
"""

from __future__ import annotations

import os
import tkinter as tk
import tkinter.font as tkfont

GLYPHS = {
    "home": "\ue80f",
    "settings": "\ue713",
    "config": "\ue9e9",
    "face": "\ue76e",
    "warning": "\ue7ba",
}
_FAMILIES = ("Segoe Fluent Icons", "Segoe MDL2 Assets")
_FILES = ("SegoeIcons.ttf", "segmdl2.ttf")  # the same two fonts, as files for Pillow
_UNKNOWN = object()
_family = _UNKNOWN  # the installed fonts are the system's, so one lookup serves every window
_file = _UNKNOWN


def family(widget) -> str | None:
    """The icon font installed on this system, or None."""
    global _family
    if _family is _UNKNOWN:
        installed = set(tkfont.families(widget))
        _family = next((name for name in _FAMILIES if name in installed), None)
    return _family


def _font_file() -> str | None:
    global _file
    if _file is _UNKNOWN:
        fonts = os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts")
        paths = (os.path.join(fonts, name) for name in _FILES)
        _file = next((p for p in paths if os.path.isfile(p)), None) if os.name == "nt" else None
    return _file


def label(parent, name: str, size: int, **options) -> tk.Label | None:
    """A label showing the icon ``name`` at ``size`` points, or None without an icon font."""
    font = family(parent)
    if font is None:
        return None
    return tk.Label(parent, text=GLYPHS[name], font=(font, size), bd=0, **options)


def photo(master, name: str, size: int, color: str, gap: int = 0):
    """The icon ``name`` as a ``size`` pixel square image in ``color`` on a clear
    background, then ``gap`` clear pixels on its right to space it from a label's
    text, for a ttk widget's ``image`` option; None without an icon font."""
    path = _font_file()
    if path is None:
        return None
    from PIL import Image, ImageDraw, ImageFont, ImageTk

    try:
        font = ImageFont.truetype(path, size)
        # Through Tk, so any Tk colour works (a style lookup gives a Tcl object, not a string).
        fill = tuple(c >> 8 for c in master.winfo_rgb(str(color)))
    except (OSError, tk.TclError):
        return None
    image = Image.new("RGBA", (size + gap, size), (0, 0, 0, 0))
    # Icon fonts draw each glyph in an em square, so the font size is the box size.
    ImageDraw.Draw(image).text((size / 2, size / 2), GLYPHS[name], font=font, fill=fill, anchor="mm")
    return ImageTk.PhotoImage(image, master=master)
