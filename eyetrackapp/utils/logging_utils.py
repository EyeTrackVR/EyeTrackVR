import csv
import logging
import logging.handlers
import os
import subprocess
import sys
import threading
import time
from datetime import datetime
from pathlib import Path

from utils.user_data import log_startup_messages, user_data_path, windows_data_home

LOG_DIR_NAME = "logs"
LOG_RETENTION_COUNT = 3
LOG_NAME_PREFIX = "eyetrackapp"
LOG_MAX_BYTES = 5 * 1024 * 1024
LOG_BACKUP_COUNT = 3

# Libraries that log through loggers of their own and are far too chatty below
# this level for a size-capped log: comtypes writes dozens of DEBUG lines per
# DirectShow enumeration (one per COM interface Release), numba thousands per
# compiled function, PIL one per image chunk, matplotlib its font search, and
# urllib3 one per request, with the URL.
_LIBRARY_LOG_LEVELS = {
    "comtypes": logging.WARNING,
    "numba": logging.WARNING,
    "PIL": logging.WARNING,
    "matplotlib": logging.WARNING,
    "urllib3": logging.INFO,
}

_current_log_path: Path | None = None


class RootLoggerNoiseFilter(logging.Filter):
    """Keeps DEBUG / INFO records logged straight on the root logger out of a handler.

    Every EyeTrackVR module logs through a named logger (``logging.getLogger(__name__)``);
    only libraries call ``logging.debug(...)`` on the root, and those can't be capped by
    logger name. python-osc's dispatcher did it once per received OSC message ("No handler
    matched but default handler present, added it."): about 1 MB of log every few minutes
    with VRChat running, which rotated everything useful out of the file. The root logger
    itself has to stay at DEBUG, because every named logger inherits its level.
    Warnings and errors on the root still pass (the unhandled-exception hooks log there)."""

    def filter(self, record: logging.LogRecord) -> bool:
        return record.name != "root" or record.levelno >= logging.WARNING


class ColorFormatter(logging.Formatter):
    COLORS = {
        logging.DEBUG: "\033[90m",
        logging.INFO: "\033[92m",
        logging.WARNING: "\033[93m",
        logging.ERROR: "\033[91m",
        logging.CRITICAL: "\033[95m",
    }
    RESET = "\033[0m"

    def format(self, record: logging.LogRecord) -> str:
        message = super().format(record)
        color = self.COLORS.get(record.levelno)
        if not color:
            return message
        return f"{color}{message}{self.RESET}"


def _app_root() -> Path:
    if getattr(sys, "frozen", False):
        return Path(sys.executable).resolve().parent
    return Path(__file__).resolve().parent.parent


def _prune_old_logs(log_dir: Path) -> None:
    dated = []
    for path in log_dir.glob(f"{LOG_NAME_PREFIX}-*.log"):
        try:
            dated.append((path.stat().st_mtime, path))
        except OSError:
            continue
    dated.sort(key=lambda item: item[0], reverse=True)
    logs = [path for _mtime, path in dated]
    for old_log in logs[LOG_RETENTION_COUNT:]:
        # Also drop the session's rotated siblings (<name>.log.1 ...).
        for path in [old_log, *log_dir.glob(f"{old_log.name}.*")]:
            try:
                path.unlink()
            except OSError:
                logging.getLogger(__name__).debug("Could not remove old log file: %s", path, exc_info=True)


def _install_exception_hooks(logger: logging.Logger) -> None:
    def handle_exception(exc_type, exc_value, exc_traceback):
        if issubclass(exc_type, KeyboardInterrupt):
            sys.__excepthook__(exc_type, exc_value, exc_traceback)
            return
        logger.critical("Unhandled exception", exc_info=(exc_type, exc_value, exc_traceback))

    sys.excepthook = handle_exception

    if hasattr(threading, "excepthook"):

        def handle_thread_exception(args):
            logger.critical(
                "Unhandled thread exception in %s",
                args.thread.name if args.thread else "unknown thread",
                exc_info=(args.exc_type, args.exc_value, args.exc_traceback),
            )

        threading.excepthook = handle_thread_exception


