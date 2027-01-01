# Recenter Eyes: the button, the request both eyes answer once

import time
from types import SimpleNamespace

import pytest

import calibration_state
import osc_calibrate_filter
import overlay_calibration
import tracking_actions
from calibration_state import var
from camera_widget import CameraWidget
from eye import EyeId
from osc.osc_message import OSCMessage, OSCMessageType
from quest_link import QUEST_SOURCE_PREFIX
from tests import interactive_overlay
from tests.next_stubs import next_processor
from tests.tk_support import tk_module_root, tk_root  # noqa: F401


pytestmark = pytest.mark.usefixtures("model_range_is_output_range")

SHARED = (SimpleNamespace(publish=lambda *_: None), None)  # what the shared model's path passes
LIMITS = {"gui_gaze_yaw_max_deg": 40.0, "gui_gaze_pitch_up_deg": 15.0, "gui_gaze_pitch_down_deg": 40.0}
# Smart Calib fits on angles (next_smartcal): identity, and one with the centre moved
FIT_W = [1.0, 0.0, 0.0, 1.0, 0.0, 1.0]


class _Timer:
    # threading.Timer that only fires when the test says so

    made: list = []

    def __init__(self, delay, function, args):
        self.delay, self.fire = delay, lambda: function(*args)
        _Timer.made.append(self)

    def start(self):
        pass


@pytest.fixture(autouse=True)
def state(monkeypatch):
    # Fresh recenter state, a clock the test moves and no real timers
    _Timer.made = []
    monkeypatch.setattr(calibration_state.threading, "Timer", _Timer)
    for name, value in (("recenter_id", 0), ("recenter_gaze", None), ("recenter_target", None), ("overlay_run", None)):
        monkeypatch.setattr(var, name, value)
    calibration_state.recenter_armed.clear()
    calibration_state.recenter_done.clear()
    now = [10.0]
    monkeypatch.setattr("next_processing.time.perf_counter", lambda: now[0])
    yield now
    calibration_state.recenter_armed.clear()
    calibration_state.recenter_done.clear()


def eye_pair(display=EyeId.BOTH, **settings):
    # Both NEXT eyes on one settings object, as in the app
    left = next_processor(EyeId.LEFT, gui_NEXT_calib_lids_brows=False, **LIMITS, **settings)
    right = next_processor(EyeId.RIGHT, gui_NEXT_calib_lids_brows=False)
    right.settings = left.settings
    for eye in (left, right):
        eye.baseconfig = SimpleNamespace(eye_display_id=display)
    return left, right


def frame(eye, x, y=0.0, **kw):
    eye._next_apply(x, y, 0.5, 0.8, 0.0, raw_gaze=(x, y), shared=SHARED, **kw)
    return eye.out_x, eye.out_y


def widget(settings, started=True, source="0", next_active=True, calibration_start_time=None):
    w = CameraWidget.__new__(CameraWidget)
    w.settings = settings
    w.config = SimpleNamespace(capture_source=source)
    w.cancellation_event = SimpleNamespace(is_set=lambda: not started)
    w.ransac = SimpleNamespace(
        calibration_start_time=calibration_start_time, _ellipse_collect_active=False, _next_active=next_active
    )
    return w


# -- one press, both eyes, once --


