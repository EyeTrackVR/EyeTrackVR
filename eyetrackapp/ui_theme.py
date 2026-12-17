# The app's colours, dark (the default) or light (Settings > Light mode)

from __future__ import annotations

import logging
import tkinter as tk

logger = logging.getLogger(__name__)

DARK = {
    # sv_ttk's dark theme
    "bg": "#18171c",
    "fg": "#ebe9f0",
    "accent": "#b5a0ee",
    # Text that matters less than the rest
    "muted": "#9a98a2",
    # Raised areas on the page (camera pictures, visualizers) and their edges
    "surface": "#211f27",
    "panel": "#2a2731",
    "border": "#3d3a47",
    "grid": "#36333f",
    # The visualizers: eyelid bar in the accent, eyebrow bar a quieter shade of it
    "brow": "#8a78cf",
    "gaze_dot": "#f4f2ff",
    "fail_bg": "#3a2428",
    "fail_fg": "#ff9aaa",
    # Manual eyelid tuning: the blink and wide-eye points, and the live reading
    "blink_point": "#ff8a8a",
    "blink_zone": "#4a2a32",
    "wide_point": "#8ae0a0",
    "wide_zone": "#24402e",
    "live": "#ffd84a",
    "off_scale": "#1d1b22",
    # Tooltips and long text (agreements, bug reports)
    "tooltip_bg": "#24222a",
    "tooltip_fg": "#ebe9f0",
    "tooltip_border": "#3d3a47",
    "text_bg": "#211f27",
    "text_fg": "#dcd9e3",
    "text_select": "#4b3d8f",
    "heading": "#ffffff",
    "danger": "#ff8f8f",
}

LIGHT = {
    # sv_ttk's light theme
    "bg": "#faf9f7",
    "fg": "#1f1d26",
    "accent": "#6750c8",
    "muted": "#6b6873",
    "surface": "#efedf2",
    "panel": "#ffffff",
    "border": "#cfcbd8",
    "grid": "#e2dfe8",
    "brow": "#9a88e0",
    "gaze_dot": "#2b2540",
    "fail_bg": "#fbe4e6",
    "fail_fg": "#b3261e",
    "blink_point": "#c62828",
    "blink_zone": "#f6d9dc",
    "wide_point": "#2e7d32",
    "wide_zone": "#d8efdb",
    "live": "#b07d00",
    "off_scale": "#e7e4ec",
    "tooltip_bg": "#ffffff",
    "tooltip_fg": "#1f1d26",
    "tooltip_border": "#cfcbd8",
    "text_bg": "#ffffff",
    "text_fg": "#1f1d26",
    "text_select": "#d6ccf5",
    "heading": "#1f1d26",
    "danger": "#c62828",
}

_palette = DARK


def set_light(light: bool) -> str:
    # Choose the mode (at startup, before building windows)
    global _palette
    _palette = LIGHT if light else DARK
    return "light" if light else "dark"


def is_light() -> bool:
    return _palette is LIGHT


def color(name: str) -> str:
    return _palette[name]