def _has_usable_console_stream() -> bool:
    """False when PyInstaller windowed builds leave sys.stderr/stdout as None,
    which would crash StreamHandler on every emit."""
    stream = sys.stderr or sys.stdout
    if stream is None:
        return False
    return hasattr(stream, "write")


def setup_logging(app_name: str = "EyeTrackApp") -> Path:
    global _current_log_path
    try:
        from colorama import just_fix_windows_console

        just_fix_windows_console()
    except Exception:
        pass  # colors are optional and logging isn't set up yet

    log_dir = log_directory()
    log_path = log_dir / f"{LOG_NAME_PREFIX}-{datetime.now():%Y%m%d-%H%M%S}.log"

    root_logger = logging.getLogger()
    root_logger.setLevel(logging.DEBUG)
    for handler in root_logger.handlers[:]:
        root_logger.removeHandler(handler)
        handler.close()

    if _has_usable_console_stream():
        console_handler = logging.StreamHandler()
        console_handler.setLevel(logging.INFO)
        console_handler.setFormatter(ColorFormatter("[%(levelname)s] %(message)s"))
        console_handler.addFilter(RootLoggerNoiseFilter())
        root_logger.addHandler(console_handler)

    file_handler = logging.handlers.RotatingFileHandler(
        log_path,
        maxBytes=LOG_MAX_BYTES,
        backupCount=LOG_BACKUP_COUNT,
        encoding="utf-8",
    )
    file_handler.setLevel(logging.DEBUG)
    file_handler.setFormatter(logging.Formatter("%(asctime)s %(levelname)-8s [%(threadName)s] %(name)s: %(message)s"))
    file_handler.addFilter(RootLoggerNoiseFilter())

    root_logger.addHandler(file_handler)

    logging.captureWarnings(True)
    _install_exception_hooks(root_logger)
    _prune_old_logs(log_dir)

    for library, level in _LIBRARY_LOG_LEVELS.items():
        logging.getLogger(library).setLevel(level)

    _current_log_path = log_path
    logging.getLogger(__name__).info("%s logging to %s", app_name, log_path)
    # The user data folder (and any settings migration) is resolved at import,
    # before this handler existed.
    log_startup_messages()
    return log_path


def current_log_path() -> Path | None:
    return _current_log_path


def log_directory() -> Path:
    if os.name == "nt" and getattr(sys, "frozen", False):
        # The install folder is not user-writable, and os.access() ignores
        # Windows ACLs, so the probe below can't tell: use the user data home.
        fallback = Path(windows_data_home()) / LOG_DIR_NAME
        fallback.mkdir(parents=True, exist_ok=True)
        return fallback
    log_dir = _app_root() / LOG_DIR_NAME
    try:
        log_dir.mkdir(parents=True, exist_ok=True)
        if os.access(log_dir, os.W_OK):
            return log_dir
    except OSError:
        pass
    # App root is read-only (system-installed Linux/macOS build): fall back to
    # a per-user state dir so logging never silently disables itself.
    if os.name == "nt":
        base = Path(windows_data_home()).parent
    elif sys.platform == "darwin":
        base = Path.home() / "Library" / "Logs"
    else:
        base = Path(os.environ.get("XDG_STATE_HOME") or Path.home() / ".local" / "state")
    fallback = base / "EyeTrackVR" / LOG_DIR_NAME
    fallback.mkdir(parents=True, exist_ok=True)
    return fallback