def test_next_waits_for_one_center_dot_then_settles_both_eyes(monkeypatch, state, tmp_path):
    left, right = eye_pair(gui_use_overlay_cal=True)
    launches = []
    worker = overlay_calibration.next_recenter_overlay
    monkeypatch.setattr(overlay_calibration, "next_recenter_overlay", launches.append)
    fake_overlay = interactive_overlay.install(monkeypatch, tmp_path, "")
    commands = fake_overlay()
    for eye in (widget(left.settings), widget(left.settings)):
        eye.osc_recenter_eyes(OSCMessage(type=OSCMessageType.EYE_INFO, data=True))
    assert frame(left, 0.7) == frame(right, 0.7) == pytest.approx((0.7, 0.0))
    (target,) = launches
    # Starting the runtime can outlast the original no-frames timer.
    state[0] += 3
    _Timer.made[0].fire()
    widget(left.settings).recenter_eyes()
    assert frame(right, 0.6) == frame(left, 0.6) == pytest.approx((0.6, 0.0))
    assert launches == [target] and left.settings.gui_recenter_eyes
    run = worker(target)
    try:
        deadline = time.monotonic() + 5
        while target.shown_at is None and time.monotonic() < deadline:
            time.sleep(0.01)
        assert target.shown_at == state[0]
        state[0] += 0.1
        assert frame(left, 0.5) == frame(right, 0.5) == pytest.approx((0.5, 0.0))
        state[0] += 0.15
        assert frame(right, 0.2) == pytest.approx((0.0, 0.0))
        assert left.settings.gui_recenter_eyes and run.thread.is_alive()
        # Neither end-pass nor quit has hidden the dot before the slower eye samples.
        assert commands.read_text().splitlines() == ["110", "98", "111 0.0000 0.0000"]
        assert frame(left, 0.3) == pytest.approx((0.1, 0.0))  # same shared reference
        assert not left.settings.gui_recenter_eyes
    finally:
        run.wait(timeout=5)
    assert fake_overlay.launched == [("interactive",)]
    assert commands.read_text().splitlines()[-1] == "200"
    assert not var.overlay_active and var.recenter_target is None
    assert not left.settings.gui_recenter_eyes and launches == [target]
    assert frame(left, 0.5) == frame(right, 0.5) == pytest.approx((0.3, 0.0))
    assert (left.dfr_x, right.dfr_x) == pytest.approx((0.3, 0.3))


def test_recenter_repeated_while_the_dot_closes_is_coalesced(monkeypatch):
    left, _ = eye_pair(gui_use_overlay_cal=True)
    monkeypatch.setattr(var, "overlay_active", False)
    assert calibration_state.begin_overlay_run(calibration_state.OVERLAY_RUN_RECENTER)
    try:
        # The eyes have cleared the request, but the previous overlay is still exiting.
        calibration_state.request_recenter(left.settings)
        assert not left.settings.gui_recenter_eyes and not _Timer.made
    finally:
        calibration_state.end_overlay_run()
    calibration_state.request_recenter(left.settings)
    assert left.settings.gui_recenter_eyes and len(_Timer.made) == 1


def test_a_center_dot_cannot_arm_a_later_request_or_capture_after_a_dropout(monkeypatch, state):
    left, _ = eye_pair(display=EyeId.LEFT, gui_use_overlay_cal=True)
    targets = []
    monkeypatch.setattr(overlay_calibration, "next_recenter_overlay", targets.append)
    calibration_state.request_recenter(left.settings)
    frame(left, 0.7)
    targets[0].shown()
    targets[0].close()  # no frames after the dot
    state[0] += 2
    assert not left.settings.gui_recenter_eyes
    assert frame(left, 0.2) == pytest.approx((0.2, 0.0))
    calibration_state.request_recenter(left.settings)
    frame(left, 0.5)
    targets[0].shown()
    targets[0].close()
    _Timer.made[0].fire()
    state[0] += 0.3
    assert frame(left, 0.3) == pytest.approx((0.3, 0.0))
    assert left.settings.gui_recenter_eyes and len(targets) == 2
    targets[1].shown()
    state[0] += 0.3
    assert frame(left, 0.2) == pytest.approx((0.0, 0.0))
    assert not left.settings.gui_recenter_eyes


@pytest.mark.parametrize("failure", ["missing", "timeout", "busy"])
def test_no_center_dot_keeps_the_previous_center_and_allows_retry(monkeypatch, state, failure):
    left, right = eye_pair(gui_use_overlay_cal=False)
    recenter(state, left, right, x=0.1)
    left.settings.gui_use_overlay_cal = True
    launches = []
    center_worker = overlay_calibration.next_recenter_overlay
    monkeypatch.setattr(overlay_calibration, "next_recenter_overlay", launches.append)
    calibration_state.request_recenter(left.settings)
    frame(left, 0.7), frame(right, 0.7)
    (target,) = launches

    def missing(*args, **kwargs):
        raise FileNotFoundError

    if failure == "busy":
        monkeypatch.setattr(var, "overlay_active", True)
    elif failure == "missing":
        monkeypatch.setattr(overlay_calibration, "OverlaySession", missing)
    else:
        from unittest.mock import MagicMock

        session = MagicMock()
        session.__enter__.return_value.wait_for.side_effect = TimeoutError
        monkeypatch.setattr(overlay_calibration, "OverlaySession", lambda *a, **k: session)
    center_worker(target).wait(timeout=5)
    assert var.overlay_active == (failure == "busy")
    assert not left.settings.gui_recenter_eyes
    assert frame(left, 0.4) == frame(right, 0.4) == pytest.approx((0.3, 0.0))
    calibration_state.request_recenter(left.settings)
    frame(right, 0.6)
    assert len(launches) == 2


