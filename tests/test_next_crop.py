# The optional crop, flips and turns of the camera pictures for NEXT

from types import SimpleNamespace
from unittest.mock import MagicMock

import numpy as np
import pytest

from config import EyeTrackCameraConfig, EyeTrackConfig, EyeTrackSettingsConfig
from eye import EyeId
from next_processing import NextProcessingMixin
from settings.base_settings import BaseSettingsWidget
from settings.modules.next_crop_module import NextCropModule, drag_box
from tests.tk_support import tk_module_root, tk_root  # noqa: F401
from utils.img_utils import eye_frame
from utils.next_view import WHOLE, NextView, clean_crop, crop_from_seen, crop_to_seen, next_view

ON = SimpleNamespace(gui_next_crop_enabled=True)
TURNS = (0, 90, 180, 270)


def picture(height=40, width=60):
    return np.arange(height * width * 3, dtype=np.uint32).reshape(height, width, 3).astype(np.uint8)


def test_off_by_default_and_the_frame_is_untouched():
    settings, camera = EyeTrackSettingsConfig(), EyeTrackCameraConfig()
    assert settings.gui_next_crop_enabled is False
    camera.next_crop, camera.next_flip_v = [0.1, 0.1, 0.5, 0.5], True
    assert next_view(settings, camera) is None
    raw = picture()
    assert eye_frame(raw, "standard", True, 0, next_view(settings, camera)) is raw


def test_the_mirror_applies_on_its_own_like_the_rotation():
    settings, camera = EyeTrackSettingsConfig(), EyeTrackCameraConfig()
    camera.next_crop, camera.next_flip_h, camera.next_flip_v = [0.1, 0.1, 0.5, 0.5], True, True
    assert next_view(settings, camera) == NextView(None, True, False)
    settings.gui_next_crop_enabled = True
    assert next_view(settings, camera) == NextView((0.1, 0.1, 0.5, 0.5), True, True)
    settings.gui_next_crop_enabled = False
    camera.capture_source = "hmd://left"
    assert next_view(settings, camera) is None


def test_on_with_nothing_set_is_the_same_as_off():
    assert next_view(ON, EyeTrackCameraConfig()) is None


@pytest.mark.parametrize("bad", [None, [], [1, 2], "abcd", [0, 0, 0, 1], [float("nan"), 0, 1, 1], [0, 0, 1, 1], 5])
def test_no_crop(bad):
    assert clean_crop(bad) is None


def test_invalid_crop_values_are_ignored():
    assert clean_crop("0012") is None
    assert clean_crop([10**400, 0, 0.5, 0.5]) is None


@pytest.mark.parametrize("bad", ["[0, 0, NaN, 1]", "[0, 0, true, 0.5]", "[0.2, 0.3]"])
def test_invalid_saved_crop_does_not_cost_other_camera_settings(tmp_path, bad):
    path = tmp_path / "settings.json"
    path.write_text('{"left_eye":{"rotation_angle":90,"next_crop":' + bad + "}}", encoding="utf-8")
    config, dropped = EyeTrackConfig._load_file(str(path))
    assert dropped == ["left_eye.next_crop"]
    assert config.left_eye.rotation_angle == 90
    assert config.left_eye.next_crop is None
    assert EyeTrackCameraConfig(next_crop=[0, 0, 0.5, 1]).next_crop == [0, 0, 0.5, 1]


def test_a_crop_is_kept_in_the_picture():
    x, y, w, h = clean_crop([0.95, -1, 0.5, 0.01])
    assert (x, y, w, h) == pytest.approx((0.5, 0, 0.5, 0.1))


@pytest.mark.parametrize("turn", TURNS)
@pytest.mark.parametrize("flip_h", (False, True))
@pytest.mark.parametrize("flip_v", (False, True))
def test_next_gets_what_is_in_the_box(turn, flip_h, flip_v):
    # The box drawn on the picture as seen is the picture NEXT gets
    raw = picture()
    seen = eye_frame(raw, "standard", True, turn, NextView(None, flip_h, flip_v))
    box = (0.1, 0.2, 0.5, 0.3)
    crop = crop_from_seen(box, turn, flip_h, flip_v)
    assert crop_to_seen(crop, turn, flip_h, flip_v) == pytest.approx(box)
    height, width = seen.shape[:2]
    expected = seen[round(0.2 * height) : round(0.5 * height), round(0.1 * width) : round(0.6 * width)]
    np.testing.assert_array_equal(
        eye_frame(raw, "standard", True, turn, NextView(clean_crop(crop), flip_h, flip_v)), expected
    )


