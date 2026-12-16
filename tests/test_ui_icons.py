"""Icons show on every system, with or without Windows' icon fonts."""

import pytest

import ui_icons
from tests.tk_support import tk_module_root, tk_root  # noqa: F401


@pytest.fixture(params=[True, False], ids=["icon font", "no icon font"])
def root(request, tk_root, monkeypatch):  # noqa: F811
    if not request.param:  # Linux, the Steam Frame, macOS
        monkeypatch.setattr(ui_icons, "_file", None)
        monkeypatch.setattr(ui_icons, "_family", None)
    return tk_root


def _inked(image):
    size = image.height()
    return sum(not image.transparency_get(x, y) for x in range(size) for y in range(size))


@pytest.mark.parametrize("name", ui_icons.GLYPHS)
def test_every_icon_has_a_picture_and_room_beside_it(root, name):
    image = ui_icons.photo(root, name, 16, "#ffffff", gap=5)
    assert (image.width(), image.height()) == (21, 16)
    assert 20 < _inked(image) < 16 * 16
    assert all(image.transparency_get(x, y) for x in range(17, 21) for y in range(16))


def test_the_warning_label_shows_something(root):
    label = ui_icons.label(root, "warning", 20, bg="#000000", fg="#ff0000")
    assert label.cget("text") or label.cget("image")
