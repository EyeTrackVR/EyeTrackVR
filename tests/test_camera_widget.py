# CameraWidget stop/start when a capture worker outlives its join

import threading
import tomllib
import types
from pathlib import Path

import pytest

import camera_widget
import psvr2_toolkit
from camera import CameraState
from camera_widget import CameraWidget
from localization import tr

EN_TOML = Path(__file__).resolve().parents[1] / "eyetrackapp" / "lang" / "en.toml"


class _BlockingCamera:
    # A Camera.run stand-in that blocks in an un-interruptible 'open' first

    def __init__(self, widget):
        self.widget = widget
        self.release = threading.Event()
        self.saw_cancel_on_open = []  # per run: was it already cancelled when the open returned?
        self.ended_by_cancel = []
        self.running = 0
        self.max_running = 0
        self._lock = threading.Lock()

    def set_extra_output_queues(self, _qs):
        pass

    def run(self):
        with self._lock:
            self.running += 1
            self.max_running = max(self.max_running, self.running)
        try:
            self.release.wait(5)  # stuck in cam.open
            ev = self.widget.cancellation_event
            self.saw_cancel_on_open.append(ev.is_set())
            self.ended_by_cancel.append(ev.wait(5))
        finally:
            with self._lock:
                self.running -= 1


@pytest.fixture
def widget(monkeypatch):
    # A widget whose camera worker blocks; widget.helpers lists every thread camera_widget starts
    helpers = []

    class _Recorded(threading.Thread):
        def __init__(self, *args, **kwargs):
            kwargs.setdefault("daemon", True)
            super().__init__(*args, **kwargs)
            helpers.append(self)

    monkeypatch.setattr(camera_widget, "Thread", _Recorded)
    w = CameraWidget.__new__(CameraWidget)
    w.eye_id = "LEFT"
    w.cancellation_event = threading.Event()
    w.cancellation_event.set()
    w.capture_event = threading.Event()
    w.uses_shared_capture_event = False
    w._shared_capture_source = None
    w.camera_thread = None
    w.tracking_thread = None
    w._stale_threads = []
    w._start_lock = threading.Lock()
    w._start_generation = 0
    w.ransac = types.SimpleNamespace(run=lambda: w.cancellation_event.wait(5))
    w.camera = _BlockingCamera(w)
    w.helpers = helpers
    yield w
    w.camera.release.set()
    w.request_stop()
    for thread in helpers:
        thread.join(timeout=5)


def _deferred_starter(w, before):
    (starter,) = [t for t in w.helpers[before:] if t not in (w.camera_thread, w.tracking_thread)]
    return starter


def test_restart_waits_for_worker_stuck_past_stop_timeout(widget):
    w, cam = widget, widget.camera
    w.start()
    old_thread = w.camera_thread
    w.stop(join_timeout=0.05, warn_if_alive=False)
    assert old_thread.is_alive()

    before = len(w.helpers)
    w.start()
    starter = _deferred_starter(w, before)
    # The old worker must keep seeing the cancel; nothing new runs yet
    assert w.cancellation_event.is_set()
    assert not w.started()
    assert cam.running == 1

    cam.release.set()  # the blocking open returns
    old_thread.join(5)
    assert not old_thread.is_alive()
    assert cam.saw_cancel_on_open[0]  # saw the cancel at once, didn't keep running

    starter.join(5)
    assert w.started()
    assert cam.max_running == 1  # never two run() loops at once
    w.stop(join_timeout=5)
    assert cam.ended_by_cancel[-1]


def test_stop_cancels_a_deferred_start(widget):
    w, cam = widget, widget.camera
    w.start()
    old_thread = w.camera_thread
    w.stop(join_timeout=0.05, warn_if_alive=False)
    before = len(w.helpers)
    w.start()  # deferred behind the stuck worker
    starter = _deferred_starter(w, before)
    w.stop(join_timeout=0.05, warn_if_alive=False)

    cam.release.set()
    old_thread.join(5)
    starter.join(5)

    assert not starter.is_alive()  # the deferred start has run its course...
    assert not w.started()  # ...and did not start anything
    assert w.camera_thread is None
    assert len(cam.saw_cancel_on_open) == 1


def _configurable(w):
    w.config = types.SimpleNamespace(model_fields={"rotation_angle": None})
    w.ransac.capture_event = w.capture_event
    w.camera._extra_output_queues = []
    w.camera.set_extra_output_queues = lambda qs: setattr(w.camera, "_extra_output_queues", list(qs))
    return w