def test_a_worker_that_cannot_start_releases_the_request(monkeypatch):
    def unavailable(target):
        raise RuntimeError("cannot start new thread")

    monkeypatch.setattr(overlay_calibration, "next_recenter_overlay", unavailable)
    left, right = eye_pair(gui_use_overlay_cal=True)
    calibration_state.request_recenter(left.settings)
    assert frame(left, 0.4) == frame(right, 0.4) == pytest.approx((0.4, 0.0))
    assert var.recenter_target is None and not left.settings.gui_recenter_eyes


def test_one_request_centres_both_eyes_once_and_clears(state):
    left, right = eye_pair()
    calibration_state.request_recenter(left.settings)
    for _ in range(4):
        frame(left, 0.2, 0.1), frame(right, 0.2, 0.1)
        state[0] += 0.1
    assert not left.settings.gui_recenter_eyes
    assert frame(left, 0.2, 0.1) == frame(right, 0.2, 0.1) == pytest.approx((0.0, 0.0))
    # Looking away later is a gaze, not a new centre; foveation has the same centre
    assert frame(left, 0.5, 0.1) == frame(right, 0.5, 0.1) == pytest.approx((0.3, 0.0))
    assert (right.dfr_x, right.dfr_y) == pytest.approx((0.3, 0.0))


def test_the_eye_that_finishes_first_waits_for_a_slower_one(state):
    left, right = eye_pair()
    calibration_state.request_recenter(left.settings)
    frame(left, 0.2)
    state[0] += 0.3
    frame(left, 0.2)
    assert left.settings.gui_recenter_eyes  # the right eye has not had a frame yet
    frame(left, 0.9)  # done: what it looks at while waiting is not its centre
    frame(right, 0.2)
    state[0] += 0.3
    frame(right, 0.2)
    assert not left.settings.gui_recenter_eyes
    assert frame(left, 0.2) == frame(right, 0.2) == pytest.approx((0.0, 0.0))


def test_both_eyes_take_the_same_centre(state):
    # They finish on frames of their own; mid-movement those differ
    left, right = eye_pair()
    calibration_state.request_recenter(left.settings)
    frame(left, 0.2), frame(right, 0.2)
    state[0] += 0.3
    frame(left, 0.2), frame(right, 0.3)
    assert frame(left, 0.4) == frame(right, 0.4) == pytest.approx((0.2, 0.0))


def test_a_single_eye_does_not_wait(state):
    left, _ = eye_pair(display=EyeId.LEFT)
    calibration_state.request_recenter(left.settings)
    frame(left, 0.2)
    state[0] += 0.25
    frame(left, 0.2)
    assert not left.settings.gui_recenter_eyes


def test_an_eye_whose_camera_was_out_takes_the_centre_when_it_returns(state):
    left, right = eye_pair()
    calibration_state.request_recenter(left.settings)
    for _ in range(12):
        frame(left, 0.2)
        state[0] += 0.1
    assert not left.settings.gui_recenter_eyes  # waited a second, no longer
    assert frame(right, 0.5) == frame(left, 0.5) == pytest.approx((0.3, 0.0))


def test_a_request_nobody_answers_is_dropped(state):
    left, right = eye_pair()
    calibration_state.request_recenter(left.settings)
    (timer,) = _Timer.made
    assert timer.delay > calibration_state.RECENTER_MAX_WAIT_S
    timer.fire()
    assert not left.settings.gui_recenter_eyes
    # The camera comes back: where the eyes point now is not made the centre
    assert frame(left, 0.4) == pytest.approx((0.4, 0.0))


