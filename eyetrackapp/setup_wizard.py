"""
First-run setup wizard: language -> headset -> cameras -> rotation (not in Bigscreen
mode) -> foveated rendering -> done.

The helpers at the top are Tk-free so they can be unit tested. SetupWizard is a
page of the main window (WizardPage puts it in place of the other pages) that
drives the app through a narrow adapter: AppAdapter wraps the real AppUI
(eyetrackapp.py) and reuses its own code paths (the setup mode, Scan and
Connect), and tests pass a fake with the same methods.
Calibration is left to the Tracking page (or the SteamVR dashboard) after setup.

Every background result reaches the wizard on the Tk thread and is ignored once
the wizard is closed; nothing here blocks the Tk thread on camera or network I/O.
"""

from __future__ import annotations

import logging
import math
import queue
import re
import sys
import threading
import tkinter as tk
import tkinter.font as tkfont
from dataclasses import dataclass
from tkinter import ttk

from confetti import Confetti
from quest_link import is_quest_source
from frame_eye import FRAME_LEFT_SOURCE, FRAME_RIGHT_SOURCE, is_frame_capture_source, is_steam_frame
from localization import tr
import psvr2_toolkit
import ui_dialog
from ui_theme import color

logger = logging.getLogger(__name__)

STEP_LANGUAGE, STEP_HEADSET, STEP_CAMERAS, STEP_ROTATE, STEP_FOVEATION, STEP_DONE = range(6)
STEP_COUNT = 6
SIDES = ("left", "right")
# Wizard headset choices that are not main-window setup modes: a PSVR2 (or
# other commercial headset) shows both eyes in one camera picture like the
# Bigscreen Beyond, so it runs in Bigscreen mode with the PSVR NEXT model.
_HEADSET_APP_MODE = {"psvr": "bigscreen"}
# The NEXT model family each headset choice selects (gui_model_variant).
HEADSET_MODEL_VARIANT = {"etvr": "ETVR", "bigscreen": "BSB", "psvr": "PSVR"}

# A scan that never reports back must not leave Rescan disabled for good.
_SCAN_WATCHDOG_MS = 20000
_POLL_MS = 500
_PREVIEW_MS = 100
_PREVIEW_BOX = 200
_PREVIEW_MIN_BOX = 120
_FRAME_WAIT_MS = 5000

# Tracker flags in the order the bug report lists them.
_TRACKERS = ("NEXT", "LEAP", "DADDY", "AHRAC", "RANSAC3D")
_SIDE_RES = {side: re.compile(rf"(?<![a-z]){side}(?![a-z])") for side in SIDES}
_BIGSCREEN_RE = re.compile(r"bigeye|bigscreen|beyond")
_KIND_ORDER = {"psvr2": 0, "network": 1, "serial": 2, "uvc": 3, "frame": 4, "other": 5}


# ---------------------------------------------------------------------------
# Tk-free logic
# ---------------------------------------------------------------------------


def _is_set(source) -> bool:
    # UVC index 0 is a real source.
    return source is not None and str(source).strip() != ""


def has_capture_source(config) -> bool:
    return any(_is_set(getattr(eye, "capture_source", None)) for eye in (config.left_eye, config.right_eye))


def first_run_action(config) -> str:
    """Returns "open" for a new user, "mark_done" for someone upgrading with
    cameras already set up (they never see the wizard unasked), else "none"."""
    if getattr(config.settings, "gui_setup_wizard_done", False):
        return "none"
    if has_capture_source(config):
        return "mark_done"
    return "open"


def should_auto_open(config) -> bool:
    return first_run_action(config) == "open"


def run_first_run_check(root, config, open_wizard, delay_ms: int | None = None) -> str:
    """Call once at startup, before the first page applies the camera fields
    (that writes capture sources to config). Opens the wizard (right away by
    default, so the window first shows on the wizard page; after delay_ms when
    given), or quietly marks an existing setup as done."""
    action = first_run_action(config)
    if action == "mark_done":
        config.settings.gui_setup_wizard_done = True
        try:
            config.save()
        except Exception:
            logger.warning("Could not save the setup wizard state", exc_info=True)
    elif action == "open":

        def _open():
            try:
                open_wizard()
            except Exception:
                logger.exception("Could not open the setup wizard")

        if delay_ms is None:
            _open()
        else:
            try:
                root.after(delay_ms, _open)
            except tk.TclError:
                pass
    return action


@dataclass(frozen=True)
class Source:
    label: str  # what the user sees
    value: str  # the capture source string the app stores
    kind: str  # "psvr2", "network", "serial", "uvc", "frame" or "other"


def source_kind(value) -> str:
    text = str(value).strip()
    if text.startswith("uvc:") or text.isdigit():
        return "uvc"
    if text.upper().startswith("COM") or text.startswith("/dev"):
        return "serial"
    if is_frame_capture_source(text):
        return "frame"
    if psvr2_toolkit.is_psvr2_source(text):
        return "psvr2"
    if "://" in text:
        return "network"
    return "other"


def sources_from_scan(source_map: dict) -> list[Source]:
    """The scan's {label: capture source}, network trackers first, then serial,
    then webcams (the order of the main window's dropdown)."""
    found = [Source(str(label), str(value), source_kind(value)) for label, value in source_map.items() if label]
    return sorted(found, key=lambda s: _KIND_ORDER[s.kind])


def side_hint(source: Source) -> str | None:
    """The side the name says (ETVR-Left.local -> "left"), else None."""
    text = f"{source.label} {source.value}".lower()
    hits = [side for side in SIDES if _SIDE_RES[side].search(text)]
    return hits[0] if len(hits) == 1 else None


@dataclass(frozen=True)
class Assignment:
    left: str | None
    right: str | None
    sure: bool  # False: a guess the user should check


def proposed_assignment(mode: str, sources: list[Source]) -> Assignment:
    """Which found source goes to which eye, when that can be told."""
    if mode == "frame":
        return Assignment(FRAME_LEFT_SOURCE, FRAME_RIGHT_SOURCE, True)
    if mode == "psvr":
        toolkit = next((s.value for s in sources if s.kind == "psvr2"), None)
        if toolkit is not None:
            return Assignment(toolkit, toolkit, True)
        mode = app_mode(mode)  # another headset: one picture with both eyes
    if not sources:
        return Assignment(None, None, False)
    if mode == "bigscreen":
        # One camera sees both eyes.
        named = [s for s in sources if _BIGSCREEN_RE.search(s.label.lower())]
        if len(named) == 1:
            return Assignment(named[0].value, named[0].value, True)
        if len(sources) == 1:
            return Assignment(sources[0].value, sources[0].value, False)
        return Assignment(None, None, False)
    lefts = [s for s in sources if side_hint(s) == "left"]
    rights = [s for s in sources if side_hint(s) == "right"]
    if len(lefts) == 1 and len(rights) == 1:
        return Assignment(lefts[0].value, rights[0].value, True)
    # EyeTrackVR trackers (network/serial) over any other webcam on the PC.
    pool = [s for s in sources if s.kind in ("network", "serial")] or list(sources)
    if len(pool) == 2:
        first, second = pool
        if side_hint(first) == "right" or side_hint(second) == "left":
            first, second = second, first
        return Assignment(first.value, second.value, False)
    if len(pool) == 1:
        only = pool[0]
        if side_hint(only) == "right":
            return Assignment(None, only.value, True)
        return Assignment(only.value, None, side_hint(only) == "left")
    return Assignment(
        lefts[0].value if len(lefts) == 1 else None,
        rights[0].value if len(rights) == 1 else None,
        False,
    )


def app_mode(headset: str) -> str:
    """The main window's setup mode for a wizard headset choice."""
    return _HEADSET_APP_MODE.get(headset, headset)


def next_rotation(angle, clockwise: bool) -> int:
    """The camera rotation a quarter turn on from ``angle``, the picture turning
    clockwise or counter-clockwise. An angle in between (set with the Tracking
    page slider) goes to the nearest quarter turn that way."""
    try:
        quarters = float(angle) % 360 / 90
        # The rotation counts counter-clockwise, so a clockwise turn lowers it.
        step = math.ceil(quarters) - 1 if clockwise else math.floor(quarters) + 1
    except (TypeError, ValueError):
        step = -1 if clockwise else 1
    return step * 90 % 360


def preview_image(image, mode: str, side: str, degrees, box: int):
    """This eye's camera picture exactly as NEXT gets it (eye_frame: its half of
    a Bigscreen frame, turned by the camera rotation), scaled to fit a box x box
    square. RGB."""
    import cv2
    import numpy as np

    from utils.img_utils import eye_frame

    eye = eye_frame(image, mode, side == "left", degrees)
    scale = box / max(eye.shape[:2])
    size = (max(1, round(eye.shape[1] * scale)), max(1, round(eye.shape[0] * scale)))
    eye = cv2.resize(np.ascontiguousarray(eye), size, interpolation=cv2.INTER_AREA)
    if eye.ndim == 2:
        return cv2.cvtColor(eye, cv2.COLOR_GRAY2RGB)
    if eye.shape[2] == 4:
        return cv2.cvtColor(eye, cv2.COLOR_BGRA2RGB)
    return cv2.cvtColor(eye, cv2.COLOR_BGR2RGB)


