# Smart Calib drives the overlay's interactive mode

import json
import math
import random
import socket
import sys
import time
from types import SimpleNamespace
from unittest.mock import Mock

import pytest

import gaze_capture
import next_smartcal
from calibration_state import request_overlay_stop, var
from eye import EyeId
from next_smartcal import NEXT_SMARTCAL_DOTS, SMARTCAL_SPACE_ANGLE, next_smartcal_dot_tangents, samples_from_recording
from tests import interactive_overlay
from tests.test_next_smartcal import GAZE_RANGE_LINE, _model
from utils import overlay_launch
from utils.overlay_launch import CMD_DOT, OverlaySession


@pytest.fixture(autouse=True)
def quick_run(monkeypatch):
    monkeypatch.setattr(next_smartcal, "READY_REST_S", 0.05)
    monkeypatch.setattr(next_smartcal, "REACTION_S", 0.0)
    monkeypatch.setattr(next_smartcal, "NEXT_SMARTCAL_CAPTURE_WINDOW_S", 0.04)
    monkeypatch.setattr(next_smartcal, "DOT_MIN_CAPTURE_S", 0.04)
    monkeypatch.setattr(next_smartcal, "DOT_DWELL_S", 0.1)
    monkeypatch.setattr(gaze_capture, "SETTLE_S", 0.03)


@pytest.fixture(autouse=True)
def announced(monkeypatch):
    # What the run told the user in the headset once it was done, as (text, success)
    notices = []
    monkeypatch.setattr(next_smartcal, "announce", lambda text, success, *_a: notices.append((text, success)))
    return notices


@pytest.fixture
def fake_overlay(monkeypatch, tmp_path):
    return interactive_overlay.install(monkeypatch, tmp_path, GAZE_RANGE_LINE)


class _Processor:
    # An eye processor whose trace holds a frame every FRAME_S up to the moment it is read

    FRAME_S = 0.002
    eye_id = EyeId.LEFT
    _next_smartcal_w = _next_smartcal_b = None

    def __init__(self, gaze_at):
        self.config = SimpleNamespace()
        self._frames = None
        self._gaze_at = gaze_at

    @property
    def _next_smartcal_trace(self):
        if self._frames is None:
            return None
        now = time.monotonic()
        at = self._frames[-1][0] + self.FRAME_S if self._frames else now
        while at <= now:
            gaze = self._gaze_at(at)
            if gaze is not None:
                self._frames.append((at, *gaze, 0.75, 0.5))
            at += self.FRAME_S
        return self._frames

    @_next_smartcal_trace.setter
    def _next_smartcal_trace(self, frames):
        self._frames = frames


class _Eye:
    # Looks at each dot from the moment the app tells the overlay to show it

    def __init__(self, monkeypatch, saccade_s=0.0, noise=0.0):
        self.saccade_s = saccade_s
        self.noise = noise  # of the camera image, per axis in raw gaze
        self._random = random.Random(7)
        self._looks = []  # (since, raw gaze on arrival)
        self.processor = _Processor(self._gaze_at)
        send = OverlaySession.send

        def look_and_send(session, code, *values):
            if code == CMD_DOT:
                self._looks.append((time.monotonic(), _model(*next_smartcal_dot_tangents(layout=[values])[0])))
            send(session, code, *values)

        monkeypatch.setattr(OverlaySession, "send", look_and_send)

    def _gaze_at(self, at):
        looks = [look for look in self._looks if look[0] <= at]
        if not looks:
            return None
        since, arrived = looks[-1]
        if at - since < self.saccade_s:
            # Still on the way, correcting: well off the dot and moving
            off = 0.1 if int((at - since) / 0.01) % 2 else -0.1
            return arrived[0] + off, arrived[1] - off
        if self.noise:
            return tuple(value + self._random.gauss(0.0, self.noise) for value in arrived)
        return arrived


SETTINGS = SimpleNamespace(gui_NEXT_gaze_mode="fused", gui_NEXT_calib_lids_brows=False)


def _port_is_free(port):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", port))