class TrackingLogger:
    """Per-frame CSV logger for diagnosing gaze artifacts.

    Activated by dropping a file named ``enable_tracking_log`` in the app
    root directory or the user data folder.  A new CSV is created in ``logs/`` each time the sentinel
    is detected.  Delete the sentinel file to stop logging and flush the CSV.

    Columns
    -------
    t          - monotonic timestamp (seconds)
    eye        - L or R
    cx / cy    - raw pupil-keypoint pixel coords (pre-calibration)
    cal_x/y    - calibrated output before velocity-falloff
    out_x/y    - final output after falloff and One-Euro filter
    snap       - always 0 (snap-hold was removed; column kept for CSV compatibility)
    hold_f     - always 0 (as above)
    drift      - always 0.000 (as above)
    kp_noise   - normalised raw-keypoint noise (rolling 15-frame avg)
    velocity   - smoothed calibrated-output velocity
    latch      - which eye the outer-side falloff is currently mirroring
    """

    _instance: "TrackingLogger | None" = None
    _class_lock = threading.Lock()
    _write_lock = threading.Lock()
    _next_check = 0.0

    SENTINEL = "enable_tracking_log"
    COLUMNS = [
        "t",
        "eye",
        "cx",
        "cy",
        "cal_x",
        "cal_y",
        "out_x",
        "out_y",
        "snap",
        "hold_f",
        "drift",
        "kp_noise",
        "velocity",
        "latch",
    ]

    def __init__(self, path: Path) -> None:
        self._path = path
        self._file = open(path, "w", newline="", encoding="utf-8")
        self._writer = csv.writer(self._file)
        self._writer.writerow(self.COLUMNS)
        self._flush_counter = 0
        self._closed = False

    @classmethod
    def _sentinel_present(cls) -> bool:
        # The installed build's folder isn't user-writable, so the user data
        # folder works too.
        return (_app_root() / cls.SENTINEL).exists() or os.path.exists(user_data_path(cls.SENTINEL))

    @classmethod
    def get(cls) -> "TrackingLogger | None":
        """Return the active logger if the sentinel file is present, else None.
        Creates or tears down the logger automatically as the sentinel changes.
        """
        now = time.monotonic()
        if now < cls._next_check:  # called per tracked frame: keep the disk out of it
            return cls._instance
        with cls._class_lock:
            cls._next_check = now + 1.0
            if cls._sentinel_present():
                if cls._instance is None:
                    ts = datetime.now().strftime("%Y%m%d-%H%M%S")
                    path = log_directory() / f"tracking-{ts}.csv"
                    cls._instance = cls(path)
                    logging.getLogger(__name__).info("Tracking CSV logger active: %s", path)
                return cls._instance
            else:
                if cls._instance is not None:
                    with cls._instance._write_lock:
                        cls._instance._closed = True
                        try:
                            cls._instance._file.flush()
                            cls._instance._file.close()
                        except OSError:
                            pass
                    logging.getLogger(__name__).info("Tracking CSV logger stopped: %s", cls._instance._path)
                    cls._instance = None
                return None

    def record(
        self,
        t: float,
        eye: str,
        cx: float,
        cy: float,
        cal_x: float,
        cal_y: float,
        out_x: float,
        out_y: float,
        snap: bool,
        hold_f: int,
        drift: float,
        kp_noise: float,
        velocity: float,
        latch: str,
    ) -> None:
        row = [
            f"{t:.4f}",
            eye,
            f"{cx:.2f}",
            f"{cy:.2f}",
            f"{cal_x:.4f}",
            f"{cal_y:.4f}",
            f"{out_x:.4f}",
            f"{out_y:.4f}",
            "1" if snap else "0",
            hold_f,
            f"{drift:.3f}",
            f"{kp_noise:.4f}",
            f"{velocity:.4f}",
            latch,
        ]
        with self._write_lock:
            if self._closed:
                return
            self._writer.writerow(row)
            self._flush_counter += 1
            if self._flush_counter >= 60:
                self._file.flush()
                self._flush_counter = 0


def open_logs() -> None:
    """Reveal the current log in the OS file manager (or open the log
    directory on Linux, where xdg-open has no reveal-in-folder equivalent)."""
    log_dir = log_directory()
    current = current_log_path()

    if sys.platform.startswith("win"):
        try:
            if current is not None and current.exists():
                subprocess.Popen(["explorer", "/select,", str(current)], close_fds=True)
            else:
                os.startfile(str(log_dir))  # type: ignore[attr-defined]
            return
        except OSError:
            logging.getLogger(__name__).warning("Failed to open log folder with Explorer", exc_info=True)

    if sys.platform == "darwin":
        try:
            if current is not None and current.exists():
                subprocess.Popen(["open", "-R", str(current)], close_fds=True)
            else:
                subprocess.Popen(["open", str(log_dir)], close_fds=True)
            return
        except OSError:
            logging.getLogger(__name__).warning("Failed to open log folder with `open`", exc_info=True)

    try:
        subprocess.Popen(["xdg-open", str(log_dir)], close_fds=True)
    except OSError:
        logging.getLogger(__name__).warning("Failed to open log folder with xdg-open", exc_info=True)