def test_a_camera_setting_change_keeps_a_shared_camera_eye_on_the_shared_feed(widget):
    w = _configurable(widget)
    shared_event, source = threading.Event(), object()
    w.capture_event = w.ransac.capture_event = shared_event
    w.uses_shared_capture_event = True
    w._shared_capture_source = source
    w.start(run_camera_thread=False)

    w.on_config_update({"rotation_angle": 90})

    assert w.started() and w.camera_thread is None
    assert w.capture_event is shared_event and w.ransac.capture_event is shared_event
    assert w.uses_shared_capture_event and w._shared_capture_source is source


def test_a_camera_setting_change_keeps_feeding_the_other_eye(widget):
    w = _configurable(widget)
    w.camera.release.set()
    other_eye = object()
    w.camera._extra_output_queues = [other_eye]
    w.start()

    w.on_config_update({"rotation_angle": 90})

    assert w.started() and w.camera_thread is not None
    assert w.camera._extra_output_queues == [other_eye]


def test_other_settings_do_not_restart_the_camera(widget):
    w = _configurable(widget)
    w.camera.release.set()
    w.start()
    thread = w.tracking_thread
    w.on_config_update({"gui_osc_port": 9001})
    assert w.tracking_thread is thread


def _status_text(camera_state, usb_conflict, shared=False, psvr2_problem=""):
    # The status render_tick shows for a camera in this state

    class _Shown(Exception):
        pass

    class _ModeVar:
        def set(self, text):
            raise _Shown(text)

    w = CameraWidget.__new__(CameraWidget)
    cam = types.SimpleNamespace(camera_status=camera_state, usb_conflict=usb_conflict, psvr2_problem=psvr2_problem)
    cam.usb_profile = "USB  640×480  MJPG  60 Hz"
    w._fps_tip = types.SimpleNamespace(text="", update_text=lambda text: setattr(w._fps_tip, "text", text))
    idle = types.SimpleNamespace(camera_status=CameraState.CONNECTING, usb_conflict=False)
    w.camera = idle if shared else cam
    w.uses_shared_capture_event = shared
    w._shared_capture_source = cam if shared else None
    w.config = types.SimpleNamespace(
        capture_source=2, rotation_angle=0, gui_rotation_ui_padding=False, roi_window_w=1, roi_window_h=1
    )
    w.rotation_var = types.SimpleNamespace(get=lambda: 0)
    w.padding_var = types.SimpleNamespace(get=lambda: False)
    w.ransac = types.SimpleNamespace(calibration_start_time=None, output_fps=60.0, output_latency_ms=5.0)
    w._last_mode_readout = None
    w.mode_var = _ModeVar()
    with pytest.raises(_Shown) as shown:
        w.render_tick()
    if camera_state == CameraState.CONNECTED:
        assert w._fps_tip.text == cam.usb_profile
    return str(shown.value)


@pytest.mark.parametrize("state", [CameraState.CONNECTING, CameraState.DISCONNECTED])
@pytest.mark.parametrize("shared", [False, True])
def test_a_usb_conflict_is_shown_under_the_eye(state, shared):
    assert _status_text(state, usb_conflict=True, shared=shared) == tr("camera.status_usb_conflict")


def test_no_usb_message_without_a_conflict():
    assert _status_text(CameraState.CONNECTED, usb_conflict=False) == ""
    assert _status_text(CameraState.CONNECTING, usb_conflict=False) == tr("camera.status_connecting")
    assert _status_text(CameraState.DISCONNECTED, usb_conflict=False) == tr("camera.status_reconnecting")


@pytest.mark.parametrize(
    "problem, key",
    [
        (psvr2_toolkit.NOT_SUPPORTED, "camera.status_psvr2_windows_only"),
        (psvr2_toolkit.NO_TOOLKIT, "camera.status_psvr2_no_toolkit"),
        (psvr2_toolkit.NOT_RUNNING, "camera.status_psvr2_not_running"),
        (psvr2_toolkit.BLOCKED, "camera.status_psvr2_blocked"),
        (psvr2_toolkit.NO_PICTURES, "camera.status_psvr2_no_pictures"),
        (psvr2_toolkit.INCOMPATIBLE, "camera.status_psvr2_incompatible"),
    ],
)
@pytest.mark.parametrize("shared", [False, True])
def test_both_eyes_say_why_the_psvr2_has_no_picture(problem, key, shared):
    text = _status_text(CameraState.DISCONNECTED, usb_conflict=False, shared=shared, psvr2_problem=problem)
    assert text == tr(key)
    assert tomllib.loads(EN_TOML.read_text(encoding="utf-8"))["camera"][key.removeprefix("camera.")]