def test_the_app_shows_every_dot_then_fits_reports_and_records(fake_overlay, tmp_path, monkeypatch, announced):
    record = fake_overlay()
    eye = _Eye(monkeypatch)
    monkeypatch.setattr(overlay_launch, "sys", SimpleNamespace(platform="win32"))
    fit = next_smartcal._fit_next_smartcal

    def fit_after_closing(*args):
        _port_is_free(overlay_launch.OVERLAY_SIGNAL_PORT)
        return fit(*args)

    monkeypatch.setattr(next_smartcal, "_fit_next_smartcal", fit_after_closing)

    next_smartcal.next_smartcal_overlay([eye.processor], SETTINGS, Mock(), NEXT_SMARTCAL_DOTS).wait(timeout=30)

    # The dots spread over the range the eyes work in, not out to the output limits
    assert fake_overlay.launched == [
        ("interactive", "--coverage=0.9", "--max-deg=30", "--max-deg-up=20", "--max-deg-down=28")
    ]

    commands = record.read_text().splitlines()
    assert commands[0].startswith("50 Look at the dot|")
    # The centre dot comes up with the instruction, which goes away once the gaze rests on it
    assert commands[1:4] == ["110", "111 0.0000 0.0000", "98"]
    assert commands[4:-2] == [f"111 {x:.4f} {y:.4f}" for x, y in NEXT_SMARTCAL_DOTS[1:]]
    # The overlay closes right after the last dot
    assert commands[-2:] == ["119", "200"]
    assert announced == [("Calibration set", True)]
    assert eye.processor._next_smartcal_warp == SMARTCAL_SPACE_ANGLE
    assert not var.overlay_active
    _port_is_free(overlay_launch.OVERLAY_SIGNAL_PORT)

    # The run is recorded, and the recording replays to the same fit
    (path,) = (tmp_path / "smartcal").glob("*.json")
    recording = json.loads(path.read_text())
    assert recording["format"] == 2 and recording["layout"] == [list(dot) for dot in NEXT_SMARTCAL_DOTS]
    assert recording["gaze_range"] == [30.0, 15.0, -40.0, 0.0]
    kinds = [kind for _, kind, _ in recording["events"]]
    assert kinds[:4] == ["ready", "held", "capture", "captured"]
    assert kinds[4:] == ["show", "held", "capture", "captured"] * (len(NEXT_SMARTCAL_DOTS) - 1) + ["end"]
    assert recording["results"][0]["outcome"] == "applied" and recording["results"][0]["eye"] == "left"
    assert eye.processor._next_smartcal_trace is None

    samples = samples_from_recording(recording)["left"]
    assert sorted(samples) == list(range(len(NEXT_SMARTCAL_DOTS)))
    replayed = SimpleNamespace(
        eye_id=EyeId.LEFT,
        config=SimpleNamespace(),
        _next_smartcal_w=None,
        _next_smartcal_b=None,
        _next_smartcal_samples=samples,
    )
    layout = [tuple(dot) for dot in recording["layout"]]
    assert next_smartcal._fit_next_smartcal([replayed], Mock(), SETTINGS, tuple(recording["gaze_range"]), layout)
    # The recording rounds raw gaze to 5 decimals
    assert replayed._next_smartcal_w == pytest.approx(eye.processor._next_smartcal_w, abs=1e-4)


@pytest.fixture
def linux_result(monkeypatch, announced):
    # A Linux OpenVR compatibility layer, no SteamVR server. Exercise the real
    # announcement code against the same UDP process as the dot sequence.
    monkeypatch.setattr(overlay_launch, "sys", SimpleNamespace(platform="linux"))
    monkeypatch.setitem(sys.modules, "ovr.openvr_service", SimpleNamespace(_linux_process_running=lambda _: False))
    monkeypatch.setattr(next_smartcal, "announce", overlay_launch.announce)
    monkeypatch.setattr(overlay_launch, "RESULT_HOLD_S", 0.05)
    monkeypatch.setattr(overlay_launch, "show_toast", lambda *a, **kw: pytest.fail("second OpenVR session"))
    chimes, notices = [], []
    monkeypatch.setattr(overlay_launch, "PlaySound", lambda path, flags: chimes.append(path))
    monkeypatch.setattr(next_smartcal, "notify_user", notices.append)
    return chimes, notices


