from types import SimpleNamespace

from utils import tracking_health


def test_tracking_rates_while_preview_paused(monkeypatch, caplog):
    now = [0]
    monkeypatch.setattr(tracking_health.time, "monotonic", lambda: now[0])
    camera = SimpleNamespace(frame_number=0)
    coordinator = SimpleNamespace(inference_count=0)
    tracker = SimpleNamespace(_next_active=True, output_count=0, _next_coord_cache=(None, coordinator))
    eye = SimpleNamespace(
        eye_id=SimpleNamespace(name="LEFT"), ransac=tracker, started=lambda: True, _effective_camera=lambda: camera
    )
    monitor = tracking_health.TrackingHealth([eye])
    with caplog.at_level("INFO"):
        for i in range(32):
            now[0] = i
            camera.frame_number += 80
            coordinator.inference_count += 45
            tracker.output_count += 40
            monitor.tick(i < 5)
            monitor.check(i)
    assert len(caplog.records) == 2
    assert "(focused)" in caplog.messages[0]
    assert "(background): LEFT capture=80.0, LEFT output=40.0, NEXT passes=45.0" in caplog.messages[1]


def test_one_stack_dump_per_ui_stall(monkeypatch, caplog):
    monitor = tracking_health.TrackingHealth([])
    monkeypatch.setattr(tracking_health, "_thread_stacks", lambda: "MainThread: window.py:5 update")
    monitor.check(monitor.last_tick + 9)
    monitor.check(monitor.last_tick + 30)
    assert caplog.text.count("MainThread:") == 1
    monitor.tick(False)
    monitor.check(monitor.last_tick)
    monitor.check(monitor.last_tick + 10)
    assert caplog.text.count("MainThread:") == 2


def test_watchdog_survives_a_camera_change_mid_sample(monkeypatch):
    monitor = tracking_health.TrackingHealth([])
    monitor.tick(True)
    waits = iter([False, False, True])
    monkeypatch.setattr(monitor._stop, "wait", lambda _: next(waits))
    samples = iter([None, SimpleNamespace(frame_number=5)])
    monkeypatch.setattr(monitor, "_counts", lambda: {"LEFT capture": next(samples).frame_number})
    monitor._watch()
    assert monitor._sample[2] == {"LEFT capture": 5}


def test_windows_policy_is_optional_elsewhere(monkeypatch):
    monkeypatch.setattr(tracking_health.sys, "platform", "linux")
    assert tracking_health.request_tracking_timing() is None


def test_tracking_timing_restores_existing_policy(monkeypatch):
    policies = []

    def get(_handle, kind, ptr, size):
        assert kind == 4 and size == 12
        ptr._obj.control, ptr._obj.state = 3, 3
        return True

    def apply(_handle, _kind, ptr, _size):
        policies.append((ptr._obj.control, ptr._obj.state))
        return True

    kernel = SimpleNamespace(GetProcessInformation=get, SetProcessInformation=apply)
    monkeypatch.setattr(tracking_health.sys, "platform", "win32")
    monkeypatch.setattr(tracking_health.sys, "getwindowsversion", lambda: SimpleNamespace(build=22621), raising=False)
    monkeypatch.setattr(tracking_health.ctypes, "WinDLL", lambda *a, **kw: kernel, raising=False)
    restore = tracking_health.request_tracking_timing()
    assert policies == [(7, 2)]
    restore()
    assert policies == [(7, 2), (3, 3)]