def tracker_name(settings) -> str:
    if getattr(settings, "gui_NEXT_BSB", False):
        return "NEXT"
    for name in _TRACKERS:
        if getattr(settings, "gui_" + name, False):
            return name
    return "NEXT"


def source_label(value) -> str:
    """A short name for a stored capture source (the camera name for uvc:Name@Address)."""
    text = str(value)
    if text.startswith("uvc:"):
        from camera_enum import parse_uvc_named_source

        name, _address = parse_uvc_named_source(text)
        return name or text
    if psvr2_toolkit.is_psvr2_source(text):
        return psvr2_toolkit.LABEL
    return text


def _mode_texts(mode: str) -> tuple[str, str]:
    if mode == "bigscreen":
        return tr("wizard.mode_bigscreen"), tr("wizard.mode_bigscreen_desc")
    if mode == "psvr":
        return tr("wizard.mode_psvr"), tr("wizard.mode_psvr_desc")
    if mode == "frame":
        return tr("tracking.setup_frame"), tr("wizard.mode_frame_desc")
    return tr("wizard.mode_etvr"), tr("wizard.mode_etvr_desc")


def language_label(language: dict) -> str:
    """The native name, with the English name beside it when they differ."""
    native = language.get("native_name") or language.get("code", "")
    english = language.get("name") or ""
    return native if not english or english == native else f"{native} ({english})"


# ---------------------------------------------------------------------------
# Adapter over the real main window
# ---------------------------------------------------------------------------