@pytest.mark.parametrize("success", [True, False])
def test_linux_shows_the_result_before_quitting_the_one_interactive_session(
    fake_overlay, linux_result, monkeypatch, success
):
    record = fake_overlay()
    eye = _Eye(monkeypatch)
    if not success:
        eye.processor._gaze_at = lambda at: (0.0, 0.0) if eye._looks else None
    next_smartcal.next_smartcal_overlay([eye.processor], SETTINGS, Mock(), notify=True).wait(timeout=30)

    chimes, notices = linux_result
    assert [args[0] for args in fake_overlay.launched] == ["interactive"]
    commands = record.read_text().splitlines()
    assert sum(c.startswith("111 ") for c in commands) == len(NEXT_SMARTCAL_DOTS)
    assert commands[-3:] == ["119", "50 Calibration set" if success else "50 Calibration failed", "200"]
    assert len(chimes) == int(success) and not notices
    assert (eye.processor._next_smartcal_w is not None) is success
    assert not var.overlay_active
    _port_is_free(overlay_launch.OVERLAY_SIGNAL_PORT)


def test_linux_result_display_error_keeps_the_fit_chimes_and_reports_on_desktop(
    fake_overlay, linux_result, monkeypatch
):
    record = fake_overlay()
    eye = _Eye(monkeypatch)
    send = OverlaySession.send_text

    def lose_display(session, code, text):
        if text == "Calibration set":
            raise OSError("runtime stopped")
        send(session, code, text)

    monkeypatch.setattr(OverlaySession, "send_text", lose_display)
    baseconfig = Mock()
    next_smartcal.next_smartcal_overlay([eye.processor], SETTINGS, baseconfig, notify=True).wait(timeout=30)

    chimes, notices = linux_result
    assert len(chimes) == 1 and notices == ["smartcal.applied"]
    assert eye.processor._next_smartcal_w is not None and baseconfig.save.called
    assert len(fake_overlay.launched) == 1 and record.read_text().splitlines()[-2:] == ["119", "200"]
    assert not var.overlay_active


def test_stopping_during_the_linux_result_card_closes_it_without_a_second_notice(
    fake_overlay, linux_result, monkeypatch
):
    record = fake_overlay()
    eye = _Eye(monkeypatch)
    send = OverlaySession.send_text

    def stop_on_result(session, code, text):
        send(session, code, text)
        if text == "Calibration set":
            request_overlay_stop()

    monkeypatch.setattr(OverlaySession, "send_text", stop_on_result)
    next_smartcal.next_smartcal_overlay([eye.processor], SETTINGS, Mock(), notify=True).wait(timeout=30)

    assert linux_result == ([], [])
    assert record.read_text().splitlines()[-3:] == ["119", "50 Calibration set", "200"]
    assert len(fake_overlay.launched) == 1 and not var.overlay_active
    _port_is_free(overlay_launch.OVERLAY_SIGNAL_PORT)


def test_a_dot_is_captured_once_the_gaze_rests_on_it(fake_overlay, monkeypatch):
    fake_overlay()
    eye = _Eye(monkeypatch, saccade_s=0.06)

    next_smartcal.next_smartcal_overlay([eye.processor], SETTINGS, Mock()).wait(timeout=30)

    for dot, (x, y) in enumerate(NEXT_SMARTCAL_DOTS):
        arrived = _model(*next_smartcal_dot_tangents(layout=[(x, y)])[0])
        samples = eye.processor._next_smartcal_samples[dot]
        assert samples and all(sample[:2] == pytest.approx(arrived) for sample in samples), dot