# ttk repeats each small image's middle, one slow draw per repeat: wider images look the same and need fewer
_WIDE_IMAGES_TCL = r"""
namespace eval ::etvr_wide {
  variable theme {}
  variable made
  array set made {}

  proc repeats {room target} {
    expr {$room > 0 ? max(1, $target / $room) : 1}
  }

  proc widen {img left top right bottom sticky} {
    variable made
    set key [list $img $left $top $right $bottom $sticky]
    if {[info exists made($key)]} { return $made($key) }
    set w [image width $img]
    set h [image height $img]
    set x2 [expr {$w - $right}]
    set y2 [expr {$h - $bottom}]
    set across [expr {[string match *e* $sticky] && [string match *w* $sticky]}]
    set down [expr {[string match *n* $sticky] && [string match *s* $sticky]}]
    set nx [expr {$across ? [repeats [expr {$x2 - $left}] 256] : 1}]
    set ny [expr {$down ? [repeats [expr {$y2 - $top}] [expr {$across && $h < 40 ? 64 : 256}]] : 1}]
    set X2 [expr {$left + ($x2 - $left) * $nx}]
    set Y2 [expr {$top + ($y2 - $top) * $ny}]
    set W [expr {$X2 + $right}]
    set H [expr {$Y2 + $bottom}]
    set wide [image create photo -width $W -height $H]
    foreach {y0 y1 Y0 Y1} [list 0 $top 0 $top $top $y2 $top $Y2 $y2 $h $Y2 $H] {
      foreach {x0 x1 X0 X1} [list 0 $left 0 $left $left $x2 $left $X2 $x2 $w $X2 $W] {
        if {$x0 < $x1 && $y0 < $y1} {
          $wide copy $img -from $x0 $y0 $x1 $y1 -to $X0 $Y0 $X1 $Y1 -compositingrule set
        }
      }
    }
    set made($key) $wide
  }

  proc widened {spec opts} {
    lassign [dict get $opts -border] left top right bottom
    if {$top eq {}} { set top $left }
    if {$right eq {}} { set right $left }
    if {$bottom eq {}} { set bottom $top }
    set sticky [expr {[dict exists $opts -sticky] ? [dict get $opts -sticky] : "nsew"}]
    set base [lindex $spec 0]
    set wide [list [widen $base $left $top $right $bottom $sticky]]
    foreach {state img} [lrange $spec 1 end] {
      lappend wide $state [widen $img $left $top $right $bottom $sticky]
    }
    # The element keeps asking for the small image's size
    dict set opts -width [image width $base]
    dict set opts -height [image height $base]
    list $wide $opts
  }

  proc style {args} {
    variable theme
    if {[lrange $args 0 1] eq {element create} && [lindex $args 3] eq "image"
        && [uplevel 1 {namespace current}] eq "::ttk::theme::sv_$theme"} {
      set opts [lrange $args 5 end]
      if {[dict exists $opts -border] && ![dict exists $opts -width] && ![dict exists $opts -height]} {
        if {![catch {widened [lindex $args 4] $opts} new]} {
          set args [list {*}[lrange $args 0 3] [lindex $new 0] {*}[lindex $new 1]]
        }
      }
    }
    uplevel 1 [list ::etvr_wide::ttk_style {*}$args]
  }
}
"""


def apply_ttk_theme(root, light: bool) -> None:
    # Set the mode and its ttk theme, with wide images (root must not have the theme yet)
    import sv_ttk

    name = set_light(light)
    swapped = False
    try:
        root.tk.eval(_WIDE_IMAGES_TCL)
        root.tk.call("set", "::etvr_wide::theme", name)
        root.tk.eval("rename ::ttk::style ::etvr_wide::ttk_style")
        swapped = True
        root.tk.eval("interp alias {} ::ttk::style {} ::etvr_wide::style")
    except tk.TclError:
        logger.debug("Could not widen the theme's images", exc_info=True)
    try:
        sv_ttk.set_theme(name, root)
    finally:
        if swapped:
            root.tk.eval("interp alias {} ::ttk::style {}; rename ::etvr_wide::ttk_style ::ttk::style")


def logo_tile(path, size: int, background=None, padding: float = 0.14, radius: float = 0.24):
    # The logo as a size square RGBA PIL image
    from PIL import Image, ImageDraw

    scale = 4  # draw large, then downsample: smooth corners and edges
    big = size * scale
    tile = Image.new("RGBA", (big, big), (0, 0, 0, 0) if background is None else background)
    shape = Image.new("L", (big, big), 0)
    ImageDraw.Draw(shape).rounded_rectangle((0, 0, big - 1, big - 1), radius=round(big * radius), fill=255)
    tile.paste(DARK["bg"], (0, 0), shape)
    inner = big - 2 * round(big * padding)
    logo = Image.open(path).convert("RGB").resize((inner, inner), Image.LANCZOS)
    # The logo's square is black: weight its pixels by brightness
    offset = (big - inner) // 2
    tile.paste(logo, (offset, offset), logo.convert("L"))
    return tile.resize((size, size), Image.LANCZOS)
