"""Icons for buttons and dialogs.

Windows ships an icon font: Segoe Fluent Icons on 11, Segoe MDL2 Assets on 10, with
the same code points. Other systems have none, so the same icons are drawn there.
"""

from __future__ import annotations

import io
import math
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


def label(parent, name: str, size: int, **options) -> tk.Label:
    """A label showing the icon ``name`` at ``size`` points."""
    font = family(parent)
    if font is None:
        made = tk.Label(parent, bd=0, **options)
        made.image = drawn(parent, name, round(made.winfo_fpixels(f"{size}p")), made.cget("fg"))
        made.configure(image=made.image)
        return made
    return tk.Label(parent, text=GLYPHS[name], font=(font, size), bd=0, **options)


def photo(master, name: str, size: int, color: str, gap: int = 0):
    """The icon ``name`` as a ``size`` pixel square image in ``color`` on a clear
    background, then ``gap`` clear pixels on its right to space it from a label's
    text, for a ttk widget's ``image`` option."""
    path = _font_file()
    if path is not None:
        from PIL import Image, ImageDraw, ImageFont

        try:
            font = ImageFont.truetype(path, size)
        except OSError:
            pass
        else:
            image = Image.new("RGBA", (size + gap, size), (0, 0, 0, 0))
            # Icon fonts draw each glyph in an em square, so the font size is the box size.
            ImageDraw.Draw(image).text(
                (size / 2, size / 2), GLYPHS[name], font=font, fill=_rgb(master, color), anchor="mm"
            )
            return _tk_image(master, image)
    return drawn(master, name, size, color, gap)


def _rgb(master, color) -> tuple:
    # Through Tk, so any Tk colour works (a style lookup gives a Tcl object, not a string).
    return tuple(c >> 8 for c in master.winfo_rgb(str(color)))


def _tk_image(master, image) -> tk.PhotoImage:
    """As PNG data, which Tk reads itself: Pillow's Tk bridge is missing from some
    Linux builds (see utils.img_utils.tk_photo_from_rgb)."""
    data = io.BytesIO()
    image.save(data, "PNG")
    return tk.PhotoImage(master=master, data=data.getvalue(), format="png")


def drawn(master, name: str, size: int, color, gap: int = 0):
    """The icon ``name`` like ``photo``, but always drawn: one of GLYPHS, or one for
    turning or flipping a picture ("turn_left", "turn_right", "flip_h", "flip_v").
    Drawn with Pillow (4x, scaled down)."""
    from PIL import Image, ImageDraw

    fill = _rgb(master, color)
    side = size * 4
    # Clear, in the icon's own colour: scaling down then leaves no dark fringe.
    image = Image.new("RGBA", (side, side), fill + (0,))
    draw = ImageDraw.Draw(image)
    ink = fill + (255,)
    centre, stroke = side / 2, max(1, round(side * 0.09))
    if name in GLYPHS:
        _draw_glyph(draw, name, side, ink, fill + (0,))
    elif name.startswith("turn"):
        # Clockwise from the right to just past the top, then the arrow's head.
        radius, end, head = side * 0.33, math.radians(285), side * 0.2
        outer = radius + stroke / 2
        draw.arc((centre - outer, centre - outer, centre + outer, centre + outer), 0, 285, fill=ink, width=stroke)

        def at(r, ahead=0.0):
            x = centre + r * math.cos(end) - ahead * math.sin(end)
            return (x, centre + r * math.sin(end) + ahead * math.cos(end))

        draw.polygon([at(radius - head), at(radius + head), at(radius, head * 1.3)], fill=ink)
        if name == "turn_left":
            image = image.transpose(Image.FLIP_LEFT_RIGHT)
    else:
        # A mirror line between a filled triangle and its outlined image.
        thin = max(1, stroke * 2 // 3)
        draw.line((centre, side * 0.08, centre, side * 0.92), fill=ink, width=thin)
        near, far, top, bottom = side * 0.14, side * 0.44, side * 0.22, side * 0.78
        draw.polygon([(centre - near, top), (centre - near, bottom), (centre - far, bottom)], fill=ink)
        mirrored = [(centre + near, top), (centre + near, bottom), (centre + far, bottom)]
        draw.line([*mirrored, *mirrored[:2]], fill=ink, width=thin, joint="curve")
        if name == "flip_v":
            image = image.transpose(Image.ROTATE_90)
    spaced = Image.new("RGBA", (size + gap, size), fill + (0,))
    spaced.paste(image.resize((size, size), Image.LANCZOS), (0, 0))
    return _tk_image(master, spaced)


def _draw_glyph(draw, name: str, side: int, ink, clear) -> None:
    """One of GLYPHS in outline, like the icon fonts' own, on a ``side`` pixel square."""
    stroke = max(1, round(side * 0.075))

    def at(*points):
        return [(x * side, y * side) for x, y in points]

    def outline(*points):
        path = at(*points)
        draw.line([*path, *path[:2]], fill=ink, width=stroke, joint="curve")

    def circle(x, y, r, fill=None, width=stroke):
        box = [(x - r) * side, (y - r) * side, (x + r) * side, (y + r) * side]
        draw.ellipse(box, fill=fill, outline=ink, width=width)

    if name == "home":
        roof = ((0.1, 0.46), (0.5, 0.1), (0.9, 0.46))
        outline(*roof, (0.9, 0.9), (0.62, 0.9), (0.62, 0.6), (0.38, 0.6), (0.38, 0.9), (0.1, 0.9))
    elif name == "settings":
        teeth = []
        for i in range(8):
            for offset, r in ((-15, 0.34), (-9, 0.45), (9, 0.45), (15, 0.34)):
                t = math.radians(i * 45 + offset)
                teeth.append((0.5 + r * math.cos(t), 0.5 + r * math.sin(t)))
        outline(*teeth)
        circle(0.5, 0.5, 0.15)
    elif name == "config":  # sliders
        for y, knob in ((0.2, 0.68), (0.5, 0.32), (0.8, 0.62)):
            draw.line(at((0.06, y), (0.94, y)), fill=ink, width=stroke)
            circle(knob, y, 0.115, fill=clear)
    elif name == "face":
        circle(0.5, 0.5, 0.43)
        for x in (0.35, 0.65):
            circle(x, 0.41, 0.055, fill=ink)
        draw.arc([0.28 * side, 0.3 * side, 0.72 * side, 0.73 * side], 25, 155, fill=ink, width=stroke)
    else:  # warning
        outline((0.5, 0.1), (0.94, 0.88), (0.06, 0.88))
        draw.line(at((0.5, 0.38), (0.5, 0.62)), fill=ink, width=stroke)
        circle(0.5, 0.75, 0.045, fill=ink)