class AppAdapter:
    """What the wizard needs from AppUI, routed through AppUI's own methods."""

    def __init__(self, app, config, eyes):
        self.app = app
        self.config = config
        # eyes is [right, left], as in eyetrackapp.main().
        self._eyes = {"left": eyes[1], "right": eyes[0]}

    @property
    def settings(self):
        return self.config.settings

    @property
    def dpi_scale(self) -> float:
        return float(getattr(self.app, "_dpi_scale", 1.0) or 1.0)

    def languages(self) -> list[dict]:
        from localization import available_languages

        return available_languages()

    def get_language(self) -> str:
        return getattr(self.settings, "gui_language", None) or "en"

    def set_language(self, code: str) -> None:
        """Save the language and switch the text catalog, so the wizard can be
        rebuilt in it. The rest of the window keeps its text until a restart."""
        from localization import init_localization

        if self.get_language() != code:
            self.config.update({"gui_language": code}, save=True)
        init_localization(code)

    def language_needs_restart(self) -> bool:
        """The main window was built in another language than the saved one."""
        return getattr(self.app, "ui_language", self.get_language()) != self.get_language()

    def modes(self) -> list[str]:
        # Steam Frame is only offered on the headset itself (as in the main window).
        return ["etvr", "bigscreen", "psvr"] + (["frame"] if is_steam_frame() else [])

    def get_mode(self) -> str:
        mode = self.app.mode_var.get()
        variant = str(getattr(self.settings, "gui_model_variant", "") or "").upper()
        if mode == "bigscreen" and variant.startswith("PSVR"):
            return "psvr"
        return mode

    def set_mode(self, mode: str) -> None:
        target = app_mode(mode)
        if self.app.mode_var.get() != target:
            self.app.mode_var.set(target)
            self.app.on_mode_change()
        if target == "bigscreen":
            # Bigscreen/PSVR2 cameras sit fixed upright in the headset, and the
            # wizard skips the rotation step for them: clear any rotation left
            # over from an earlier ETVR setup so NEXT does not get rotated frames.
            for side in ("left", "right"):
                if self.get_rotation(side) != 0:
                    self.set_rotation(side, 0)
        variant = HEADSET_MODEL_VARIANT.get(mode)
        if variant is None:
            return
        # The headset picked here is the model choice. PSVR is never picked by
        # the setup mode on its own, so it is kept as a manual choice;
        # ETVR/BSB go back to following the setup mode.
        settings = self.settings
        settings.gui_model_variant_user_set = mode == "psvr"
        if getattr(settings, "gui_model_variant", None) != variant:
            self.config.update({"gui_model_variant": variant}, save=True)
        else:
            self.config.save()

    def scan(self, on_update) -> None:
        self.app.scan_sources(on_update=on_update)

    def current_sources(self) -> tuple:
        return self.config.left_eye.capture_source, self.config.right_eye.capture_source

    def apply_sources(self, left, right) -> None:
        # Show the scan's friendly label in the main window where there is one.
        labels = {value: label for label, value in self.app._source_display_map.items()}
        for var, value in ((self.app.left_camera_var, left), (self.app.right_camera_var, right)):
            text = "" if not _is_set(value) else str(value)
            var.set(labels.get(text, text))
        self.app.apply_camera_inputs()

    def eye_config(self, side: str):
        return self._eyes[side].config

    def eye_state(self, side: str) -> str:
        eye = self._eyes[side]
        if not _is_set(eye.config.capture_source):
            return "none"
        if not eye.started():
            return "connecting"
        status = eye._effective_camera_status()
        return {"CONNECTED": "connected", "DISCONNECTED": "disconnected"}.get(status.name, "connecting")

    def any_eye_running(self) -> bool:
        return any(eye.started() for eye in self._eyes.values())

    def request_frame(self, side: str, callback) -> None:
        """callback(image) with the camera's next picture, or callback(None) after
        a few seconds without one. Taps the camera like cropping mode does."""
        camera = self._eyes[side]._effective_camera()
        tap: queue.Queue = queue.Queue(maxsize=1)
        camera.set_extra_output_queues([*camera._extra_output_queues, tap])
        root = self.app.root
        remaining = [_FRAME_WAIT_MS // 100]

        def _untap():
            camera.set_extra_output_queues([q for q in camera._extra_output_queues if q is not tap])

        def _poll():
            try:
                image = tap.get_nowait()[0]
            except queue.Empty:
                remaining[0] -= 1
                if remaining[0] > 0:
                    try:
                        root.after(100, _poll)
                        return
                    except tk.TclError:
                        _untap()
                        return
                _untap()
                callback(None)
                return
            _untap()
            callback(image)

        try:
            root.after(100, _poll)
        except tk.TclError:
            _untap()

    def get_rotation(self, side: str) -> float:
        return self._eyes[side].config.rotation_angle

    def set_rotation(self, side: str, degrees: int) -> None:
        eye = self._eyes[side]
        eye.config.rotation_angle = int(degrees)
        # The eye's own Rotation slider: it writes its value back into the config.
        rotation_var = getattr(eye, "rotation_var", None)
        if rotation_var is not None:
            rotation_var.set(int(degrees))
        # Cropping mode redraws its box for the new angle.
        eye.cartesian_needs_update = True
        self.config.save()

    def show_tracking_page(self) -> None:
        self.app.show_page("tracking")

    # Foveated rendering: the "Foveated rendering support" setting, and on Windows the
    # one-time install of PimaxMagic4All and Quad-Views-Foveated (ovr/dfr_setup.py). The
    # step is skipped where the gaze can reach nothing (ovr/foveation_support.py).

    def foveation_on(self) -> bool:
        return bool(getattr(self.settings, "gui_foveation_gaze", False))

    def set_foveation(self, on: bool) -> None:
        if self.foveation_on() != on:
            self.config.update({"gui_foveation_gaze": on}, save=True)

    def foveation_supported(self) -> bool:
        """False where the gaze can reach nothing (a Steam Frame, macOS): no step for it."""
        from ovr import foveation_support

        return foveation_support.supported()

    def dfr_installable(self) -> bool:
        return sys.platform == "win32"

    def dfr_pimax_applies(self) -> bool:
        """PimaxMagic4All works in SteamVR games: without SteamVR on the PC only
        Quad-Views-Foveated (OpenXR games on any runtime) is worth installing."""
        from ovr import foveation_support

        return foveation_support.steamvr_installed()

    def foveation_routes(self) -> dict | None:
        """Where EyeTrackVR's gaze goes on this PC, or None where it goes nowhere (macOS):
        {"steamvr": SteamVR installed, "runtime": active OpenXR runtime's name or "",
        "runtime_steamvr": that runtime is SteamVR's}."""
        if not (sys.platform == "win32" or sys.platform.startswith("linux")):
            return None
        from ovr import steamvr_driver_registration, xr_runtime

        try:
            runtime = xr_runtime.active_runtime()
        except Exception:
            logger.warning("Could not find the OpenXR runtime", exc_info=True)
            runtime = None
        return {
            "steamvr": steamvr_driver_registration.openvrpaths_file() is not None,
            "runtime": runtime.name if runtime is not None and runtime.exists else "",
            "runtime_steamvr": runtime is not None and runtime.kind == xr_runtime.STEAMVR,
        }

    def dfr_auto_enable(self) -> bool:
        """Whether new games get DFR by themselves. Ticked by default on the first run."""
        if not getattr(self.settings, "gui_setup_wizard_done", False):
            return True
        return bool(getattr(self.settings, "gui_dfr_auto_enable", False))

    def set_dfr_auto_enable(self, on: bool) -> None:
        if bool(getattr(self.settings, "gui_dfr_auto_enable", False)) != on:
            self.config.update({"gui_dfr_auto_enable": on}, save=True)

    def dfr_installed(self) -> tuple[bool, bool]:
        """(PimaxMagic4All set up, Quad-Views-Foveated installed)."""
        from ovr import dfr, quad_views

        tool_dir = dfr.dfr_controller.tool_dir()
        pimax = not dfr.tool_missing_files(tool_dir) and dfr.system_files_installed(tool_dir)
        return bool(pimax), quad_views.installed()

    def install_dfr(self, progress) -> str | None:
        """Blocking (call it off the Tk thread). Returns None, or why it failed (the
        <reason> of a "dfr.setup_<reason>" string)."""
        from ovr import dfr, dfr_setup

        try:
            self._dfr_tool_dir = dfr_setup.run(dfr.dfr_controller, progress)
        except dfr_setup.SetupError as e:
            return e.reason
        except Exception:
            logger.exception("Foveated rendering setup failed")
            return dfr_setup.DOWNLOAD_FAILED
        return None

    def apply_quad_views_settings(self, ask) -> None:
        from ovr import dfr_setup

        dfr_setup.apply_quad_views_settings(ask)

    def finish_dfr_install(self) -> None:
        """On the Tk thread, after install_dfr succeeded."""
        from ovr import dfr, dfr_setup

        tool_dir = getattr(self, "_dfr_tool_dir", None)
        if tool_dir:
            dfr_setup.finish(dfr.dfr_controller, tool_dir)
        dfr.dfr_controller.recheck_setup()

    def mark_done(self) -> None:
        self.config.settings.gui_setup_wizard_done = True
        self.config.save()
        # PSVR2 picked, then setup skipped before the camera step.
        if psvr2_toolkit.wants_autofill(self.config):
            self.apply_sources(psvr2_toolkit.SOURCE, psvr2_toolkit.SOURCE)


# ---------------------------------------------------------------------------
# The page
# ---------------------------------------------------------------------------


class SetupWizard:
    MUTED = color("muted")
    # The content column: a comfortable reading width, centred on wide windows.
    COLUMN_WIDTH = 680
    PADDING = 24
    MIN_WRAP = 200

    def __init__(self, parent, adapter):
        """Builds the page into parent (not packed: WizardPage shows and hides it)."""
        self.adapter = adapter
        self.parent = parent
        self.step = STEP_LANGUAGE
        # Hidden without ending setup; resume() shows the same step again.
        self.paused = False
        self._closed = False
        self._after_ids: set[str] = set()
        self._scan_gen = 0
        self._scanning = False
        self._scanned_headset: str | None = None
        self._found: list[Source] = []
        self._label_to_value: dict[str, str] = {}
        self._autofilled: tuple[str, str] | None = None
        self._guessed = False
        self._preview_pending: set[str] = set()
        scale = getattr(adapter, "dpi_scale", 1.0) or 1.0
        self._padding = round(self.PADDING * scale)
        self._column_width = round(self.COLUMN_WIDTH * scale)
        self._wrap = self._column_width - 2 * self._padding
        # (label, share of the column, pixels taken beside it): rewrapped on resize.
        self._wrapped: list[tuple[ttk.Label, float, int]] = []

        self.frame = ttk.Frame(parent)
        # Also gone when the main window closes: late results must then do nothing.
        self.frame.bind("<Destroy>", self._on_destroy, add="+")
        self.frame.bind("<Configure>", self._on_resize, add="+")

        self._title_font = self._font("SunValleySubtitleFont", 1.5, bold=True)
        self._bold_font = self._font("SunValleyBodyStrongFont", 1.0, bold=True)
        self._small_font = self._font("SunValleyCaptionFont", 0.9)
        self._poll_id = None

        self._build()
        self.show_step(STEP_LANGUAGE)

    # -- helpers ----------------------------------------------------------

    def _font(self, name: str, factor: float, bold: bool = False):
        """sv_ttk's named font (the one its labels use, already DPI-scaled by the
        app), else a scaled copy of TkDefaultFont."""
        try:
            return tkfont.nametofont(name, root=self.frame)
        except tk.TclError:
            pass
        base = tkfont.nametofont("TkDefaultFont", root=self.frame)
        size = int(base.cget("size")) or 10
        font = base.copy()
        # Negative Tk font sizes are pixels; keep the sign.
        font.configure(
            size=(-1 if size < 0 else 1) * max(7, round(abs(size) * factor)),
            weight="bold" if bold else "normal",
        )
        return font

    def _wrap_for(self, share: float, beside: int) -> int:
        return max(self.MIN_WRAP, round(self._wrap * share) - beside)

    def _label(self, parent, text="", muted=False, small=False, bold=False, share=1.0, beside=0, **kw):
        """A label that wraps to the column (share of it, minus what sits beside it)."""
        options = {"text": text, "wraplength": self._wrap_for(share, beside), "justify": "left"}
        if muted:
            options["foreground"] = self.MUTED
        if small:
            options["font"] = self._small_font
        if bold:
            options["font"] = self._bold_font
        options.update(kw)
        label = ttk.Label(parent, **options)
        self._wrapped.append((label, share, beside))
        return label

    def _on_resize(self, event) -> None:
        if event.widget is not self.frame or self._closed:
            return
        width = max(1, min(self._column_width, event.width))
        wrap = max(self.MIN_WRAP, width - 2 * self._padding)
        try:
            self._column.place_configure(width=width)
            if wrap != self._wrap:
                self._wrap = wrap
                for label, share, beside in self._wrapped:
                    label.configure(wraplength=self._wrap_for(share, beside))
        except tk.TclError:
            pass

    def _after(self, ms, fn):
        if self._closed:
            return None

        def _run():
            self._after_ids.discard(after_id)
            if self._closed:
                return
            try:
                fn()
            except tk.TclError:
                # The page went away between scheduling and running.
                pass

        try:
            after_id = self.frame.after(ms, _run)
        except tk.TclError:
            return None
        self._after_ids.add(after_id)
        return after_id

    def _cancel_poll(self) -> None:
        if self._poll_id is None:
            return
        self._after_ids.discard(self._poll_id)
        try:
            self.frame.after_cancel(self._poll_id)
        except tk.TclError:
            pass
        self._poll_id = None

    def _cancel_timers(self) -> None:
        for after_id in list(self._after_ids):
            try:
                self.frame.after_cancel(after_id)
            except tk.TclError:
                pass
        self._after_ids.clear()
        self._poll_id = None

    def _on_destroy(self, event) -> None:
        if event.widget is self.frame:
            self._closed = True
            # Their Tcl commands go with the frame; a timer left behind would
            # fire into nothing.
            self._cancel_timers()

    def is_open(self) -> bool:
        if self._closed:
            return False
        try:
            return bool(self.frame.winfo_exists())
        except tk.TclError:
            return False

    def pause(self) -> None:
        """The page was hidden without ending setup (another page opened): keep
        the step and the choices."""
        if self._closed or self.paused:
            return
        self.paused = True
        self._confetti.stop()
        self._cancel_poll()

    def resume(self) -> None:
        """Shown again after pause(): the same step, with its state read afresh."""
        if self._closed or not self.paused:
            return
        self.paused = False
        self.show_step(self.step)

    # -- layout -----------------------------------------------------------

    def _build(self):
        # Fixed width, full height: the footer stays put at the bottom of the
        # page, so Skip/Back/Next never move or drop out of view between steps.
        outer = self._column = ttk.Frame(self.frame, padding=self._padding)
        outer.place(relx=0.5, y=0, anchor="n", relheight=1.0, width=self._column_width)

        header = ttk.Frame(outer)
        header.pack(fill="x")
        self._label(header, tr("wizard.title"), muted=True, small=True, share=0.6).pack(side="left", anchor="w")
        self.step_label = self._label(header, muted=True, small=True, share=0.35)
        self.step_label.pack(side="right", anchor="e")
        self.title_label = ttk.Label(outer, font=self._title_font)
        self.title_label.pack(anchor="w", pady=(2, 12))

        footer = ttk.Frame(outer)
        footer.pack(side="bottom", fill="x")
        ttk.Separator(outer).pack(side="bottom", fill="x", pady=(12, 12))
        self.skip_btn = ttk.Button(footer, text=tr("wizard.skip_btn"), command=self.skip)
        self.skip_btn.pack(side="left")
        self.next_btn = ttk.Button(footer, text=tr("wizard.next_btn"), command=self.next, style="Accent.TButton")
        self.next_btn.pack(side="right")
        self.back_btn = ttk.Button(footer, text=tr("wizard.back_btn"), command=self.back)
        self.back_btn.pack(side="right", padx=(0, 8))

        self.body = ttk.Frame(outer)
        self.body.pack(fill="both", expand=True)
        self.pages = {
            STEP_LANGUAGE: self._build_language(self.body),
            STEP_HEADSET: self._build_headset(self.body),
            STEP_CAMERAS: self._build_cameras(self.body),
            STEP_ROTATE: self._build_rotate(self.body),
            STEP_FOVEATION: self._build_foveation(self.body),
            STEP_DONE: self._build_done(self.body),
        }

    def _build_language(self, parent):
        # Every language in plain sight (not a dropdown), each in its own name.
        page = ttk.Frame(parent)
        self._label(page, tr("wizard.language_intro")).pack(anchor="w", pady=(0, 10))
        try:
            languages = list(self.adapter.languages())
        except Exception:
            logger.warning("Could not list the languages", exc_info=True)
            languages = []
        if not any(lang.get("code") == "en" for lang in languages):
            languages.insert(0, {"code": "en", "name": "English", "native_name": "English"})
        codes = [lang["code"] for lang in languages]
        current = self.adapter.get_language()
        self._language = current if current in codes else "en"
        self.language_var = tk.StringVar(value=self._language)
        self.language_radios = {}
        for lang in languages:
            radio = ttk.Radiobutton(
                page,
                text=language_label(lang),
                variable=self.language_var,
                value=lang["code"],
                command=self._on_language_pick,
            )
            radio.pack(anchor="w", pady=(6, 0))
            self.language_radios[lang["code"]] = radio
        return page

    def _build_headset(self, parent):
        page = ttk.Frame(parent)
        self._label(page, tr("wizard.headset_intro")).pack(anchor="w", pady=(0, 10))
        modes = list(self.adapter.modes())
        current = self.adapter.get_mode()
        self.mode_var = tk.StringVar(value=current if current in modes else modes[0])
        self.mode_radios = {}
        for mode in modes:
            name, desc = _mode_texts(mode)
            radio = ttk.Radiobutton(page, text=name, variable=self.mode_var, value=mode)
            radio.pack(anchor="w", pady=(6, 0))
            self._label(page, desc, muted=True, small=True, beside=28).pack(anchor="w", padx=(28, 0))
            self.mode_radios[mode] = radio
        return page

    def _build_cameras(self, parent):
        page = ttk.Frame(parent)
        self.cam_intro = self._label(page)
        self.cam_intro.pack(anchor="w", pady=(0, 8))

        status_row = ttk.Frame(page)
        status_row.pack(fill="x", pady=(0, 6))
        self.rescan_btn = ttk.Button(status_row, text=tr("wizard.cameras_rescan_btn"), command=self.rescan)
        self.rescan_btn.pack(side="right")
        self.cam_status = self._label(status_row, share=0.75)
        self.cam_status.pack(side="left", anchor="w")
        self.cam_help = self._label(page, muted=True, small=True)

        self.cam_grid = ttk.Frame(page)
        self.cam_grid.columnconfigure(1, weight=1)
        self.left_label = ttk.Label(self.cam_grid, text=tr("wizard.cameras_left"))
        self.left_label.grid(row=0, column=0, sticky="w", padx=(0, 8), pady=4)
        self.left_var = tk.StringVar()
        self.left_combo = ttk.Combobox(self.cam_grid, textvariable=self.left_var, width=40)
        self.left_combo.grid(row=0, column=1, sticky="ew", pady=4)
        self.right_label = ttk.Label(self.cam_grid, text=tr("wizard.cameras_right"))
        self.right_label.grid(row=1, column=0, sticky="w", padx=(0, 8), pady=4)
        self.right_var = tk.StringVar()
        self.right_combo = ttk.Combobox(self.cam_grid, textvariable=self.right_var, width=40)
        self.right_combo.grid(row=1, column=1, sticky="ew", pady=4)
        self.swap_btn = ttk.Button(self.cam_grid, text=tr("wizard.cameras_swap_btn"), command=self.swap)
        self.swap_btn.grid(row=0, column=2, rowspan=2, sticky="ns", padx=(8, 0), pady=4)
        for var in (self.left_var, self.right_var):
            var.trace_add("write", lambda *_a: self._sync_buttons())

        self.cam_guess = self._label(page, tr("wizard.cameras_guess"), small=True)
        self.cam_manual = self._label(page, tr("wizard.cameras_manual_hint"), muted=True, small=True)
        return page

    def _build_rotate(self, parent):
        page = ttk.Frame(parent)
        self._label(page, tr("wizard.rotate_intro")).pack(anchor="w", pady=(0, 6))
        # Cameras mounted at an angle: which way the leftover tilt should go, in
        # words and as a picture (right: outer corners low; wrong: outer corners high).
        hint = ttk.Frame(page)
        hint.pack(fill="x", pady=(0, 12))
        example = self._tilt_example(hint)
        example.pack(side="right", padx=(12, 0))
        beside = example.winfo_reqwidth() + 12
        self._label(hint, tr("wizard.rotate_tilt_hint"), muted=True, small=True, beside=beside).pack(
            side="left", anchor="w"
        )
        self.rotate_none = self._label(page, tr("wizard.rotate_no_camera"), muted=True)
        # The eyes side by side, each centred in half the page (both in the middle
        # when only one camera is in use).
        self.rotate_row = ttk.Frame(page)
        self.rotate_row.pack(fill="x")
        self.rotate_row.columnconfigure((0, 1), weight=1, uniform="eye")
        scale = getattr(self.adapter, "dpi_scale", 1.0) or 1.0
        box = round(_PREVIEW_BOX * scale)
        # The size now, and the range _fit_previews keeps it in.
        self._preview_box = box
        self._preview_box_range = (round(_PREVIEW_MIN_BOX * scale), box)
        self._preview_pending = set()
        self.rotate_cols, self.rotate_previews, self.rotate_buttons = {}, {}, {}
        self.rotate_holders = {}
        turn_icons = {clockwise: self._turn_icon(clockwise) for clockwise in (False, True)}
        for side, text in (("left", tr("wizard.check_left_eye")), ("right", tr("wizard.check_right_eye"))):
            column = ttk.Frame(self.rotate_row)
            ttk.Label(column, text=text, font=self._bold_font).pack(anchor="w")
            # A fixed square, so the buttons below don't move as pictures come and go
            # (_fit_previews makes it smaller in a short window).
            holder = tk.Frame(column, width=box, height=box, background=color("surface"))
            holder.pack_propagate(False)
            holder.pack(anchor="w", pady=(6, 8))
            preview = tk.Label(
                holder,
                background=color("surface"),
                foreground=self.MUTED,
                font=self._small_font,
                wraplength=box - 24,
                justify="center",
            )
            preview.pack(fill="both", expand=True)
            # One row under the picture, as wide as it: a quarter turn each way.
            # (One row, not a button per angle: a second row drops off the bottom
            # of the window on a small screen.)
            buttons = ttk.Frame(column)
            buttons.pack(fill="x")
            buttons.columnconfigure((0, 1), weight=1, uniform="turn")
            self.rotate_buttons[side] = {}
            for col, (name, clockwise) in enumerate((("ccw", False), ("cw", True))):
                button = ttk.Button(
                    buttons,
                    image=turn_icons[clockwise],
                    command=lambda s=side, c=clockwise: self.turn(s, c),
                )
                button.image = turn_icons[clockwise]  # Tk keeps no reference of its own
                button.grid(row=0, column=col, sticky="ew", padx=(0 if col == 0 else 3, 3 if col == 0 else 0))
                self.rotate_buttons[side][name] = button
            self.rotate_cols[side] = column
            self.rotate_holders[side] = holder
            self.rotate_previews[side] = preview
        return page

    def _fit_previews(self) -> None:
        """Make the camera pictures smaller when the window is too short for the
        page, so the turn buttons under them stay in view (the footer is pinned
        to the bottom, and what does not fit above it is cut off); full size
        again when there is room. Called from the picture poll, so the page has
        been laid out since the last change."""
        page = self.pages[STEP_ROTATE]
        height = page.winfo_height()
        if height <= 1 or not any(column.winfo_manager() for column in self.rotate_cols.values()):
            return  # not on screen yet, or no camera to show
        smallest, largest = self._preview_box_range
        rest = page.winfo_reqheight() - self._preview_box  # everything but the picture
        box = max(smallest, min(largest, height - rest))
        if box == self._preview_box:
            return
        self._preview_box = box
        for side, holder in self.rotate_holders.items():
            holder.configure(width=box, height=box)
            self.rotate_previews[side].configure(wraplength=max(1, box - 24))

    def _turn_icon(self, clockwise: bool):
        """A circular arrow, clockwise or counter-clockwise, in the buttons' text
        colour. Drawn with PIL at 4x and scaled down, like the tilt example: no
        font everywhere has the glyph."""
        from PIL import Image, ImageDraw, ImageTk

        scale = getattr(self.adapter, "dpi_scale", 1.0) or 1.0
        size = round(20 * scale)
        k = 4  # supersampling
        try:
            foreground = ttk.Style(self.frame).lookup("TButton", "foreground") or color("fg")
            fill = tuple(c >> 8 for c in self.frame.winfo_rgb(str(foreground)))
        except tk.TclError:
            fill = (128, 128, 128)
        # Clear, in the arrow's own colour: scaling down then leaves no dark fringe.
        image = Image.new("RGBA", (size * k, size * k), fill + (0,))
        draw = ImageDraw.Draw(image)
        ink = fill + (255,)
        centre = size * k / 2
        radius, stroke = size * k * 0.31, max(1, round(size * k * 0.09))

        def at(degrees, r=radius):
            # PIL's angles: from 3 o'clock, clockwise.
            t = math.radians(degrees)
            return (centre + r * math.cos(t), centre + r * math.sin(t))

        # Clockwise from the right to just past the top, open at the upper right.
        start, end = 0, 285
        outer = radius + stroke / 2
        draw.arc((centre - outer, centre - outer, centre + outer, centre + outer), start, end, fill=ink, width=stroke)
        x, y = at(start)
        draw.ellipse((x - stroke / 2, y - stroke / 2, x + stroke / 2, y + stroke / 2), fill=ink)  # a round end
        # The head: across the line at its end, pointing on along the circle.
        t = math.radians(end)
        head = size * k * 0.2
        tip = (at(end)[0] - head * 1.3 * math.sin(t), at(end)[1] + head * 1.3 * math.cos(t))
        draw.polygon([at(end, radius - head), at(end, radius + head), tip], fill=ink)
        if not clockwise:
            image = image.transpose(Image.FLIP_LEFT_RIGHT)
        return ImageTk.PhotoImage(image.resize((size, size), Image.LANCZOS), master=self.frame)

    def _tilt_example(self, parent):
        """Two eyes with their outer corners low (right, ✓) and high (wrong, ✗), as a
        camera picture shows them: the eye on the left has its outer corner on the left.
        A faint line through each eye's corners makes the slope plain: / \\ versus \\ /.
        Drawn with PIL at 4x and scaled down, so the curves are smooth everywhere."""
        from PIL import Image, ImageDraw, ImageTk

        scale = getattr(self.adapter, "dpi_scale", 1.0) or 1.0
        k = 4  # supersampling
        u = lambda v: v * scale * k  # noqa: E731
        width, height = round(250 * scale), round(52 * scale)
        image = Image.new("RGB", (width * k, height * k), color("bg"))
        draw = ImageDraw.Draw(image)
        stroke = max(1, round(u(1.6)))

        def eye(cx, cy, tilt_deg):
            a, b = u(16), u(7.5)  # half width, half height of the upper lid
            t = math.radians(tilt_deg)

            def at(x, y):
                return (cx + x * math.cos(t) - y * math.sin(t), cy + x * math.sin(t) + y * math.cos(t))

            # The corners' line, a little past each corner.
            draw.line([at(-a - u(7), 0), at(a + u(7), 0)], fill=color("border"), width=max(1, round(u(1.4))))
            # An almond: a full upper lid and a flatter lower one, meeting at the corners.
            steps = 40
            upper = [at(x, -b * (1 - (x / a) ** 2) ** 0.75) for x in (-a + 2 * a * i / steps for i in range(steps + 1))]
            lower = [
                at(x, b * 0.75 * (1 - (x / a) ** 2) ** 0.85) for x in (a - 2 * a * i / steps for i in range(steps + 1))
            ]
            outline = upper + lower
            draw.polygon(outline, fill=color("bg"))
            r = u(4.6)
            draw.ellipse((cx - r, cy - r, cx + r, cy + r), fill=color("accent"))
            draw.line(outline + [outline[0]], fill=color("fg"), width=stroke, joint="curve")

        cy = height * k / 2
        marks = []
        for left, tilt, mark, mark_colour in (
            (0, 22, "✓", color("wide_point")),
            (u(132), -22, "✗", color("blink_point")),
        ):
            # 22: left eye "/" and right eye "\\" (outer corners low); -22: the reverse.
            eye(left + u(24), cy, -tilt)
            eye(left + u(70), cy, tilt)
            marks.append((left + u(106), mark, mark_colour))
        photo = ImageTk.PhotoImage(image.resize((width, height), Image.LANCZOS))
        # The marks are text: drawn by Tk in the theme's font, over the picture.
        canvas = tk.Canvas(parent, width=width, height=height, background=color("bg"), highlightthickness=0, bd=0)
        canvas.create_image(0, 0, image=photo, anchor="nw")
        canvas.image = photo  # Tk keeps no reference of its own
        for x, mark, mark_colour in marks:
            canvas.create_text(x / k, height / 2, text=mark, fill=mark_colour, font=self._bold_font)
        return canvas

    def _build_foveation(self, parent):
        page = ttk.Frame(parent)
        self._label(page, tr("wizard.foveation_intro")).pack(anchor="w", pady=(0, 10))
        self.foveation_var = tk.BooleanVar(value=bool(self.adapter.foveation_on()))
        self.foveation_cb = ttk.Checkbutton(
            page, text=tr("dfr.support"), variable=self.foveation_var, command=self._on_foveation_toggle
        )
        self.foveation_cb.pack(anchor="w")

        # Windows and Linux: where the gaze goes, from what is installed and active.
        self.reach_box = ttk.Frame(page)
        self._label(self.reach_box, tr("wizard.foveation_reach"), bold=True).pack(anchor="w", pady=(12, 2))
        self.reach_steamvr = self._label(self.reach_box, share=0.9)
        self.reach_steamvr.pack(anchor="w", padx=(12, 0))
        self.reach_openxr = self._label(self.reach_box, share=0.9)
        self.reach_openxr.pack(anchor="w", padx=(12, 0))
        self.reach_linux = self._label(self.reach_box, tr("wizard.foveation_linux_hint"), muted=True, small=True)

        # Windows: what is installed, and one button for the rest.
        self.dfr_box = ttk.Frame(page)
        rows = ttk.Frame(self.dfr_box)
        rows.pack(fill="x", pady=(12, 0))
        self.dfr_status = {}
        self.dfr_names = {}
        for row, name in enumerate(("PimaxMagic4All", "Quad-Views-Foveated")):
            self.dfr_names[name] = ttk.Label(rows, text=name, font=self._bold_font)
            self.dfr_names[name].grid(row=row, column=0, sticky="w", padx=(0, 12), pady=3)
            label = self._label(rows, share=0.6)
            label.grid(row=row, column=1, sticky="w", pady=3)
            self.dfr_status[name] = label
        self.dfr_install_btn = ttk.Button(
            self.dfr_box, text=tr("wizard.foveation_install_btn"), command=self.install_dfr, style="Accent.TButton"
        )
        self.dfr_message = self._label(self.dfr_box, muted=True, small=True)
        # Windows: turn per-game DFR on by itself in new games. Saved on leaving the step;
        # the choice survives a rebuild (a language change).
        if not hasattr(self, "_auto_choice"):
            self._auto_choice = self._adapter_auto()
        self.auto_box = ttk.Frame(page)
        self.auto_var = tk.BooleanVar(value=self._auto_choice)
        self.auto_cb = ttk.Checkbutton(
            self.auto_box, text=tr("dfr.auto_enable"), variable=self.auto_var, command=self._on_auto_toggle
        )
        self.auto_cb.pack(anchor="w", pady=(12, 0))
        self._label(self.auto_box, tr("dfr.auto_enable_tip"), muted=True, small=True, beside=28).pack(
            anchor="w", padx=(28, 0)
        )
        # Kept across a rebuild (a language change): an install still running
        # must keep its button disabled, or a second click starts another one.
        self._dfr_step = getattr(self, "_dfr_step", None)  # set while the install runs
        self._dfr_error = getattr(self, "_dfr_error", None)
        return page

    def _build_done(self, parent):
        page = ttk.Frame(parent)
        self._confetti = Confetti(page, self._after, getattr(self.adapter, "dpi_scale", 1.0) or 1.0)
        self.done_summary = self._label(page)
        self.done_summary.pack(anchor="w", pady=(0, 12))
        self._label(
            page,
            tr("wizard.done_where", calibrate=tr("tracking.start_calibration")),
        ).pack(anchor="w", pady=(0, 8))
        self._label(page, tr("wizard.done_reopen", button=tr("wizard.open_btn")), muted=True, small=True).pack(
            anchor="w"
        )
        self.done_restart = self._label(page, tr("wizard.done_restart_language"), bold=True)
        return page

    # -- step 1: language -------------------------------------------------

    def _on_language_pick(self) -> None:
        code = self.language_var.get()
        if self._closed or code == self._language:
            return
        old_not_used = tr("wizard.cameras_not_used")
        try:
            self.adapter.set_language(code)
        except Exception:
            logger.warning("Could not change the language", exc_info=True)
            self.language_var.set(self._language)
            return
        self._language = code
        # Re-text the page in the new language once the click has finished
        # (the radio button that was clicked is rebuilt too).
        self._after(0, lambda: self._rebuild(old_not_used))

    def _rebuild(self, old_not_used: str = "") -> None:
        """Build the page again in the current language, keeping the choices."""
        if self._closed:
            return
        not_used = tr("wizard.cameras_not_used")
        mode = self.mode_var.get()
        cameras = [not_used if v == old_not_used else v for v in (self.left_var.get(), self.right_var.get())]
        self._cancel_poll()
        self._column.destroy()
        self._wrapped = []
        self._build()
        width = self.frame.winfo_width()
        if width > 1:
            self._column.place_configure(width=max(1, min(self._column_width, width)))
        if mode in self.mode_radios:
            self.mode_var.set(mode)
        self.left_var.set(cameras[0])
        self.right_var.set(cameras[1])
        self._refresh_choices()
        self.show_step(self.step)

    # -- navigation -------------------------------------------------------

    def show_step(self, step: int) -> None:
        self.step = step
        self._confetti.stop()
        for page in self.pages.values():
            page.pack_forget()
        self.pages[step].pack(fill="both", expand=True)
        titles = {
            STEP_LANGUAGE: tr("wizard.language_title"),
            STEP_HEADSET: tr("wizard.headset_title"),
            STEP_CAMERAS: tr("wizard.cameras_title"),
            STEP_ROTATE: tr("wizard.rotate_title"),
            STEP_FOVEATION: tr("wizard.foveation_title"),
            STEP_DONE: tr("wizard.done_title"),
        }
        self.title_label.configure(text=titles[step])
        # A step this machine never has isn't counted, nor rotation in Bigscreen mode
        # (known from the headset step on). The Quest's rotation skip depends on the
        # cameras picked on the way, so that one keeps its number.
        absent = [s for s in (STEP_FOVEATION,) if self._skipped(s)]
        if self._bigscreen_mode():
            absent.append(STEP_ROTATE)
        current = step + 1 - sum(1 for s in absent if s < step)
        self.step_label.configure(text=tr("wizard.step_of", current=current, total=STEP_COUNT - len(absent)))
        if step == STEP_CAMERAS:
            self._enter_cameras()
        elif step == STEP_ROTATE:
            self._enter_rotate()
        elif step == STEP_FOVEATION:
            self._refresh_foveation()
        elif step == STEP_DONE:
            self._refresh_done()
        if step == STEP_ROTATE and self._poll_id is None and not self.paused:
            self._poll_id = self._after(_PREVIEW_MS, self._poll)
        self._sync_buttons()

    def next(self) -> None:
        if self._closed:
            return
        if self.step == STEP_HEADSET:
            self.adapter.set_mode(self.mode_var.get())
        elif self.step == STEP_CAMERAS:
            if not self._can_apply_cameras():
                return
            self.adapter.apply_sources(*self.selected_sources())
        elif self.step == STEP_FOVEATION:
            self._save_auto_choice()
        elif self.step == STEP_DONE:
            self.finish()
            return
        step = self.step + 1
        while step < STEP_DONE and self._skipped(step):
            step += 1
        self.show_step(step)
        if step == STEP_DONE:
            self._confetti.burst()

    def back(self) -> None:
        if not self._closed and self.step > STEP_LANGUAGE:
            step = self.step - 1
            while step > STEP_LANGUAGE and self._skipped(step):
                step -= 1
            self.show_step(step)

    def _skipped(self, step: int) -> bool:
        """Steps with nothing to do here: rotation when the Quest tracks or in
        Bigscreen mode (its camera is fixed in the headset), foveated rendering
        where the gaze can reach nothing (a Steam Frame)."""
        if step == STEP_ROTATE:
            return self._bigscreen_mode() or self._quest_tracks()
        if step == STEP_FOVEATION:
            return not self._adapter_flag("foveation_supported", True)
        return False

    def _adapter_flag(self, name: str, default: bool) -> bool:
        getter = getattr(self.adapter, name, None)
        try:
            return bool(getter()) if getter else default
        except Exception:
            logger.warning("Could not check %s", name, exc_info=True)
            return default

    def _bigscreen_mode(self) -> bool:
        """Bigscreen mode (a Bigscreen Beyond, or a PSVR2 running in it)."""
        try:
            return app_mode(self.adapter.get_mode()) == "bigscreen"
        except Exception:
            logger.warning("Could not read the setup mode", exc_info=True)
            return False

    def _quest_tracks(self) -> bool:
        """The Quest app tracks (quest_link): there is no picture here to turn."""
        used = [s for s in self.adapter.current_sources() if _is_set(s)]
        return bool(used) and all(is_quest_source(s) for s in used)

    def skip(self) -> None:
        """Skip setup: never open by itself again."""
        self._end()

    def finish(self) -> None:
        self._end()

    def _end(self) -> None:
        """Mark setup done and hand the window back to the Tracking page."""
        if self._closed:
            return
        self._mark_done()
        self.close()
        try:
            self.adapter.show_tracking_page()
        except Exception:
            logger.warning("Could not show the tracking page", exc_info=True)

    def _mark_done(self) -> None:
        try:
            self.adapter.mark_done()
        except Exception:
            logger.warning("Could not save the setup wizard state", exc_info=True)

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        self._cancel_timers()
        try:
            self.frame.destroy()
        except tk.TclError:
            pass

    def _sync_buttons(self) -> None:
        if self._closed:
            return
        try:
            self.back_btn.state(["!disabled"] if self.step > STEP_LANGUAGE else ["disabled"])
            text = tr("wizard.finish_btn") if self.step == STEP_DONE else tr("wizard.next_btn")
            self.next_btn.configure(text=text)
            ok = self.step != STEP_CAMERAS or self._can_apply_cameras()
            self.next_btn.state(["!disabled"] if ok else ["disabled"])
        except tk.TclError:
            pass

    # -- step 5: foveated rendering ---------------------------------------

    def _on_foveation_toggle(self) -> None:
        try:
            self.adapter.set_foveation(bool(self.foveation_var.get()))
        except Exception:
            logger.warning("Could not save the foveated rendering setting", exc_info=True)
        self._refresh_foveation()

    def _adapter_auto(self) -> bool:
        getter = getattr(self.adapter, "dfr_auto_enable", None)
        try:
            return bool(getter()) if getter else False
        except Exception:
            logger.warning("Could not read the automatic DFR setting", exc_info=True)
            return False

    def _on_auto_toggle(self) -> None:
        self._auto_choice = bool(self.auto_var.get())

    def _save_auto_choice(self) -> None:
        setter = getattr(self.adapter, "set_dfr_auto_enable", None)
        if setter is None or not self.adapter.dfr_installable() or not self.foveation_var.get():
            return
        if not self._adapter_flag("dfr_pimax_applies", True):
            return  # the choice wasn't shown: it is PimaxMagic4All's
        try:
            setter(bool(self._auto_choice))
        except Exception:
            logger.warning("Could not save the automatic DFR setting", exc_info=True)

    def _refresh_reach(self) -> bool:
        """Fill in where the gaze goes; False where it goes nowhere."""
        getter = getattr(self.adapter, "foveation_routes", None)
        try:
            routes = getter() if getter else None
        except Exception:
            logger.warning("Could not check where gaze goes", exc_info=True)
            routes = None
        if not routes:
            return False
        self.reach_steamvr.configure(
            text=tr("wizard.foveation_steamvr_ok") if routes.get("steamvr") else tr("wizard.foveation_steamvr_missing")
        )
        runtime = routes.get("runtime") or ""
        if not runtime:
            openxr = tr("wizard.foveation_openxr_missing")
        elif routes.get("runtime_steamvr"):
            openxr = tr("wizard.foveation_openxr_steamvr")
        else:
            openxr = tr("wizard.foveation_openxr_ok", runtime=runtime)
        self.reach_openxr.configure(text=openxr)
        if self.adapter.dfr_installable():
            self.reach_linux.pack_forget()
        elif self.reach_linux.winfo_manager() != "pack":
            self.reach_linux.pack(anchor="w", pady=(6, 0))
        return True

    def _refresh_foveation(self) -> None:
        if self._closed:
            return
        on = bool(self.foveation_var.get())
        installable = bool(self.adapter.dfr_installable())
        reach = on and self._refresh_reach()
        # Repacked in order each time, so they never swap places.
        for box in (self.reach_box, self.dfr_box, self.auto_box):
            box.pack_forget()
        if reach:
            self.reach_box.pack(fill="x")
        if not installable or not on:
            return
        self.dfr_box.pack(fill="x")
        # Without SteamVR on the PC, PimaxMagic4All and its automatic switch don't apply.
        pimax = self._adapter_flag("dfr_pimax_applies", True)
        if pimax:
            self.auto_box.pack(fill="x")
        try:
            done = tuple(self.adapter.dfr_installed())
        except Exception:
            logger.warning("Could not check the foveated rendering tools", exc_info=True)
            done = (False, False)
        needed = []
        for name, ok in zip(self.dfr_status, done):
            shown = pimax or name != "PimaxMagic4All"
            for widget in (self.dfr_names[name], self.dfr_status[name]):
                if shown:
                    widget.grid()
                else:
                    widget.grid_remove()
            if shown:
                needed.append(ok)
            self.dfr_status[name].configure(
                text=tr("wizard.foveation_installed") if ok else tr("wizard.foveation_missing")
            )
        busy = self._dfr_step is not None
        message = ""
        if all(needed) and not busy:
            self.dfr_install_btn.pack_forget()
        else:
            self.dfr_install_btn.pack(anchor="w", pady=(10, 0))
            self.dfr_install_btn.state(["disabled"] if busy else ["!disabled"])
            if busy:
                steps = {"download": "dfr.setup_downloading", "download_quad_views": "dfr.setup_downloading_quad_views"}
                message = tr(steps.get(self._dfr_step, "dfr.setup_installing"))
            elif self._dfr_error:
                error = self._dfr_error
                message = tr(f"dfr.setup_{error}")
            else:
                message = tr("wizard.foveation_hint")
        self.dfr_message.configure(text=message)
        if message:
            self.dfr_message.pack(anchor="w", pady=(6, 0))
        else:
            self.dfr_message.pack_forget()

    def install_dfr(self) -> None:
        """Download and install both tools (one Windows prompt) without blocking the page."""
        if self._closed or self._dfr_step is not None:
            return
        self._dfr_step = "start"
        self._dfr_error = None
        self._refresh_foveation()

        def progress(step):
            self._dfr_step = step  # shown by the next poll

        def work():
            error = self.adapter.install_dfr(progress)

            def done():
                if self._closed:
                    return
                self._dfr_step = None
                self._dfr_error = error
                if error is None:
                    try:
                        self.adapter.finish_dfr_install()
                        self.adapter.apply_quad_views_settings(
                            lambda: ui_dialog.ask_yes_no(self.frame, tr("dfr.section"), tr("dfr.qvf_settings_replace"))
                        )
                    except Exception:
                        logger.warning("Could not finish the foveated rendering setup", exc_info=True)
                self._refresh_foveation()

            try:
                self.frame.after(0, done)
            except (tk.TclError, RuntimeError):
                pass  # window closed meanwhile

        def poll():
            if self._dfr_step is not None and not self._closed:
                self._refresh_foveation()
                self._after(_POLL_MS, poll)

        threading.Thread(target=work, daemon=True, name="WizardDfrSetup").start()
        self._after(_POLL_MS, poll)

    # -- step 3: cameras --------------------------------------------------

    def _headset(self) -> str:
        """The headset choice ("etvr", "bigscreen", "psvr" or "frame")."""
        return self.mode_var.get()

    def _mode(self) -> str:
        """The main window's setup mode for it (PSVR runs in Bigscreen mode)."""
        return app_mode(self.mode_var.get())

    def _enter_cameras(self) -> None:
        mode, headset = self._mode(), self._headset()
        frame = mode == "frame"
        intro = {
            "etvr": tr("wizard.cameras_intro_etvr"),
            "bigscreen": tr("wizard.cameras_intro_bigscreen"),
            "frame": tr("wizard.cameras_intro_frame"),
        }[mode]
        if headset == "psvr" and psvr2_toolkit.supported():
            intro = tr("wizard.cameras_intro_psvr2", source=psvr2_toolkit.LABEL)
        self.cam_intro.configure(text=intro)
        for widget in (self.cam_grid, self.cam_guess, self.cam_manual, self.cam_help):
            widget.pack_forget()
        if frame:
            self.cam_status.configure(text="")
            self.rescan_btn.pack_forget()
            return
        if not self.rescan_btn.winfo_manager():
            self.rescan_btn.pack(side="right")
        self.cam_grid.pack(fill="x", pady=(4, 0))
        self.cam_manual.pack(anchor="w", pady=(6, 0))
        bigscreen = mode == "bigscreen"
        self.left_label.configure(text=tr("wizard.cameras_one") if bigscreen else tr("wizard.cameras_left"))
        if bigscreen:
            self.right_label.grid_remove()
            self.right_combo.grid_remove()
            self.swap_btn.grid_remove()
        else:
            self.right_label.grid()
            self.right_combo.grid()
            self.swap_btn.grid()
        if self._scanned_headset != headset:
            self._scanned_headset = headset
            self._autofilled = None
            self._guessed = False
            # A different headset: forget a scan still running for the old one.
            self._scan_gen += 1
            self._scanning = False
            left, right = self._saved_sources()
            self.left_var.set(self._label_for(left))
            self.right_var.set("" if bigscreen else self._label_for(right))
            self.rescan()
        else:
            self._refresh_cam_status()

    def _saved_sources(self) -> tuple:
        """The saved sources this headset can have: the PSVR2's cameras are only for
        a PSVR2, and a PSVR2 has no use for an address nobody chose for it."""
        psvr2 = self._headset() == "psvr"

        def usable(value):
            if psvr2 and psvr2_toolkit.supported():
                return not psvr2_toolkit.replaceable(value)
            return not psvr2_toolkit.is_psvr2_source(value)

        return tuple(value if usable(value) else None for value in self.adapter.current_sources())

    def _label_for(self, value) -> str:
        if not _is_set(value):
            return ""
        value = str(value)
        for label, mapped in self._label_to_value.items():
            if mapped == value:
                return label
        label = source_label(value)
        if label in self._label_to_value and self._label_to_value[label] != value:
            label = value
        self._label_to_value[label] = value
        return label

    def value_for(self, text: str) -> str:
        text = (text or "").strip()
        if text == tr("wizard.cameras_not_used"):
            return ""
        return self._label_to_value.get(text, text)

    def selected_sources(self) -> tuple[str, str]:
        mode = self._mode()
        if mode == "frame":
            assignment = proposed_assignment("frame", [])
            return assignment.left, assignment.right
        left = self.value_for(self.left_var.get())
        if mode == "bigscreen":
            return left, left
        return left, self.value_for(self.right_var.get())

    def _can_apply_cameras(self) -> bool:
        if self._mode() == "frame":
            return True
        return any(_is_set(v) for v in self.selected_sources())

    def rescan(self) -> None:
        if self._closed or self._scanning or self._mode() == "frame":
            return
        self._scan_gen += 1
        gen = self._scan_gen
        self._scanning = True
        self._refresh_cam_status()

        def _update(source_map, done):
            self._on_scan_update(gen, source_map, done)

        try:
            self.adapter.scan(_update)
        except Exception:
            logger.exception("Camera scan failed")
            self._on_scan_update(gen, {}, True)
            return
        self._after(_SCAN_WATCHDOG_MS, lambda: self._on_scan_update(gen, None, True))

    def _on_scan_update(self, gen, source_map, done) -> None:
        """Runs on the Tk thread; ignored once the wizard is closed or a newer scan started."""
        if self._closed or gen != self._scan_gen:
            return
        try:
            if source_map is not None:
                psvr2 = self._headset() == "psvr"
                self._found = [s for s in sources_from_scan(source_map) if psvr2 or s.kind != "psvr2"]
                for source in self._found:
                    self._label_to_value[source.label] = source.value
                self._refresh_choices()
                if any(s.kind == "psvr2" for s in self._found):
                    self._autofill()  # known already: no need to wait for the scan
            if done and self._scanning:
                self._scanning = False
                self._autofill()
            self._refresh_cam_status()
            self._sync_buttons()
        except tk.TclError:
            pass

    def _refresh_choices(self) -> None:
        labels = [s.label for s in self._found]
        # Keep a source that is set but was not found (the scan skips ports in use).
        for value in self._saved_sources():
            label = self._label_for(value)
            if label and label not in labels:
                labels.append(label)
        labels.append(tr("wizard.cameras_not_used"))
        self.left_combo.configure(values=labels)
        self.right_combo.configure(values=labels)

    def _autofill(self) -> None:
        current = (self.left_var.get().strip(), self.right_var.get().strip())
        # Never overwrite a choice the user made.
        if current != ("", "") and current != self._autofilled:
            return
        assignment = proposed_assignment(self._headset(), self._found)
        if assignment.left is None and assignment.right is None:
            self._guessed = False
            return
        left = self._label_for(assignment.left)
        right = "" if self._mode() == "bigscreen" else self._label_for(assignment.right)
        self.left_var.set(left)
        self.right_var.set(right)
        self._autofilled = (left, right)
        self._guessed = not assignment.sure

    def _refresh_cam_status(self) -> None:
        self.cam_help.pack_forget()
        self.cam_guess.pack_forget()
        if self._scanning:
            self.cam_status.configure(text=tr("wizard.cameras_searching"))
            self.rescan_btn.state(["disabled"])
            return
        self.rescan_btn.state(["!disabled"])
        if not self._found:
            self.cam_status.configure(text=tr("wizard.cameras_none_found"))
            help_key = self._mode() == "bigscreen"
            self.cam_help.configure(
                text=tr("wizard.cameras_help_bigscreen")
                if help_key
                else tr("wizard.cameras_help_etvr") + "\n" + tr("wizard.cameras_help_quest")
            )
            self.cam_help.pack(anchor="w", pady=(0, 8), before=self.cam_grid)
            return
        # The PSVR2 entry is always there: it says nothing about what is connected.
        cameras = sum(s.kind != "psvr2" for s in self._found)
        self.cam_status.configure(text=tr("wizard.cameras_found", count=cameras) if cameras else "")
        if self._guessed and (self.left_var.get().strip(), self.right_var.get().strip()) == self._autofilled:
            self.cam_guess.pack(anchor="w", pady=(6, 0), before=self.cam_manual)

    def swap(self) -> None:
        left, right = self.left_var.get(), self.right_var.get()
        self.left_var.set(right)
        self.right_var.set(left)
        self._guessed = False
        self._refresh_cam_status()

    def _poll(self) -> None:
        self._poll_id = None
        if self._closed or self.paused:
            return
        if self.step == STEP_ROTATE:
            self._fit_previews()
            self._refresh_rotate()
            self._poll_id = self._after(_PREVIEW_MS, self._poll)

    # -- step 4: camera rotation -------------------------------------------

    def _enter_rotate(self) -> None:
        sides = self._active_sides()
        for column in self.rotate_cols.values():
            column.grid_forget()
        for index, side in enumerate(sides):
            self.rotate_cols[side].grid(row=0, column=index, columnspan=2 if len(sides) == 1 else 1, sticky="n")
            self.rotate_previews[side].configure(image="", text=tr("wizard.rotate_waiting"))
            self.rotate_previews[side].image = None
        if sides:
            self.rotate_none.pack_forget()
        else:
            self.rotate_none.pack(anchor="w", before=self.rotate_row)
        self._refresh_rotate()

    def turn(self, side: str, clockwise: bool) -> None:
        """Turn this eye's picture a quarter turn."""
        if self._closed:
            return
        try:
            self.adapter.set_rotation(side, next_rotation(self.adapter.get_rotation(side), clockwise))
        except Exception:
            logger.warning("Could not set the %s camera rotation", side, exc_info=True)

    def _refresh_rotate(self) -> None:
        """Ask each shown eye's camera for its next picture (one request at a time)."""
        for side in self._active_sides():
            if side in self._preview_pending:
                continue
            self._preview_pending.add(side)
            try:
                self.adapter.request_frame(side, lambda image, s=side: self._show_preview(s, image))
            except Exception:
                logger.warning("Could not read a picture from the %s camera", side, exc_info=True)
                self._preview_pending.discard(side)

    def _show_preview(self, side: str, image) -> None:
        self._preview_pending.discard(side)
        if self._closed or self.step != STEP_ROTATE:
            return
        label = self.rotate_previews[side]
        if image is None:
            label.configure(image="", text=tr("wizard.rotate_waiting"))
            label.image = None
            return
        try:
            from PIL import Image, ImageTk

            rgb = preview_image(image, self._mode(), side, self.adapter.get_rotation(side), self._preview_box)
            photo = ImageTk.PhotoImage(Image.fromarray(rgb), master=label)
        except Exception:
            logger.debug("Could not show the %s camera picture", side, exc_info=True)
            return
        label.configure(image=photo, text="")
        label.image = photo  # Tk keeps no reference of its own

    def _active_sides(self) -> list[str]:
        return [side for side in SIDES if self.adapter.eye_state(side) != "none"]

    # -- step 6: done -----------------------------------------------------

    def _refresh_done(self) -> None:
        mode = self._mode()
        left, right = self.adapter.current_sources()
        not_used = tr("wizard.cameras_not_used")

        def name(value):
            return self._label_for(value) or not_used

        lines = [tr("wizard.done_headset", headset=_mode_texts(self._headset())[0])]
        if mode == "bigscreen":
            lines.append(tr("wizard.done_camera", camera=name(left)))
        elif mode != "frame":
            lines.append(tr("wizard.done_left", camera=name(left)))
            lines.append(tr("wizard.done_right", camera=name(right)))
        lines.append(tr("wizard.done_tracker", tracker=tracker_name(self.adapter.settings)))
        self.done_summary.configure(text="\n".join(lines))
        try:
            restart = bool(self.adapter.language_needs_restart())
        except Exception:
            restart = False
        if restart:
            self.done_restart.pack(anchor="w", pady=(12, 0))
        else:
            self.done_restart.pack_forget()


# ---------------------------------------------------------------------------
# The wizard as a page of the main window
# ---------------------------------------------------------------------------


class WizardPage:
    """The setup wizard in place of the main window's other pages.

    AppUI.show_page() calls sync() on every page switch. While the wizard shows,
    it fills the page area and the navigation bar is hidden, so its own buttons
    are the way out: Skip setup and Finish end it and return to the Tracking
    page. Any other page switch (other code opening a page) pauses it: it keeps its step and choices, the
    navigation comes back, and the Tracking page's wizard button reads
    "Continue setup" until show_page("wizard") resumes it.
    """

    PAGE = "wizard"

    def __init__(self, content, nav_bar, button, make_adapter):
        self.content = content  # the frame the pages are packed into
        self.nav_bar = nav_bar  # packed before content
        self.button = button  # the Tracking page's wizard button, or None
        self._make_adapter = make_adapter
        self._nav_pack: dict = {}
        self.wizard: SetupWizard | None = None

    def _live(self) -> SetupWizard | None:
        if self.wizard is not None and not self.wizard.is_open():
            self.wizard = None
        return self.wizard

    @property
    def visible(self) -> bool:
        wizard = self._live()
        return wizard is not None and bool(wizard.frame.winfo_manager())

    @property
    def paused(self) -> bool:
        wizard = self._live()
        return wizard is not None and wizard.paused

    def sync(self, page: str) -> bool:
        """Show the wizard (a paused one at its step, else a new one at step 1)
        when page is "wizard", else hide and pause it. Call after the other pages
        are hidden. False when the wizard was asked for but could not be shown
        (the caller then shows another page)."""
        wizard = self._live()
        show = page == self.PAGE
        if show and wizard is None:
            try:
                wizard = self.wizard = SetupWizard(self.content, self._make_adapter())
            except Exception:
                logger.exception("Could not open the setup wizard")
                self.sync("")  # navigation back
                return False
        try:
            if show:
                if self.nav_bar.winfo_manager():
                    self._nav_pack = {k: v for k, v in self.nav_bar.pack_info().items() if k != "in"}
                    self.nav_bar.pack_forget()
                wizard.frame.pack(fill="both", expand=True)
                wizard.resume()
            else:
                if wizard is not None and wizard.frame.winfo_manager():
                    wizard.frame.pack_forget()
                    wizard.pause()
                if not self.nav_bar.winfo_manager():
                    self.nav_bar.pack(**self._nav_pack, before=self.content)
            self._sync_button()
        except tk.TclError:
            # The main window is going away.
            pass
        return True

    def _sync_button(self) -> None:
        if self.button is None:
            return
        paused = self.paused
        self.button.configure(
            text=tr("wizard.continue_btn") if paused else tr("wizard.open_btn"),
            # Stands out while setup waits to be continued.
            style="Accent.TButton" if paused else "TButton",
        )
