# The app's dark and light colours (Settings > Light mode)

import re

import pytest

import ui_theme
from config import EyeTrackSettingsConfig
from tests.tk_support import destroy, new_root


@pytest.fixture(autouse=True)
def back_to_dark():
    yield
    ui_theme.set_light(False)


def test_dark_is_the_default():
    assert EyeTrackSettingsConfig().gui_light_mode is False
    assert not ui_theme.is_light()


def test_both_modes_name_the_same_colours():
    # A colour only one mode defines would fail in the other at runtime
    assert set(ui_theme.DARK) == set(ui_theme.LIGHT)
    for palette in (ui_theme.DARK, ui_theme.LIGHT):
        assert all(re.fullmatch(r"#[0-9a-f]{6}", value) for value in palette.values())


def test_light_mode_switches_the_colours_and_the_ttk_theme():
    assert ui_theme.set_light(True) == "light"
    assert ui_theme.is_light() and ui_theme.color("bg") == ui_theme.LIGHT["bg"]
    assert ui_theme.set_light(False) == "dark"
    assert ui_theme.color("bg") == ui_theme.DARK["bg"]


@pytest.mark.parametrize("light", [False, True])
def test_wide_theme_images_change_no_widget_size(light):
    from tkinter import ttk

    import sv_ttk

    def sizes(apply):
        root = new_root()
        try:
            apply(root)
            root.update_idletasks()
            # The real ttk::style is back once the theme is loaded
            assert not root.tk.call("info", "commands", "::etvr_wide::ttk_style")
            widgets = [cls(root) for cls in (ttk.Button, ttk.Entry, ttk.Combobox, ttk.Spinbox, ttk.LabelFrame)]
            widgets += [ttk.Button(root, style="Accent.TButton", text="x"), ttk.Scrollbar(root), ttk.Scale(root)]
            made = root.tk.eval("expr {[info exists ::etvr_wide::made] ? [array size ::etvr_wide::made] : 0}")
            return ttk.Style(root).theme_use(), [(w.winfo_reqwidth(), w.winfo_reqheight()) for w in widgets], int(made)
        finally:
            destroy(root)

    theme, plain, _ = sizes(lambda root: sv_ttk.set_theme("light" if light else "dark", root))
    wide_theme, wide, made = sizes(lambda root: ui_theme.apply_ttk_theme(root, light))
    assert (wide_theme, wide) == (theme, plain)
    assert made > 0