def test_an_old_timer_leaves_a_newer_request_alone():
    left, _ = eye_pair()
    calibration_state.request_recenter(left.settings)
    left.settings.gui_recenter_eyes = False  # answered
    calibration_state.request_recenter(left.settings)
    _Timer.made[0].fire()
    assert left.settings.gui_recenter_eyes
    _Timer.made[1].fire()
    assert not left.settings.gui_recenter_eyes


def test_an_eye_cut_off_mid_request_starts_the_next_one_afresh(state):
    # Its old start time would otherwise end the next request on its first frame
    left, right = eye_pair()
    calibration_state.request_recenter(left.settings)
    frame(left, 0.2)  # then its camera drops out
    _Timer.made[0].fire()
    state[0] += 60
    calibration_state.request_recenter(left.settings)
    frame(left, 0.3)
    assert left.settings.gui_recenter_eyes


def test_a_pupil_tracker_cut_off_mid_request_starts_the_next_one_afresh(monkeypatch, state, eyetrack_settings_config):
    from tests.test_osc_calibrate_filter import _processor

    settings = eyetrack_settings_config
    settings.gui_use_overlay_cal = False
    monkeypatch.setattr(osc_calibrate_filter.time, "perf_counter", lambda: state[0])
    eye = _processor(settings)
    calibration_state.request_recenter(settings)
    osc_calibrate_filter.cal.cal_osc(eye, 110.0, 115.0, 0.0)
    _Timer.made[0].fire()
    state[0] += 60
    calibration_state.request_recenter(settings)
    osc_calibrate_filter.cal.cal_osc(eye, 110.0, 115.0, 0.0)
    assert settings.gui_recenter_eyes
    state[0] += 0.3
    osc_calibrate_filter.cal.cal_osc(eye, 112.0, 115.0, 0.0)
    assert not settings.gui_recenter_eyes and eye.config.calib_XOFF == 112.0


def test_the_per_eye_modes_keep_a_deviation_also_across_a_dropout(state):
    left, right = eye_pair()
    calibration_state.request_recenter(left.settings)
    for _ in range(12):
        frame(left, 0.1, recenter_gaze=(0.1, 0.0))  # the dominant eye
        state[0] += 0.1
    assert frame(right, 0.3, recenter_gaze=(0.1, 0.0)) == pytest.approx((0.2, 0.0))


# -- with Smart Calib --


def calibrate(*eyes, shift=0.0):
    # What next_smartcal._apply_fit leaves on an eye
    for eye in eyes:
        eye._next_smartcal_w, eye._next_smartcal_b = list(FIT_W), [shift, 0.0]
        eye._next_smartcal_warp = "angle"


def recenter(state, *eyes, x):
    calibration_state.request_recenter(eyes[0].settings)
    for _ in range(3):
        for eye in eyes:
            frame(eye, x)
        state[0] += 0.15
    assert not eyes[0].settings.gui_recenter_eyes


def test_recentring_after_a_calibration_works_on_its_output(state):
    left, right = eye_pair()
    calibrate(left, right, shift=0.1)
    recenter(state, left, right, x=0.05)
    assert frame(left, 0.05) == frame(right, 0.05) == pytest.approx((0.0, 0.0))


def test_a_new_calibration_replaces_an_old_recenter(state):
    left, right = eye_pair()
    calibrate(left, right)
    recenter(state, left, right, x=0.1)  # the headset had slipped
    calibrate(left, right, shift=-0.1)  # the new fit reads that gaze as straight ahead
    assert frame(left, 0.1) == frame(right, 0.1) == pytest.approx((0.0, 0.0))
    assert (left.dfr_x, left.dfr_y) == pytest.approx((0.0, 0.0))
    frame(left, 0.1)
    assert left._next_recenter_offset_x == 0.0  # and it stays gone


def test_a_calibration_that_changes_nothing_keeps_the_recenter(state):
    left, right = eye_pair()
    calibrate(left, right)
    recenter(state, left, right, x=0.1)
    calibrate(left, right)  # e.g. the same stored fit loaded again
    assert frame(left, 0.1) == pytest.approx((0.0, 0.0))