def test_every_dot_stays_up_equally_long_however_soon_the_gaze_rests(fake_overlay, tmp_path, monkeypatch):
    monkeypatch.setattr(next_smartcal, "DOT_DWELL_S", 0.3)
    monkeypatch.setattr(next_smartcal, "DOT_REST_TIMEOUT_S", 0.25)
    fake_overlay()
    eye = _Eye(monkeypatch)
    at_once = eye._gaze_at

    def now_and_then_slowly(at):
        # Every third dot the eye takes its time; the others it lands on at once
        looks = len([look for look in eye._looks if look[0] <= at])
        eye.saccade_s = 0.12 if looks % 3 == 0 else 0.0
        return at_once(at)

    eye.processor._gaze_at = now_and_then_slowly

    next_smartcal.next_smartcal_overlay([eye.processor], SETTINGS, Mock()).wait(timeout=60)

    (path,) = (tmp_path / "smartcal").glob("*.json")
    events = json.loads(path.read_text())["events"]
    held = {dot: at for at, kind, dot in events if kind == "held"}
    shown = {dot: at for at, kind, dot in events if kind == "show"}
    captured = {dot: at for at, kind, dot in events if kind == "capture"}
    waits = [captured[dot] - held[dot] for dot in sorted(captured)]
    assert max(waits) - min(waits) > 0.08  # the gaze did rest sooner on some dots than on others
    stays = [shown[dot + 1] - held[dot] for dot in sorted(held) if dot + 1 in shown]
    assert len(stays) == len(NEXT_SMARTCAL_DOTS) - 1
    assert min(stays) >= 0.3 - 0.005 and max(stays) < 0.3 + 0.08
    assert eye.processor._next_smartcal_warp == SMARTCAL_SPACE_ANGLE


def test_a_run_that_set_no_gaze_calibration_says_so_without_the_success_sound(fake_overlay, monkeypatch, announced):
    fake_overlay()
    eye = _Eye(monkeypatch)
    # A model that reads every dot alike: nothing to fit
    eye._gaze_at = lambda at: (0.0, 0.0) if eye._looks else None
    eye.processor._gaze_at = eye._gaze_at

    refine = Mock()
    monkeypatch.setattr(next_smartcal, "fit_session_gaze_refinement", refine)
    settings = SimpleNamespace(gui_NEXT_gaze_mode="fused", gui_NEXT_calib_lids_brows=True, next_refine_gaze="previous")
    base = Mock()
    next_smartcal.next_smartcal_overlay([eye.processor], settings, base).wait(timeout=30)

    assert eye.processor._next_smartcal_w is None
    refine.assert_not_called()
    base.save.assert_not_called()
    assert settings.next_refine_gaze == "previous"
    assert announced == [("Calibration failed", False)]


@pytest.mark.parametrize("noise", [0.03, 0.045])
def test_a_noisy_camera_still_gets_a_fit(fake_overlay, tmp_path, monkeypatch, noise):
    # At 0.03 the gaze rests by the rule in the stretches the noise allows
    monkeypatch.setattr(next_smartcal, "DOT_REST_TIMEOUT_S", 0.25)
    monkeypatch.setattr(next_smartcal, "READY_TIMEOUT_S", 0.5)
    fake_overlay()
    eye = _Eye(monkeypatch, noise=noise)

    next_smartcal.next_smartcal_overlay([eye.processor], SETTINGS, Mock()).wait(timeout=60)

    (path,) = (tmp_path / "smartcal").glob("*.json")
    recording = json.loads(path.read_text())
    (result,) = recording["results"]
    assert result["outcome"] == "applied" and result["dots_used"] >= len(NEXT_SMARTCAL_DOTS) - 3
    unrested = [dot for _, kind, dot in recording["events"] if kind == "unrested"]
    if noise > 0.04:
        assert len(unrested) > len(NEXT_SMARTCAL_DOTS) // 2
    assert set(result["unrested"]) <= set(unrested)
    # Every dot was captured, rested on or not, and the recording replays them
    assert all(len(frames) >= 5 for frames in eye.processor._next_smartcal_samples.values())
    assert samples_from_recording(recording)["left"].keys() == eye.processor._next_smartcal_samples.keys()
    # The fit reads the gaze within the noise of the dots' medians
    for yaw, pitch in [(20.0, 8.0), (-25.0, -30.0)]:
        tangents = [math.tan(math.radians(yaw)), math.tan(math.radians(pitch))]
        fitted = next_smartcal.next_smartcal_apply(
            eye.processor._next_smartcal_w, eye.processor._next_smartcal_b, SMARTCAL_SPACE_ANGLE, *_model(*tangents)
        )
        assert [math.degrees(math.atan(t)) for t in fitted] == pytest.approx([yaw, pitch], abs=4.0)


