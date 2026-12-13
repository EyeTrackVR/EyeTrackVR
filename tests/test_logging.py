"""Log files (utils/logging_utils.py): the per-frame tracking CSV that a sentinel file
switches on and off, and the pruning that keeps the last few sessions' logs."""

import csv
import logging
import os
import sys
import threading
import time

import pytest

from utils import logging_utils
from utils.logging_utils import TrackingLogger


@pytest.fixture
def folders(monkeypatch, tmp_path):
    """Separate install, user data and log folders; no logger left from another test."""
    app_root, data, logs = tmp_path / "install", tmp_path / "data", tmp_path / "logs"
    for folder in (app_root, data, logs):
        folder.mkdir()
    monkeypatch.setattr(logging_utils, "_app_root", lambda: app_root)
    monkeypatch.setattr(logging_utils, "user_data_path", lambda name: str(data / name))
    monkeypatch.setattr(logging_utils, "log_directory", lambda: logs)
    monkeypatch.setattr(TrackingLogger, "_instance", None)
    monkeypatch.setattr(TrackingLogger, "_next_check", 0.0)
    yield app_root, data, logs
    if TrackingLogger._instance is not None:
        TrackingLogger._instance._file.close()


def _check_now():
    TrackingLogger._next_check = 0.0  # the once-a-second disk check is due
    return TrackingLogger.get()


@pytest.mark.parametrize("where", ["install", "data"])
def test_the_sentinel_switches_the_tracking_csv_on_and_off(folders, where):
    app_root, data, logs = folders
    assert _check_now() is None
    sentinel = (app_root if where == "install" else data) / TrackingLogger.SENTINEL
    sentinel.touch()
    logger = _check_now()
    assert logger is not None and _check_now() is logger  # one file per switch-on
    logger.record(1.5, "L", 10.0, 20.0, 0.1, -0.2, 0.15, -0.25, True, 3, 0.5, 0.01, 0.2, "R")

    sentinel.unlink()
    assert _check_now() is None
    (csv_file,) = logs.glob("tracking-*.csv")
    with open(csv_file, newline="", encoding="utf-8") as file:
        rows = list(csv.reader(file))
    assert rows[0] == TrackingLogger.COLUMNS
    assert rows[1] == [
        "1.5000",
        "L",
        "10.00",
        "20.00",
        "0.1000",
        "-0.2000",
        "0.1500",
        "-0.2500",
        "1",
        "3",
        "0.500",
        "0.0100",
        "0.2000",
        "R",
    ]


def test_the_sentinel_is_checked_at_most_once_a_second(folders):
    _app_root, data, _logs = folders
    assert TrackingLogger.get() is None
    (data / TrackingLogger.SENTINEL).touch()
    assert TrackingLogger.get() is None  # per-frame calls don't touch the disk
    assert _check_now() is not None


@pytest.fixture
def app_logging(monkeypatch, tmp_path):
    """setup_logging() as the app calls it, writing to a temporary folder; the process-wide
    logging state it replaces (root handlers and level, hooks, library levels) is put back."""
    root = logging.getLogger()
    handlers, level = root.handlers[:], root.level
    libraries = {name: logging.getLogger(name).level for name in logging_utils._LIBRARY_LOG_LEVELS}
    monkeypatch.setattr(sys, "excepthook", sys.excepthook)
    monkeypatch.setattr(threading, "excepthook", threading.excepthook)
    monkeypatch.setattr(logging_utils, "log_directory", lambda: tmp_path)
    monkeypatch.setattr(logging_utils, "_current_log_path", None)
    monkeypatch.setattr(logging_utils, "_has_usable_console_stream", lambda: False)
    try:
        path = logging_utils.setup_logging("EyeTrackVR test")

        def read():
            for handler in root.handlers:
                handler.flush()
            return path.read_text(encoding="utf-8")

        yield read
    finally:
        logging.captureWarnings(False)
        for handler in root.handlers[:]:
            root.removeHandler(handler)
            handler.close()
        for handler in handlers:
            root.addHandler(handler)
        root.setLevel(level)
        for name, old in libraries.items():
            logging.getLogger(name).setLevel(old)


def test_library_chatter_on_the_root_logger_stays_out_of_the_log(app_logging):
    """python-osc logged this on the root logger for every OSC message received: nearly
    every line of the logs attached to bug reports. The app's own DEBUG lines stay."""
    logging.debug("No handler matched but default handler present, added it.")
    logging.info("library info on the root logger")
    logging.getLogger("osc.osc").debug("Skipped malformed OSC message")
    logging.getLogger("pyvrcft").info("Found VRChat OSCQuery")
    logging.warning("a root warning")
    logging.getLogger().critical("Unhandled exception")
    text = app_logging()
    assert "No handler matched" not in text and "library info" not in text
    for kept in ("osc.osc: Skipped malformed", "pyvrcft: Found VRChat", "root: a root warning", "root: Unhandled exc"):
        assert kept in text


@pytest.mark.parametrize("library", ["numba.core.byteflow", "PIL.PngImagePlugin", "matplotlib.font_manager"])
def test_noisy_libraries_log_from_warning_up(app_logging, library):
    logging.getLogger(library).debug("per-item chatter")
    logging.getLogger(library).warning("something is wrong")
    text = app_logging()
    assert "per-item chatter" not in text and f"{library}: something is wrong" in text


def test_only_the_newest_sessions_logs_are_kept(tmp_path):
    now = time.time()
    names = [f"{logging_utils.LOG_NAME_PREFIX}-2026010{i}-000000.log" for i in range(5)]
    for age, name in enumerate(reversed(names)):  # names[-1] is the newest
        path = tmp_path / name
        path.write_text(name, encoding="utf-8")
        os.utime(path, (now - age * 60, now - age * 60))
    (tmp_path / f"{names[0]}.1").write_text("rotated", encoding="utf-8")  # the oldest session's rollover
    (tmp_path / "tracking-20260101-000000.csv").write_text("csv", encoding="utf-8")  # not a session log

    logging_utils._prune_old_logs(tmp_path)

    kept = sorted(p.name for p in tmp_path.iterdir())
    assert kept == sorted(names[-logging_utils.LOG_RETENTION_COUNT :] + ["tracking-20260101-000000.csv"])