def test_a_new_gaze_refinement_replaces_an_old_recenter(state):
    left, right = eye_pair(next_refine_gaze="before")
    recenter(state, left, right, x=0.1)
    left.settings.next_refine_gaze = "after"
    assert frame(left, 0.1) == pytest.approx((0.1, 0.0))


def test_the_calibration_captures_are_free_of_the_recenter(state):
    left, right = eye_pair()
    recenter(state, left, right, x=0.1)
    left._next_smartcal_trace = []
    frame(left, 0.4, 0.2)
    assert left._next_smartcal_trace[0][1:3] == (0.4, 0.2)


def test_the_centre_follows_a_flip_and_a_gaze_limit_changed_later(state):
    left, right = eye_pair()
    calibrate(left, right)
    recenter(state, left, right, x=0.1)
    left.settings.gui_flip_x_axis_left = True
    left.settings.gui_gaze_yaw_max_deg = 25.0
    assert frame(left, 0.1) == pytest.approx((0.0, 0.0))


@pytest.mark.parametrize("use_smartcal", [False, True])
def test_vertical_recenter_has_no_kink_across_raw_zero(state, use_smartcal):
    import math

    # 15 deg up / 40 deg down has a 3.13x tangent ratio; recentering must subtract in tangent space
    # BEFORE dividing by the asymmetric pitch limits so looking past raw y=0 has no slope jump.
    left, right = eye_pair()
    if use_smartcal:
        calibrate(left, right)
    tan_up = math.tan(math.radians(15.0))
    tan_dn = math.tan(math.radians(40.0))
    # Case 1: recenter while looking slightly above raw zero (tan_y0 = +0.10)
    raw_y0 = 0.10 / tan_up if not use_smartcal else 0.10
    calibration_state.request_recenter(left.settings)
    for _ in range(3):
        frame(left, 0.0, raw_y0), frame(right, 0.0, raw_y0)
        state[0] += 0.15
    assert not left.settings.gui_recenter_eyes
    assert frame(left, 0.0, raw_y0) == pytest.approx((0.0, 0.0))
    # Two equal downward tangent steps (-0.10 to raw 0, then -0.10 below raw 0) must scale equally by tan_dn.
    raw_zero = 0.0
    raw_neg = -0.10 / tan_dn if not use_smartcal else -0.10
    y_at_raw_zero = frame(left, 0.0, raw_zero)[1]
    dfr_at_raw_zero = left.dfr_y
    y_below_zero = frame(left, 0.0, raw_neg)[1]
    dfr_below_zero = left.dfr_y
    assert y_at_raw_zero == pytest.approx(-0.10 / tan_dn)
    assert y_below_zero == pytest.approx(-0.20 / tan_dn)
    assert dfr_at_raw_zero == pytest.approx(-0.10 / tan_dn)
    assert dfr_below_zero == pytest.approx(-0.20 / tan_dn)
    # Upward step (+0.10 above recentered zero) uses tan_up cleanly.
    raw_above = 0.20 / tan_up if not use_smartcal else 0.20
    assert frame(left, 0.0, raw_above)[1] == pytest.approx(0.10 / tan_up)
    # Case 2: recenter while looking slightly below raw zero (tan_y0 = -0.10) -> upward steps across raw 0 use tan_up.
    raw_y0_neg = -0.10 / tan_dn if not use_smartcal else -0.10
    calibration_state.request_recenter(left.settings)
    for _ in range(3):
        frame(left, 0.0, raw_y0_neg), frame(right, 0.0, raw_y0_neg)
        state[0] += 0.15
    assert frame(left, 0.0, raw_y0_neg)[1] == pytest.approx(0.0)
    assert frame(left, 0.0, 0.0)[1] == pytest.approx(0.10 / tan_up)
    raw_pos = 0.10 / tan_up if not use_smartcal else 0.10
    assert frame(left, 0.0, raw_pos)[1] == pytest.approx(0.20 / tan_up)
    # Flipping Y after recenter keeps zero at zero and negates cleanly.
    left.settings.gui_flip_y_axis = True
    assert frame(left, 0.0, raw_y0_neg)[1] == pytest.approx(0.0)
    assert frame(left, 0.0, 0.0)[1] == pytest.approx(-0.10 / tan_up)