def test_recording_can_be_turned_off(fake_overlay, tmp_path, monkeypatch):
    from config import EyeTrackSettingsConfig
    from settings.modules.tracking_algorithm_module import TrackingAlgorithmValidationModel

    # On unless turned off, as for a config saved before the setting existed
    assert EyeTrackSettingsConfig().gui_NEXT_smartcal_recording is True
    assert EyeTrackSettingsConfig(**{"gui_NEXT_calib_lids_brows": False}).gui_NEXT_smartcal_recording is True
    assert "gui_NEXT_smartcal_recording" in TrackingAlgorithmValidationModel.model_fields

    fake_overlay()
    eye = _Eye(monkeypatch)
    settings = SimpleNamespace(**vars(SETTINGS), gui_NEXT_smartcal_recording=False)

    next_smartcal.next_smartcal_overlay([eye.processor], settings, Mock()).wait(timeout=30)

    # The run itself is as ever; nothing of it is left in the log folder
    assert eye.processor._next_smartcal_warp == SMARTCAL_SPACE_ANGLE
    assert not (tmp_path / "smartcal").exists()
    assert eye.processor._next_smartcal_trace is None


def test_only_the_newest_recordings_are_kept(tmp_path, monkeypatch):
    from utils import logging_utils

    monkeypatch.setattr(logging_utils, "log_directory", lambda: tmp_path)
    folder = tmp_path / "smartcal"
    folder.mkdir()
    for i in range(next_smartcal.RECORDINGS_KEPT + 3):
        (folder / f"20260101-0000{i:02d}.json").write_text("{}")
    traces = {EyeId.LEFT: [(1.0, 0.1, 0.2, 0.7, 0.5)]}
    path = next_smartcal.save_recording(traces, NEXT_SMARTCAL_DOTS, None, SETTINGS, [], [], 0.0)
    kept = sorted(folder.glob("*.json"))
    assert len(kept) == next_smartcal.RECORDINGS_KEPT and path in kept
    assert next_smartcal.save_recording({EyeId.LEFT: []}, NEXT_SMARTCAL_DOTS, None, SETTINGS, [], [], 0.0) is None


def test_an_overlay_that_quits_mid_run_changes_nothing(fake_overlay, monkeypatch):
    fake_overlay("quit-early")
    eye = _Eye(monkeypatch)

    next_smartcal.next_smartcal_overlay([eye.processor], SETTINGS, Mock()).wait(timeout=30)

    assert eye.processor._next_smartcal_w is None
    assert not var.overlay_active


def _stop_at_dot(monkeypatch, number):
    # Ask the run to stop as it sends the numberth dot since now
    send = OverlaySession.send
    sent = []

    def send_and_stop(session, code, *values):
        send(session, code, *values)
        if code == CMD_DOT:
            sent.append(values)
            if len(sent) == number:
                request_overlay_stop()

    monkeypatch.setattr(OverlaySession, "send", send_and_stop)


def test_a_stop_from_the_app_ends_the_run_and_closes_the_overlay(fake_overlay, tmp_path, monkeypatch, announced):
    record = fake_overlay()
    eye = _Eye(monkeypatch)
    _stop_at_dot(monkeypatch, 5)
    baseconfig = Mock()

    started = time.monotonic()
    next_smartcal.next_smartcal_overlay([eye.processor], SETTINGS, baseconfig).wait(timeout=30)

    # The overlay is told to quit, as at the end of a whole run, and nothing is announced: nothing was fitted
    commands = record.read_text().splitlines()
    assert commands[-1] == "200" and "119" not in commands
    assert announced == []
    assert len([c for c in commands if c.startswith("111")]) == 5
    assert time.monotonic() - started < 10
    assert eye.processor._next_smartcal_w is None and not baseconfig.save.called
    assert not var.overlay_active and var.overlay_run is None and not var.overlay_stop_requested
    assert eye.processor._next_smartcal_trace is None
    _port_is_free(overlay_launch.OVERLAY_SIGNAL_PORT)

    # The next run is not stopped by the last one's request
    next_smartcal.next_smartcal_overlay([eye.processor], SETTINGS, Mock()).wait(timeout=30)
    assert eye.processor._next_smartcal_warp == SMARTCAL_SPACE_ANGLE