@pytest.mark.parametrize("turn", TURNS)
@pytest.mark.parametrize("flip_h", (False, True))
@pytest.mark.parametrize("flip_v", (False, True))
@pytest.mark.parametrize("gray", (False, True))
def test_flips_come_after_the_turn_and_leave_the_cameras_frame_alone(turn, flip_h, flip_v, gray):
    raw = picture(40, 40)[:, :, 0] if gray else picture()
    before = raw.copy()
    expected = np.rot90(raw, turn // 90)
    expected = expected[:, ::-1] if flip_h else expected
    expected = expected[::-1] if flip_v else expected
    np.testing.assert_array_equal(eye_frame(raw, "standard", True, turn, NextView(None, flip_h, flip_v)), expected)
    np.testing.assert_array_equal(raw, before)


def test_a_bigscreen_crop_is_of_the_eyes_own_half():
    raw = picture()
    view = NextView((0.0, 0.0, 0.5, 1.0))
    np.testing.assert_array_equal(eye_frame(raw, "bigscreen", False, 0, view), raw[:, 30:45])


def test_dragging():
    grips = (0.05, 0.05)
    # No crop yet: inside draws a new box, an edge pulls that edge in
    assert drag_box(WHOLE, (0.2, 0.2), (0.6, 0.7), *grips) == pytest.approx((0.2, 0.2, 0.4, 0.5))
    assert drag_box(WHOLE, (0.0, 0.5), (0.3, 0.5), *grips) == pytest.approx((0.3, 0, 0.7, 1))
    box = (0.2, 0.2, 0.4, 0.4)
    assert drag_box(box, (0.4, 0.4), (0.5, 0.9), *grips) == pytest.approx((0.3, 0.6, 0.4, 0.4))  # move
    assert drag_box(box, (0.6, 0.6), (0.9, 0.8), *grips) == pytest.approx((0.2, 0.2, 0.7, 0.6))  # corner
    assert drag_box(box, (0.6, 0.4), (0.0, 0.4), *grips) == pytest.approx((0.2, 0.2, 0.1, 0.4))  # smallest
    assert drag_box(box, (0.8, 0.8), (1.5, 1.5), *grips) == pytest.approx((0.8, 0.8, 0.2, 0.2))  # outside


def test_small_box_has_room_to_move_and_resize_on_a_wide_picture():
    box, grips = (0.1, 0.1, 0.1, 0.1), (7 / 132, 7 / 66)
    assert drag_box(box, (0.15, 0.15), (1, 1), *grips) == pytest.approx((0.9, 0.9, 0.1, 0.1))
    assert drag_box(box, (0.2, 0.2), (0.5, 0.4), *grips) == pytest.approx((0.1, 0.1, 0.4, 0.3))


def test_the_preview_follows_a_change_without_a_new_frame():
    eye = NextProcessingMixin.__new__(type("Eye", (NextProcessingMixin,), {}))
    eye.settings = SimpleNamespace(gui_setup_mode="standard", gui_next_crop_enabled=True)
    eye.config = EyeTrackCameraConfig()
    eye.eye_id, eye.current_raw_frame = EyeId.LEFT, picture()
    eye._next_frame = (eye.current_raw_frame, "standard", 0, None, eye.current_raw_frame)
    assert eye._next_preview_frame() is eye.current_raw_frame
    eye.config.next_crop = [0.0, 0.0, 0.5, 0.5]
    assert eye._next_preview_frame().shape == (20, 30, 3)


class _Var(SimpleNamespace):
    def set(self, value):
        self.value = value


@pytest.fixture
def panel(tk_root):  # noqa: F811
    config = EyeTrackConfig()
    main_config = SimpleNamespace(save=MagicMock())
    config.settings.gui_next_crop_enabled = True
    eye = SimpleNamespace(
        eye_id=EyeId.LEFT,
        config=config.left_eye,
        ransac=SimpleNamespace(current_raw_frame=picture()),
        rotation_var=_Var(value=0),
    )
    module = NextCropModule(config=config.settings, settings=main_config, widget_id=EyeId.SETTINGS)
    module.eye_widgets = [eye]
    module.build(tk_root)
    module._eyes[0].refresh()
    return SimpleNamespace(module=module, eye=eye, crop=module._eyes[0], config=main_config)


def test_the_controls_show_only_while_on(panel):
    var = panel.module.tk_vars[panel.module.gui_next_crop_enabled]
    assert panel.module._body.winfo_manager() == "pack"
    var.set(False)
    assert panel.module._body.winfo_manager() == ""
    assert panel.module.validate(panel.module.get_values_map()).changes == {"gui_next_crop_enabled": False}


def test_a_drag_is_stored_once_at_its_end(panel):
    crop = panel.crop
    x, y, width, height = crop._area()

    def at(fx, fy):
        return SimpleNamespace(x=x + fx * width, y=y + fy * height)

    crop._press(at(0.25, 0.25))
    crop._drag(at(0.75, 0.75))
    assert panel.eye.config.next_crop is None and not panel.config.save.called
    crop._release(at(0.75, 0.75))
    assert panel.eye.config.next_crop == pytest.approx([0.25, 0.25, 0.5, 0.5], abs=0.01)
    panel.config.save.assert_called_once()


def test_turning_updates_the_rotation_slider_and_turns_the_way_it_is_seen(panel):
    crop, eye = panel.crop, panel.eye
    crop._turn(True)
    assert eye.config.rotation_angle == eye.rotation_var.value == 270
    crop._flips["next_flip_h"].set(True)
    crop._set_flip("next_flip_h")
    before = eye_frame(eye.ransac.current_raw_frame, "standard", True, 270, NextView(None, True, False))
    crop._turn(True)
    after = eye_frame(
        eye.ransac.current_raw_frame, "standard", True, eye.config.rotation_angle, NextView(None, True, False)
    )
    np.testing.assert_array_equal(after, np.rot90(before, -1))


def test_reset_keeps_the_turn(panel):
    config = panel.eye.config
    config.next_crop, config.next_flip_v, config.rotation_angle = [0.2, 0.2, 0.3, 0.3], True, 90
    panel.crop._reset()
    assert (config.next_crop, config.next_flip_h, config.next_flip_v) == (None, False, False)
    assert config.rotation_angle == 90


def test_quick_toggle_and_external_update(tk_root, monkeypatch):  # noqa: F811
    config = EyeTrackConfig()
    save = MagicMock()
    monkeypatch.setattr(EyeTrackConfig, "save", save)
    page = BaseSettingsWidget(EyeId.ALGOSETTINGS, config, [NextCropModule])
    page.build(tk_root)
    module = page.initialized_modules[0]
    check = module._body.master.winfo_children()[0]
    check.invoke()
    page.render_tick()
    check.invoke()
    page.flush_pending_save()
    assert save.call_count == 2
    assert not config.settings.gui_next_crop_enabled
    config.update({"gui_next_crop_enabled": True})
    assert module._body.winfo_manager() == "pack"
    assert module.validate(module.get_values_map()).changes == {}


def test_camera_reconnect_and_quest_pass_do_not_show_a_stale_picture(panel):
    eye, crop = panel.eye, panel.crop
    eye.started = lambda: True
    status = SimpleNamespace(name="DISCONNECTED")
    eye._effective_camera_status = lambda: status
    crop.refresh()
    assert crop._picture is None
    status.name = "CONNECTED"
    eye.config.next_flip_h = True
    eye.config.capture_source = "hmd://left"
    crop.refresh()
    assert crop._picture is None and next_view(ON, eye.config) is None
    assert all(button.instate(["disabled"]) for button in crop._buttons.winfo_children())
    eye.config.capture_source = "hmdcam://left"
    eye.ransac.current_raw_frame = picture()[:, :, 0]
    crop.refresh()
    assert crop._picture.shape == (88, 132, 3)
    assert crop._flips["next_flip_h"].get()
    assert all(button.instate(["!disabled"]) for button in crop._buttons.winfo_children())


@pytest.mark.parametrize("flip_h, flip_v", [(False, False), (True, False), (False, True), (True, True)])
def test_turn_is_a_visible_quarter_turn_from_a_slider_angle(panel, flip_h, flip_v):
    eye, crop = panel.eye, panel.crop
    eye.config.next_flip_h, eye.config.next_flip_v = flip_h, flip_v
    eye.config.rotation_angle = 10 if flip_h == flip_v else 80
    crop.refresh()
    before = crop._picture
    crop._turn(True)
    np.testing.assert_array_equal(crop._picture, np.rot90(before, -1))


def test_a_change_of_picture_cancels_a_drag(panel):
    crop = panel.crop
    crop._press(SimpleNamespace(x=30, y=40))
    crop._drag(SimpleNamespace(x=70, y=80))
    panel.eye.config.rotation_angle = 90
    crop.refresh()
    crop._release(SimpleNamespace(x=70, y=80))
    assert panel.eye.config.next_crop is None
    panel.config.save.assert_not_called()


def test_hidden_preview_skips_refresh(panel):
    panel.crop.refresh = MagicMock()
    panel.module.render_tick()
    panel.crop.refresh.assert_not_called()


@pytest.mark.parametrize("turn", TURNS)
@pytest.mark.parametrize("flip_h, flip_v", [(False, False), (True, False), (False, True), (True, True)])
def test_drag_to_last_pixel_restores_full_picture(panel, turn, flip_h, flip_v):
    crop, config = panel.crop, panel.eye.config
    config.rotation_angle, config.next_flip_h, config.next_flip_v = turn, flip_h, flip_v
    config.next_crop = list(crop_from_seen((0, 0, 0.5, 0.5), turn, flip_h, flip_v))
    crop.refresh()
    x, y, w, h = crop._area()
    crop._press(SimpleNamespace(x=x + w // 2, y=y + h // 2))
    crop._drag(SimpleNamespace(x=x + w - 5, y=y + h - 5))
    crop._release(SimpleNamespace(x=x + w - 1, y=y + h - 1))
    assert config.next_crop is None
    panel.config.save.assert_called_once()