@pytest.mark.parametrize("run", ["smartcal", "range_check", "refine"])
def test_pressing_during_a_calibration_does_nothing(monkeypatch, run):
    left, _ = eye_pair()
    monkeypatch.setattr(var, "overlay_run", run)
    trigger = widget(left.settings)
    trigger.recenter_eyes()
    trigger.osc_recenter_eyes(OSCMessage(type=OSCMessageType.EYE_INFO, data=True))
    assert not left.settings.gui_recenter_eyes and not _Timer.made
    assert widget(left.settings, calibration_start_time=1.0).calibrating()


def test_the_osc_trigger_is_one_request_for_both_eyes():
    left, _ = eye_pair()
    for eye in (widget(left.settings), widget(left.settings)):
        eye.osc_recenter_eyes(OSCMessage(type=OSCMessageType.EYE_INFO, data=True))
        eye.osc_recenter_eyes(OSCMessage(type=OSCMessageType.EYE_INFO, data=False))
    assert left.settings.gui_recenter_eyes and var.recenter_id == 1


# -- the button --


def button(root, *eyes):
    made = tracking_actions.RecenterButton(root, eyes)
    made.sync()
    return made


def test_the_button_recenters(tk_root):  # noqa: F811
    left, _ = eye_pair()
    button(tk_root, widget(left.settings), widget(left.settings)).invoke()
    assert left.settings.gui_recenter_eyes and var.recenter_id == 1


def test_the_button_works_with_one_eye(tk_root):  # noqa: F811
    left, _ = eye_pair()
    button(tk_root, widget(left.settings, started=False), widget(left.settings)).invoke()
    assert left.settings.gui_recenter_eyes


def test_without_a_camera_the_button_says_so(monkeypatch, tk_root):  # noqa: F811
    told = []
    monkeypatch.setattr(calibration_state, "_user_notifier", told.append)
    left, _ = eye_pair()
    button(tk_root, widget(left.settings, started=False)).invoke()
    assert told == ["status.no_camera"] and not left.settings.gui_recenter_eyes


def test_the_button_is_off_during_a_calibration(monkeypatch, tk_root):  # noqa: F811
    left, _ = eye_pair()
    made = button(tk_root, widget(left.settings))
    monkeypatch.setattr(var, "overlay_run", "smartcal")
    made.press()  # clicked before the next tick turned it off
    made.sync()
    assert made.instate(["disabled"]) and not left.settings.gui_recenter_eyes
    monkeypatch.setattr(var, "overlay_run", None)
    made.sync()
    assert made.instate(["!disabled"])


@pytest.mark.parametrize("next_active", [True, False])
def test_a_quest_can_only_be_recentred_with_next(tk_root, next_active):  # noqa: F811
    source = QUEST_SOURCE_PREFIX + "left"
    left, _ = eye_pair()
    made = button(tk_root, widget(left.settings, source=source, next_active=next_active))
    assert made.instate(["!disabled"]) is next_active


def test_the_row_wraps_when_the_window_is_too_narrow_for_it(tk_root):  # noqa: F811
    row = tracking_actions.ButtonRow(tk_root)
    row.place(x=0, y=0)
    names = ["Lancer la calibration", "Recentrer les yeux", "Effacer l'affinage des expressions"]
    made = [tracking_actions.ttk.Button(row, text=name) for name in names]
    for b in made:
        row.show(b)
    tk_root.update_idletasks()
    one_line = row.winfo_reqwidth()
    assert row.lines(one_line) == [made]
    assert row.lines(one_line - 1) == [made[:2], made[2:]]
    assert row.lines(10) == [[b] for b in made]  # never an empty line
    row._lay_out(row.lines(one_line - 1))
    tk_root.update_idletasks()
    assert row.winfo_reqwidth() < one_line
    row.show(made[2], False)
    tk_root.update_idletasks()
    assert not made[2].winfo_manager() and row.lines(one_line) == [made[:2]]
