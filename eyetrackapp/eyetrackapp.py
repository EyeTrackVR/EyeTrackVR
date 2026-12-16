"""
------------------------------------------------------------------------------------------------------

                                               ,@@@@@@
                                            @@@@@@@@@@@            @@@
                                          @@@@@@@@@@@@      @@@@@@@@@@@
                                        @@@@@@@@@@@@@   @@@@@@@@@@@@@@
                                      @@@@@@@/         ,@@@@@@@@@@@@@
                                         /@@@@@@@@@@@@@@@  @@@@@@@@
                                    @@@@@@@@@@@@@@@@@@@@@@@@ @@@@@
                                @@@@@@@@                @@@@@
                              ,@@@                        @@@@&
                                             @@@@@@.       @@@@
                                   @@@     @@@@@@@@@/      @@@@@
                                   ,@@@.     @@@@@@((@     @@@@(
                                   //@@@        ,,  @@@@  @@@@@
                                   @@@(                @@@@@@@
                                   @@@  @          @@@@@@@@#
                                       @@@@@@@@@@@@@@@@@
                                      @@@@@@@@@@@@@(

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
------------------------------------------------------------------------------------------------------
"""

import sys

# A separate native webview event loop is needed alongside Tk. Handle it before
# camera/model initialization, including in the frozen desktop executable.
if __name__ == "__main__" and sys.argv[1:2] == ["--contribution-verification"]:
    from contributions.verification import run_helper

    try:
        run_helper(*sys.argv[2:])
    except Exception:
        raise SystemExit(1) from None
    raise SystemExit(0)

# Per-game DFR's SteamVR game monitor (ovr/dfr.py starts it; its own OpenVR session).
if __name__ == "__main__" and sys.argv[1:2] == ["--dfr-monitor"] and len(sys.argv) > 2:
    from ovr import dfr_monitor

    raise SystemExit(dfr_monitor.run(int(sys.argv[2])))

# Run by the uninstallers: remove EyeTrackVR's SteamVR driver registration and OpenXR layer.
if __name__ == "__main__" and sys.argv[1:2] == ["--unregister-integrations"]:
    from ovr import openxr_layer_registration, steamvr_driver_registration

    steamvr_driver_registration.sync_quietly(False)
    openxr_layer_registration.sync_quietly(False)
    from utils import login_autostart  # "Run in background" starts the app at sign-in

    login_autostart.set_enabled(False)
    raise SystemExit(0)

# "Check VR eye gaze" self-test (ovr/gaze_selftest.py): a text report, no GUI. The probe is its
# short-lived OpenVR child (openvr.init is per process; the app may hold a session already).
if __name__ == "__main__" and sys.argv[1:2] == ["--gaze-selftest"]:
    from ovr import gaze_selftest

    raise SystemExit(gaze_selftest.main())

if __name__ == "__main__" and sys.argv[1:2] == ["--gaze-selftest-probe"]:
    from ovr import gaze_selftest

    raise SystemExit(gaze_selftest.probe_main(sys.argv[2] if len(sys.argv) > 2 else None))

import logging
import os
import sys
import time
import webbrowser
import tkinter as tk
from tkinter import ttk
import sv_ttk
import ui_theme
import queue
import threading
from concurrent.futures import ThreadPoolExecutor, as_completed
from camera_widget import CameraWidget
from camera_enum import (
    discover_etvr_mdns_sources,
    discover_etvr_serial_cameras,
    format_uvc_named_source,
    invalidate_uvc_camera_cache,
    is_uvc_named_source,
    list_uvc_cameras,
    parse_uvc_named_source,
)
from config import EyeTrackConfig, http_source_url
from eye import EyeId
from frame_eye import FRAME_LEFT_SOURCE, FRAME_RIGHT_SOURCE, is_frame_capture_source, is_steam_frame
import psvr2_toolkit
from localization import init_localization, tr
import quest_link
from quest_link import discover_quest_sources
from settings.vrcft_module_settings import VRCFTSettingsWidget
from settings.general_settings_widget import SettingsWidget
from settings.algo_settings_widget import AlgoSettingsWidget
from osc.osc import OSCManager
from osc.osc_message import OSCMessage
import calibration_state
from utils.logging_utils import setup_logging
from utils.misc_utils import is_nt, is_macos, resource_path
from utils.tooltips import attach_tooltip
from utils import login_autostart, tray_icon
import background_mode


APP_VERSION = "EyeTrackApp 0.3.0"
setup_logging(APP_VERSION)
logger = logging.getLogger(__name__)
winmm = None

if is_nt:
    from ctypes import windll, c_int

    try:
        windll.shcore.SetProcessDpiAwareness(1)  # system DPI aware
    except Exception:
        try:
            windll.user32.SetProcessDPIAware()
        except Exception:
            logger.debug("Could not set DPI awareness", exc_info=True)

    try:
        winmm = windll.winmm
    except OSError:
        logger.warning("Failed to load winmm.dll")


# Random environment variable to speed up webcam opening on the MSMF backend.
# https://github.com/opencv/opencv/issues/17687
os.environ["OPENCV_VIDEOIO_MSMF_ENABLE_HW_TRANSFORMS"] = "0"
# FFmpeg prints "[mjpeg @ ...] error dc" for every truncated frame of a wireless
# stream, e.g. one cut off at exit; the capture code already handles bad frames.
# Quiet (AV_LOG_QUIET): OpenCV's log callback still prints some decoder errors at
# AV_LOG_FATAL. Set the variable yourself (e.g. 16) to see them again.
os.environ.setdefault("OPENCV_FFMPEG_LOGLEVEL", "-8")
WINDOW_NAME = "EyeTrackApp"

_pywinstyles_mod = None


def apply_theme_to_titlebar(win: tk.Misc) -> None:
    """Match the Windows 10/11 caption bar to sv-ttk dark or light (requires pywinstyles on Windows)."""
    global _pywinstyles_mod
    if not is_nt:
        return
    if _pywinstyles_mod is False:
        return
    if _pywinstyles_mod is None:
        try:
            import pywinstyles as _pws

            _pywinstyles_mod = _pws
        except ImportError:
            _pywinstyles_mod = False
            logger.warning("pywinstyles not installed; title bar theme skipped.")
            return

    is_dark = sv_ttk.get_theme() == "dark"
    version = sys.getwindowsversion()

    if version.major == 10 and version.build >= 22000:
        header = "#1c1c1c" if is_dark else "#fafafa"
        _pywinstyles_mod.change_header_color(win, header)
    elif version.major == 10:
        _pywinstyles_mod.apply_style(win, "dark" if is_dark else "normal")
        win.wm_attributes("-alpha", 0.99)
        win.wm_attributes("-alpha", 1)


def set_timer_resolution(enabled):
    if winmm is not None:
        if enabled:
            rc = c_int(winmm.timeBeginPeriod(1))
            if rc.value != 0:
                # TIMEERR_NOCANDO = 97
                logger.warning("Failed to set timer resolution: %s", rc.value)
        else:
            winmm.timeEndPeriod(1)


def main():
    # One copy per user: a second (opened by hand, or auto-launched by SteamVR
    # while one already runs) would fight the first over cameras and OSC ports.
    # Checked before the config is touched so the second copy writes nothing.
    from utils import relaunch, single_instance

    if relaunch.RELAUNCH_ARG in sys.argv[1:]:
        # Started by Clear settings: the old copy is still shutting down.
        acquired = relaunch.acquire_after_relaunch(single_instance.acquire)
    else:
        acquired = single_instance.acquire()
    if not acquired:
        logger.warning("EyeTrackVR is already running; this copy is exiting")
        if login_autostart.BACKGROUND_ARG in sys.argv[1:]:
            return  # a sign-in start with the app already running: nothing to tell anyone
        if tray_icon.signal_existing():
            return  # the running copy was in the tray: it opens its window instead
        try:
            import ui_dialog

            settings = EyeTrackConfig.load().settings
            init_localization(getattr(settings, "gui_language", "en"))
            notice = tk.Tk()
            notice.withdraw()
            sv_ttk.set_theme(ui_theme.set_light(bool(getattr(settings, "gui_light_mode", False))))
            notice.after(8000, notice.destroy)  # never linger if nobody is at the desktop
            ui_dialog.show_info(notice, "EyeTrackVR", tr("openvr.already_running"))
            try:
                notice.destroy()
            except tk.TclError:
                pass  # the 8 s timer already closed it
        except Exception:
            logger.debug("Could not show the already-running notice", exc_info=True)
        return

    if relaunch.CLEARED_ARG in sys.argv[1:]:
        # Started by Clear settings: blank settings (no cameras, setup not done),
        # even if the old copy could not delete a file, so the setup wizard opens.
        logger.info("Settings were cleared: starting on defaults with the setup wizard")
        config: EyeTrackConfig = EyeTrackConfig()
        config.save(write_backup=False)
    else:
        config = EyeTrackConfig.load()
        # A request of the last session, saved while it was under way: it would
        # recenter on the first frames of this one.
        config.settings.gui_recenter_eyes = False
        config.save()
        psvr2_toolkit.fix_saved_source(config)

    # Load the UI language before any widgets are built. tkinter fixes widget
    # text at creation time, so the language must be resolved up front; changing
    # it in Settings persists the choice and prompts a restart.
    init_localization(getattr(config.settings, "gui_language", "en"))

    # "Run in background" (background_mode.py): keep the sign-in entry pointing at this
    # copy (an update or a moved folder changes the path), and start minimized from it.
    if config.settings.gui_background_mode or login_autostart.is_enabled():
        login_autostart.set_enabled(bool(config.settings.gui_background_mode))
    start_hidden = background_mode.start_hidden(sys.argv[1:], config.settings)

    def _bug_report_details() -> str:
        """Non-identifying setup summary appended to bug reports (user can untick it)."""
        import platform
        from next_model import variant_from_settings

        s = config.settings
        trackers = [name for name in ("NEXT", "LEAP", "DADDY", "AHRAC", "RANSAC3D") if getattr(s, "gui_" + name, False)]
        return "\n".join(
            (
                f"App: {APP_VERSION}",
                f"OS: {platform.platform()} ({platform.machine()})",
                f"Python: {platform.python_version()}{' frozen' if getattr(sys, 'frozen', False) else ''}",
                f"Setup mode: {s.gui_setup_mode}",
                f"Tracker: {', '.join(trackers) or 'none'}",
                f"NEXT model: {variant_from_settings(s)}",
                f"GPU: {s.gui_use_gpu}",
                f"pyVRCFT: {s.gui_pyvrcft}",
            )
        )

    cancellation_event = threading.Event()
    # Ensure we always have a local reference, even if OpenVR autostart is disabled
    openvr_service = None

    # Wire up the OpenVR service so the app can register for SteamVR
    # auto-launch and shut down when SteamVR closes. We always register the
    # config listener (when OpenVR is importable and we're not on macOS) so
    # that toggling the option on at runtime works even if it started off.
    if not is_macos:
        try:
            from ovr.openvr_service import openvr_service as _openvr_service
        except Exception as e:
            logger.warning(f"OpenVR support unavailable: {e}")
            _openvr_service = None

        if _openvr_service is not None:
            openvr_service = _openvr_service
            openvr_service.autostart_enabled = bool(config.settings.gui_openvr_autostart)
            config.register_listener_callback(openvr_service.on_config_update)
            # Re-assert the SteamVR registration at startup; self-heals the case
            # where it was enabled while SteamVR was closed. Leaves SteamVR's
            # auto-launch flag alone if the user turned it off there.
            if config.settings.gui_openvr_autostart:
                openvr_service.ensure_registered()

    if is_steam_frame() and not config.settings.gui_osc_auto_on_frame:
        # VRChat runs on the PC the headset streams from, not on the headset, so
        # default the OSC address to "auto" once. An address the user typed is
        # kept, and so is 127.0.0.1 typed later (VRChat running on the headset).
        if str(config.settings.gui_osc_address).strip() in ("127.0.0.1", "localhost"):
            config.settings.gui_osc_address = "auto"
        config.settings.gui_osc_auto_on_frame = True
        config.save()

    osc_queue: queue.Queue[OSCMessage] = queue.Queue(maxsize=10)

    def _next_smartcal_selected() -> bool:
        """Smart Calib is the calibration for NEXT and only for NEXT.

        It is tied to the tracker, not to a setting: NEXT gaze is an end-to-end
        model output that the (warp + affine) fit polishes, while every other
        tracker calibrates pupil pixels through cal_osc's ellipse fit. Feeding
        either one the other's calibration produces nothing usable, so there is
        no opt-out here and no opt-in for the rest. gui_NEXT_BSB is the retired
        stereo-tracker flag, honored for configs that predate the migration."""
        return bool(config.settings.gui_NEXT) or bool(config.settings.gui_NEXT_BSB)

    eyes = [
        CameraWidget(EyeId.RIGHT, config, osc_queue),
        CameraWidget(EyeId.LEFT, config, osc_queue),
    ]

    settings = [
        SettingsWidget(EyeId.SETTINGS, config),
        AlgoSettingsWidget(EyeId.ALGOSETTINGS, config),
        VRCFTSettingsWidget(EyeId.VRCFTMODULESETTINGS, config, osc_queue),
    ]

    osc_manager = OSCManager(
        osc_message_in_queue=osc_queue,
        config=config,
    )
    config.register_listener_callback(osc_manager.update)
    if config.settings.gui_quest_link:
        quest_link.start(config)
    config.register_listener_callback(eyes[0].on_config_update, eye_id=eyes[0].eye_id)
    config.register_listener_callback(eyes[1].on_config_update, eye_id=eyes[1].eye_id)

    osc_manager.register_setting_listeners(
        "gui_osc_recenter_address",
        [
            eyes[0].osc_recenter_eyes,
            eyes[1].osc_recenter_eyes,
        ],
    )

    osc_recalibrate_pending = threading.Event()

    def _osc_recalibrate(osc_message: OSCMessage):
        """Route the in-VR recalibrate trigger the same way as the GUI's
        Start Calibration button: Smart Calib for NEXT, the overlay spiral for
        other trackers, classic on-screen sampling when overlay calibration is
        disabled. The old per-eye classic-only handler silently never completed
        for NEXT users."""
        if not isinstance(osc_message.data, bool) or not osc_message.data:
            return
        use_smartcal = _next_smartcal_selected()
        if config.settings.gui_use_overlay_cal:
            from next_smartcal import next_smartcal_overlay
            from overlay_calibration import overlay_ellipse_calibrate

            eps = [eye.ransac for eye in eyes if eye.started() and getattr(eye, "ransac", None) is not None]
            if not eps:
                return
            if use_smartcal:
                next_smartcal_overlay(eps, config.settings, config)
            else:
                config.settings.calib_mode = "classic"
                config.save()
                overlay_ellipse_calibrate(eps, config.settings, config)
            return
        if use_smartcal:
            logger.warning(
                "OSC recalibrate ignored: NEXT Smart Calib requires the SteamVR "
                "overlay. Enable 'Use SteamVR Overlay for Calibration' in "
                "General Settings, or switch to another tracker for the classic "
                "on-screen calibration."
            )
            return
        osc_recalibrate_pending.set()

    osc_manager.register_setting_listeners(
        "gui_osc_recalibrate_address",
        [_osc_recalibrate],
    )

    osc_manager.start()

    # Per-game DFR for SteamVR games (Windows only; start() is a no-op elsewhere).
    from ovr.dfr import dfr_controller

    dfr_controller.config = config
    dfr_controller.start()

    from data_collection import DataCollectionWindow

    class AppUI:
        def __init__(self):
            self.root = tk.Tk()
            if start_hidden:
                self.root.withdraw()  # before anything draws: no flash of the window at sign-in
            self.root.title(APP_VERSION)
            self._dpi_scale = 1.0
            if is_nt:
                try:
                    import tkinter.font as tkfont

                    dpi = windll.user32.GetDpiForSystem()
                    self._dpi_scale = dpi / 96.0
                    self.root.tk.call("tk", "scaling", dpi / 72.0)
                    logger.info(f"System DPI: {dpi}, scale: {self._dpi_scale:.2f}x")
                except Exception as e:
                    logger.warning(f"DPI scaling failed: {e}")
            try:
                if is_nt:
                    # default= also covers child Toplevels (else they get the Tk feather).
                    self.root.iconbitmap(default=resource_path("assets/images/logo.ico"))
                else:
                    # .ico iconbitmap raises TclError on Linux/macOS; use the
                    # PNG via iconphoto (default=True covers child Toplevels).
                    self._icon_photo = tk.PhotoImage(file=resource_path("assets/images/logo.png"))
                    self.root.iconphoto(True, self._icon_photo)
            except Exception:
                logger.debug("Could not set the window icon", exc_info=True)
            # Light or dark (Settings > Light mode), chosen once here: switching asks for a restart.
            sv_ttk.set_theme(ui_theme.set_light(bool(getattr(config.settings, "gui_light_mode", False))))
            if is_nt and self._dpi_scale > 1.05:
                try:
                    import tkinter.font as tkfont

                    # Only pixel sizes (negative) need scaling here: point sizes
                    # already follow tk scaling. The theme's fonts are pixel
                    # sized; a theme that scales them itself no longer has its
                    # body font at the stock -14, so leave those alone then.
                    try:
                        theme_scaled = tkfont.nametofont("SunValleyBodyFont", root=self.root).cget("size") != -14
                    except Exception:
                        theme_scaled = False
                    for name in tkfont.names(root=self.root):
                        if theme_scaled and name.startswith("SunValley"):
                            continue
                        try:
                            f = tkfont.nametofont(name, root=self.root)
                            size = f.cget("size")
                            if size < 0:
                                f.configure(size=round(size * self._dpi_scale))
                        except Exception:
                            logger.debug("Could not scale font %s", name, exc_info=True)
                except Exception as e:
                    logger.warning(f"Font scaling failed: {e}")
            # Entries, comboboxes and spinboxes made after the theme's first
            # <<ThemeChanged>> keep Tk's TkTextFont instead of the theme's body
            # font, so they did not match the labels beside them. Make
            # TkTextFont the body font.
            try:
                import tkinter.font as tkfont

                body = tkfont.nametofont("SunValleyBodyFont", root=self.root)
                tkfont.nametofont("TkTextFont", root=self.root).configure(
                    family=body.cget("family"), size=body.cget("size")
                )
            except Exception:
                logger.debug("Could not match the entry font to the theme", exc_info=True)
            # The language the window's text was built in (the setup wizard can
            # switch languages; the rest of the window follows on restart).
            self.ui_language = getattr(config.settings, "gui_language", "en") or "en"
            apply_theme_to_titlebar(self.root)
            self.focus_paused = False
            self.current_page = "tracking"
            initial_mode = getattr(config.settings, "gui_setup_mode", "etvr") or "etvr"
            on_frame = is_steam_frame()
            if initial_mode not in ("etvr", "bigscreen", "frame") or (initial_mode == "frame" and not on_frame):
                initial_mode = "etvr"
            # Running on a Steam Frame with nothing configured yet: use the
            # headset's own eye cameras without the user having to pick anything.
            if (
                on_frame
                and initial_mode == "etvr"
                and config.left_eye.capture_source in (None, "")
                and config.right_eye.capture_source in (None, "")
            ):
                initial_mode = "frame"
            self.mode_var = tk.StringVar(value=initial_mode)
            self._last_camera_tracking_key = None
            # Run in background (background_mode.py): cameras stay off while paused.
            self._tracking_paused = start_hidden
            self._tracking_gate = background_mode.TrackingGate()
            self._background_next = 0.0
            self._tray = None
            self._window_shown = not start_hidden
            self._on_first_show: list = []  # run once the window first shows (started hidden)
            self._grow_layout_key = None
            self._grow_checks_left = 0
            self._timer_high_res = False
            self._nav_teardown_seq = 0
            # Maps the friendly display label shown in the camera dropdown to
            # the actual capture_source string we store/resolve (e.g.
            # ``"OBS Virtual Camera"`` → ``"uvc:OBS Virtual Camera@\\?\..."``).
            # Populated by scan_sources; consulted by _normalize_camera_input.
            # The PSVR2 Toolkit's cameras are always in it on Windows: nothing to scan for.
            self._source_display_map: dict[str, str] = psvr2_toolkit.dropdown_sources()
            self._source_choices: list[str] = []  # the last scan's dropdown entries
            self._scan_generation = 0
            # The Quest app changing between tracking and streaming (quest_link.switch_offer):
            # the (Quest, mode) already asked about, and when to look next.
            self._quest_switch_seen = None
            self._quest_switch_next = 0.0

            nav = ttk.Frame(self.root)
            self._nav = nav
            # Left edge 24 px, the same as the tracking sidebar's and the bottom row's.
            self._nav_pack = {"fill": "x", "padx": 24, "pady": (12, 3)}
            nav.pack(**self._nav_pack)
            # Reserve the full width before packing the buttons from the left.
            tk.Frame(nav, height=1, bg=ui_theme.color("border")).pack(side="bottom", fill="x", pady=(10, 0))
            self._nav_buttons = {}
            # Each button's icon in both button styles' text colours, so the icon
            # follows the text when the button is highlighted.
            import ui_icons

            self._nav_icons = {}
            style = ttk.Style(self.root)
            style.configure("Section.TLabel", font=("Segoe UI", 10, "bold"))
            style.configure("TLabelframe.Label", font=("Segoe UI", 10, "bold"), foreground=ui_theme.color("accent"))
            style.configure("TLabelframe", padding=(6, 4, 6, 6))
            icon_px = round(16 * self._dpi_scale)
            for page_id, label, icon in (
                ("tracking", tr("nav.tracking"), "home"),
                ("settings", tr("nav.settings"), "settings"),
                ("algo", tr("nav.algo"), "config"),
                ("vrcft", tr("nav.vrcft"), "face"),
            ):
                images = {
                    s: ui_icons.photo(self.root, icon, icon_px, style.lookup(s, "foreground"), gap=icon_px // 3)
                    for s in ("TButton", "Accent.TButton")
                }
                self._nav_icons[page_id] = images
                btn = ttk.Button(
                    nav,
                    text=label,
                    image=images["TButton"],
                    compound="left",
                    command=lambda p=page_id: self.show_page(p),
                )
                btn.pack(side="left", padx=(0, 8))
                self._nav_buttons[page_id] = btn

            self.content = ttk.Frame(self.root)
            self.content.pack(fill="both", expand=True, padx=8, pady=(0, 8))

            from scroll_page import ScrollPage
            from tracking_actions import ButtonRow, RecenterButton

            # Each page scrolls once the window is too short for it.
            self.tracking_page = ScrollPage(self.content)
            self.tracking_tab = ttk.Frame(self.tracking_page.body)
            self.tracking_tab.pack(fill="both", expand=True)

            def scrolling(name, widget, build):
                # The page, and its Advanced page ("<name>_advanced"): a full page
                # in place of the others, without the navigation, like the setup
                # wizard. Its Back button returns to the page.
                page = ScrollPage(self.content)
                advanced = ScrollPage(self.content)
                widget.advanced_parent = advanced.body
                widget.open_advanced = lambda: self.show_page(f"{name}_advanced")
                widget.close_advanced = lambda: self.show_page(name)
                build(page.body).pack(fill="both", expand=True)
                if widget.advanced_frame is not None:
                    widget.advanced_frame.pack(fill="both", expand=True)
                    self._page_frames[f"{name}_advanced"] = advanced
                else:
                    advanced.destroy()
                return page

            # Settings pages are built the first time they open: building all
            # three up front cost ~0.4 s and two thirds of the startup widgets.
            self._page_builders = {
                "settings": lambda: scrolling("settings", settings[0], settings[0].build),
                "algo": lambda: scrolling(
                    "algo",
                    settings[1],
                    lambda body: settings[1].build(body, eye_widgets=eyes, dpi_scale=self._dpi_scale),
                ),
                "vrcft": lambda: scrolling("vrcft", settings[2], settings[2].build),
            }
            self._page_frames = {}

            # "Having Issues?" popup: floats over the current page, same pattern
            # as the Advanced Algo Settings popup.
            self._issues_popup_visible = False
            self._issues_popup = tk.Toplevel(self.root)
            self._issues_popup.title(tr("issues.title"))
            self._issues_popup.withdraw()
            self._issues_popup.resizable(False, False)
            self._issues_popup.protocol("WM_DELETE_WINDOW", self._on_issues_popup_close)
            # Themed on first show: a withdrawn Toplevel has no native frame yet.
            self._issues_popup_themed = False

            # show_page("data"): data collection in place of the pages, without the
            # navigation (like the setup wizard). Its Close button returns to Tracking.
            self._data_collection = DataCollectionWindow(
                self.content, eyes, on_close=lambda: self.show_page("tracking")
            )

            _issues_hdr_font = ("Segoe UI", 12, "bold")
            _hdr_bg = self._issues_popup.cget("background")
            _issues_content = ttk.Frame(self._issues_popup, padding=16)
            _issues_content.pack(fill="both", expand=True)
            issues_wrap = 400

            tk.Label(
                _issues_content,
                text=tr("issues.header_issues"),
                font=_issues_hdr_font,
                bg=_hdr_bg,
                fg=ui_theme.color("fg"),
            ).pack(anchor="w", pady=(0, 6))
            ttk.Label(
                _issues_content,
                text=tr("issues.body_issues"),
                wraplength=issues_wrap,
                justify="left",
            ).pack(anchor="w", pady=(0, 16))
            tk.Label(
                _issues_content,
                text=tr("issues.header_improve"),
                font=_issues_hdr_font,
                bg=_hdr_bg,
                fg=ui_theme.color("fg"),
            ).pack(anchor="w", pady=(0, 6))
            ttk.Label(
                _issues_content,
                text=tr("issues.body_improve"),
                wraplength=issues_wrap,
                justify="left",
            ).pack(anchor="w", pady=(0, 16))
            issues_btn_row = ttk.Frame(_issues_content)
            issues_btn_row.pack(anchor="w", pady=(0, 8))

            def _launch_data_collection():
                self._on_issues_popup_close()
                self._open_data_collection()

            def _open_discord():
                webbrowser.open("https://discord.gg/kkXYbVykZX")

            ttk.Button(
                issues_btn_row,
                text=tr("issues.data_collection_btn"),
                command=_launch_data_collection,
                style="Accent.TButton",
            ).pack(side="left", padx=(0, 8))
            ttk.Button(issues_btn_row, text=tr("issues.discord_btn"), command=_open_discord).pack(side="left")

            # Bug reports: written description plus logs, encrypted to the
            # developers and kept apart from dataset contributions.
            tk.Label(
                _issues_content,
                text=tr("issues.header_bug"),
                font=_issues_hdr_font,
                bg=_hdr_bg,
                fg=ui_theme.color("fg"),
            ).pack(anchor="w", pady=(16, 6))
            ttk.Label(
                _issues_content,
                text=tr("issues.body_bug"),
                wraplength=issues_wrap,
                justify="left",
            ).pack(anchor="w", pady=(0, 10))

            def _launch_bug_report():
                self._on_issues_popup_close()
                self.show_page("bug")

            ttk.Button(
                _issues_content,
                text=tr("issues.report_bug_btn"),
                command=_launch_bug_report,
                style="Accent.TButton",
            ).pack(anchor="w", pady=(0, 8))
            self._bug_report = None

            _issues_close_row = ttk.Frame(self._issues_popup)
            _issues_close_row.pack(fill="x", padx=16, pady=(0, 16))
            ttk.Button(_issues_close_row, text=tr("issues.close_btn"), command=self._on_issues_popup_close).pack(
                side="right"
            )

            tracking_outer = ttk.Frame(self.tracking_tab)
            tracking_outer.pack(fill="both", expand=True)
            sidebar_width = round(270 * self._dpi_scale)
            tracking_sidebar = ttk.Frame(tracking_outer, width=sidebar_width)
            tracking_sidebar.pack_propagate(False)
            tracking_sidebar.pack(side="left", fill="y", padx=(0, 16))
            sidebar_inner = ttk.Frame(tracking_sidebar, padding=16)
            sidebar_inner.pack(fill="both", expand=True)
            tracking_main = ttk.Frame(tracking_outer)
            # Starts at the sidebar's padding, so the eye headings sit level with "Camera Settings".
            tracking_main.pack(side="left", fill="both", expand=True, pady=(16, 0))

            # The setup type (ETVR, Bigscreen Beyond, Steam Frame) is picked in the setup wizard.
            _tracking_controls_outer = ttk.Frame(sidebar_inner)
            _tracking_controls_outer.pack(fill="x", pady=(0, 24))
            ttk.Label(_tracking_controls_outer, text=tr("tracking.camera_settings"), style="Section.TLabel").pack(
                anchor="w", pady=(0, 4)
            )
            tracking_controls = ttk.Frame(_tracking_controls_outer)
            tracking_controls.pack(fill="x")
            left_initial = config.left_eye.capture_source
            right_initial = config.right_eye.capture_source
            self.left_camera_var = tk.StringVar(
                value="" if left_initial is None or left_initial == "" else str(left_initial)
            )
            self.right_camera_var = tk.StringVar(
                value="" if right_initial is None or right_initial == "" else str(right_initial)
            )
            self.left_camera_label = ttk.Label(tracking_controls, text=tr("tracking.left_eye_btn"))
            self.left_camera_label.pack(anchor="w", pady=(0, 2))
            # Combobox (not Entry) so Scan can populate a dropdown of detected
            # UVC cameras while still letting the user type a COM port / URL /
            # index by hand. Picked dropdown entries are written as
            # ``uvc:<name>@<address>`` strings, which the capture thread
            # re-resolves to a live cv2 index every loop.
            self.left_camera_entry = ttk.Combobox(
                tracking_controls, textvariable=self.left_camera_var, values=(), foreground=ui_theme.color("fg")
            )
            self.left_camera_entry.pack(fill="x", pady=(0, 8))
            attach_tooltip(
                self.left_camera_entry,
                tr("tracking.left_source_tip"),
            )
            self.right_camera_label = ttk.Label(tracking_controls, text=tr("tracking.right_eye_btn"))
            self.right_camera_entry = ttk.Combobox(
                tracking_controls, textvariable=self.right_camera_var, values=(), foreground=ui_theme.color("fg")
            )
            self.right_camera_label.pack(anchor="w", pady=(0, 2))
            self.right_camera_entry.pack(fill="x", pady=(0, 8))
            attach_tooltip(
                self.right_camera_entry,
                tr("tracking.right_source_tip"),
            )
            # Picking a value from the dropdown auto-connects (matches what
            # users expect after running Scan). Typed input intentionally does
            # NOT auto-connect; that's what the Connect button is for, and
            # firing on every keystroke would thrash the capture thread.
            # <<ComboboxSelected>> only fires on dropdown selection, not edits.
            for entry in (self.left_camera_entry, self.right_camera_entry):
                entry.configure(postcommand=self._refresh_source_choices)
            self.left_camera_entry.bind("<<ComboboxSelected>>", lambda _e: self.apply_camera_inputs())
            self.right_camera_entry.bind("<<ComboboxSelected>>", lambda _e: self.apply_camera_inputs())
            camera_button_row = ttk.Frame(tracking_controls)
            camera_button_row.pack(fill="x")
            scan_btn = ttk.Button(camera_button_row, text=tr("tracking.scan_btn"), width=8, command=self.scan_sources)
            scan_btn.pack(side="left", padx=(0, 8))
            attach_tooltip(
                scan_btn,
                tr("tracking.scan_btn_tip"),
            )
            connect_btn = ttk.Button(
                camera_button_row,
                text=tr("tracking.connect_btn"),
                command=self.apply_camera_inputs,
                style="Accent.TButton",
            )
            connect_btn.pack(side="left", fill="x", expand=True)
            attach_tooltip(
                connect_btn,
                tr("tracking.connect_btn_tip"),
            )
            setup_wizard_btn = ttk.Button(tracking_controls, text=tr("wizard.open_btn"), command=self.open_setup_wizard)
            setup_wizard_btn.pack(fill="x", pady=(8, 0))
            attach_tooltip(setup_wizard_btn, tr("wizard.open_btn_tip"))
            from setup_wizard import AppAdapter, WizardPage

            # show_page("wizard"): the setup wizard in place of the pages, without the navigation.
            self._wizard_page = WizardPage(self.content, nav, setup_wizard_btn, lambda: AppAdapter(self, config, eyes))

            # Global mode toggle: flips both eyes between Tracking and
            # Cropping at once. Per-eye buttons used to live inside each
            # camera widget; users always wanted them paired.
            mode_row = ttk.Frame(tracking_main)
            mode_row.pack(fill="x", pady=(0, 32))
            self._mode_row = mode_row
            mode_inner = ttk.Frame(mode_row)
            mode_inner.pack(anchor="center")
            self._global_tracking_btn = ttk.Button(
                mode_inner,
                text=tr("tracking.tracking_mode_btn"),
                command=self._on_global_tracking_mode,
            )
            self._global_tracking_btn.pack(side="left", padx=8)
            attach_tooltip(
                self._global_tracking_btn,
                tr("tracking.tracking_mode_btn_tip"),
            )
            self._global_roi_btn = ttk.Button(
                mode_inner,
                text=tr("tracking.cropping_mode_btn"),
                command=self._on_global_roi_mode,
            )
            self._global_roi_btn.pack(side="left", padx=8)
            attach_tooltip(
                self._global_roi_btn,
                tr("tracking.cropping_mode_btn_tip"),
            )

            # Eye selector shown below the mode buttons only while in crop mode.
            self._crop_active_eye = "left"
            self._crop_eye_row = ttk.Frame(mode_row)
            _crop_inner = ttk.Frame(self._crop_eye_row)
            _crop_inner.pack(anchor="center", pady=(12, 0))
            self._crop_left_btn = ttk.Button(
                _crop_inner,
                text=tr("tracking.left_eye_btn"),
                command=lambda: self._on_crop_eye_select("left"),
                style="Accent.TButton",
            )
            self._crop_left_btn.pack(side="left", padx=4)
            self._crop_right_btn = ttk.Button(
                _crop_inner,
                text=tr("tracking.right_eye_btn"),
                command=lambda: self._on_crop_eye_select("right"),
            )
            self._crop_right_btn.pack(side="left", padx=4)

            self._sync_global_mode_buttons()

            self.tracking_eyes_row = ttk.Frame(tracking_main)
            # anchor="center": keeps both eye panels as a unit in the middle of
            # tracking_main rather than stretching them edge-to-edge. The two
            # panels share one width (uniform columns), so the camera feeds sit
            # symmetrically and the buttons below centre on them, whatever each
            # eye's status line says.
            self.tracking_eyes_row.pack(anchor="center")
            self.tracking_eyes_row.columnconfigure((0, 1), uniform="eye")
            self.left_frame = eyes[1].build(
                self.tracking_eyes_row, show_camera_controls=False, dpi_scale=self._dpi_scale
            )
            self.right_frame = eyes[0].build(
                self.tracking_eyes_row, show_camera_controls=False, dpi_scale=self._dpi_scale
            )
            self._show_tracking_frames()
            for eye in eyes:
                eye.on_capture_source_rebound = self._on_capture_source_rebound

            # Global calibration / recenter row. Replaces the per-eye buttons
            # that used to live in each camera widget; left/right always need
            # to calibrate together, and two pairs of buttons made it ambiguous
            # which eye's state was being toggled.
            # fill="x" on the outer frame so the inner button group can center
            # within the full tracking_main width. Tight top padding keeps the
            # buttons close to the visualization above.
            self._tracking_actions = ttk.Frame(tracking_main)
            self._tracking_actions.pack(fill="x", pady=(24, 0))
            self._actions_row = actions_inner = ButtonRow(self._tracking_actions)
            actions_inner.pack(fill="x")
            self._calibration_btn_text = tk.StringVar(value=tr("tracking.start_calibration"))
            self._global_calibration_btn = ttk.Button(
                actions_inner,
                textvariable=self._calibration_btn_text,
                command=self._on_global_calibration_toggle,
                style="Accent.TButton",
            )
            actions_inner.show(self._global_calibration_btn)
            attach_tooltip(self._global_calibration_btn, tr("tracking.start_calibration_tip"))
            # For when the headset has moved since the calibration. The OSC recenter
            # address (camera_widget.osc_recenter_eyes) does the same from VR.
            self._recenter_btn = RecenterButton(actions_inner, eyes)
            actions_inner.show(self._recenter_btn)
            # Per-user NEXT expression refinement (next_refine_overlay): its own
            # guided run, kept across sessions. One button: Refine runs it, and
            # once there is a refinement it becomes Clear, which forgets it. Shown
            # with the NEXT tracker only (see _sync_next_refine_buttons).
            self._next_refine_btn = ttk.Button(
                actions_inner,
                text=tr("refine.button"),
                command=self._on_next_refine_toggle,
            )
            self._next_refine_tip = attach_tooltip(self._next_refine_btn, tr("refine.button_tip"))
            self._next_refine_state = (False, False)  # (shown, refined)
            bottom = ttk.Frame(self.root)
            bottom.pack(fill="x", padx=24, pady=(0, 16))
            # Help buttons; hidden on the Bug Report page, which is where they lead.
            self._help_actions_row = ttk.Frame(bottom)
            self._help_actions_row.pack(side="left")
            # The "Having Issues?" button is hidden; its popup (_toggle_issues_popup) is kept for now.
            ttk.Button(
                self._help_actions_row, text=tr("tracking.contribute_data_btn"), command=self._open_data_collection
            ).pack(side="left")
            ttk.Button(
                self._help_actions_row, text=tr("tracking.bug_report_btn"), command=lambda: self.show_page("bug")
            ).pack(side="left", padx=(8, 0))
            self.focus_label = ttk.Label(bottom, text=tr("tracking.interface_paused"))
            self.focus_label.pack(side="left", padx=12)
            self.focus_label.pack_forget()

            # Settings-only actions, shown only while a settings page is active.
            self._settings_actions_row = ttk.Frame(bottom)
            # Clear settings: asks first, then wipes the config and restarts (base_settings).
            ttk.Button(
                self._settings_actions_row,
                text=tr("tracking.delete_config_btn"),
                command=self._active_settings_delete_config,
            ).pack(side="right", padx=(8, 0))
            # Opens the page's Advanced page; shown to the left of Clear settings
            # on the pages that have one (show_page).
            self._advanced_btn = ttk.Button(
                self._settings_actions_row,
                text=tr("settings_base.show_advanced"),
                command=self._active_settings_show_advanced,
            )

            self.root.protocol("WM_DELETE_WINDOW", self.shutdown)
            self.root.bind("<Unmap>", self._on_root_unmap, add="+")
            self.root.bind("<Map>", self._on_root_map, add="+")
            config.register_listener_callback(self._on_background_config_update)
            config.register_listener_callback(self._on_vrcft_output_config_update)
            self._sync_vrcft_nav_visibility()
            self._mode_ui_ready = False
            self.on_mode_change()
            self._mode_ui_ready = True
            self.show_page("tracking")
            self._apply_initial_window_geometry()
            self._sync_background_mode()
            self._tick()

        def _vrcft_module_settings_enabled(self) -> bool:
            """The module settings only apply to the VRCFT UE (v2) output."""
            return bool(config.settings.gui_osc_vrcft_v2)

        def _sync_vrcft_nav_visibility(self) -> None:
            button = self._nav_buttons.get("vrcft")
            if button is None:
                return

            if self._vrcft_module_settings_enabled():
                if not button.winfo_manager():
                    # VRCFT is the final navigation item, so repacking it keeps
                    # the original tab order.
                    button.pack(side="left", padx=(0, 8))
            else:
                button.pack_forget()
                if self.current_page == "vrcft":
                    self.show_page("settings")

        def _on_vrcft_output_config_update(self, data: dict) -> None:
            if "gui_osc_vrcft_v2" not in data:
                return
            # Settings updates normally arrive on Tk's thread. Scheduling the
            # UI mutation also keeps this safe if a future caller updates the
            # output mode from a worker.
            try:
                self.root.after_idle(self._sync_vrcft_nav_visibility)
            except tk.TclError:
                pass

        def _active_settings_widget(self):
            """Return the settings widget that owns the currently visible page,
            or None if the current page is not a settings page."""
            return {
                "settings": settings[0],
                "algo": settings[1],
                "vrcft": settings[2],
            }.get(self.current_page.removesuffix("_advanced"))

        def _active_settings_delete_config(self):
            widget = self._active_settings_widget()
            if widget is not None:
                widget.delete_config()

        def _active_settings_show_advanced(self):
            widget = self._active_settings_widget()
            if widget is not None:
                widget.show_advanced()

        def _sync_nav_buttons(self):
            """Highlight the current page with Sun Valley accent (blue) vs default TButton."""
            for page_id, btn in self._nav_buttons.items():
                style = "Accent.TButton" if page_id == self.current_page else "TButton"
                btn.configure(style=style, image=self._nav_icons[page_id][style])

        def _apply_initial_window_geometry(self):
            # Allow for fixed-pixel padding and controls at lower DPI. The eye
            # panels reach full width only after the window is up, so the size
            # requested now is short of it; the floor avoids a visible jump.
            # Cropping mode, the ET debug images and some pages in longer
            # languages need more: _grow_to_fit widens the window for them.
            self.root.update_idletasks()
            s = self._dpi_scale
            min_w, min_h = round(720 * s), round(540 * s)
            w = max(self.root.winfo_reqwidth(), min_w)
            # ScrollPage asks for only a small height. Include the actual eye panels
            # so the calibration button is visible at intermediate DPI scales too.
            chrome = self.root.winfo_reqheight() - self.tracking_page.winfo_reqheight()
            content_height = chrome + self.tracking_tab.winfo_reqheight() + 12
            h = max(min_h, min(content_height, self.root.winfo_screenheight() - 80))
            self.root.geometry(f"{w}x{h}")

        def _maybe_grow_to_fit(self):
            key = (
                self._next_refine_state,
                *((eye.started(), eye.in_roi_mode, eye._last_roi_padded_size) for eye in eyes),
            )
            if key != self._grow_layout_key:
                self._grow_layout_key = key
                self._grow_checks_left = 10
            if self._grow_checks_left > 0:
                self._grow_checks_left -= 1
                self._grow_to_fit()

        def _grow_to_fit(self):
            """Widen the window when the page shown needs more room than it has:
            cropping mode and the ET debug images make the eye panels wider than
            the default width allows, and some pages are wider in longer
            languages. Never narrows it."""
            # A page asks for its content's width only when its own size changes,
            # so content that has since grown wider (eye panels filling in) asks now.
            for page in (self.tracking_page, *self._page_frames.values()):
                if page.winfo_ismapped():
                    page.sync_width()
            self.root.update_idletasks()
            need = min(self.root.winfo_reqwidth(), self.root.winfo_screenwidth())
            have = self.root.winfo_width()
            if have > 1 and need > have:
                self.root.geometry(f"{need}x{self.root.winfo_height()}")

        def set_openvr_autostart(self, value):
            # The settings page may not be built yet; it then reads config when it opens.
            for module in settings[0].initialized_modules:
                if hasattr(module, "gui_openvr_autostart"):
                    var = module.tk_vars.get(getattr(module, "gui_openvr_autostart"))
                    if var is not None:
                        var.set(bool(value))

        def _on_capture_source_rebound(self, eye_id, new_source):
            """A capture thread rebound its uvc:Name@Address source to a new
            address (camera replugged into another USB port). Point the source
            fields at it; otherwise apply_camera_inputs writes the old address
            back to config on the next page switch and the rebind never sticks."""
            new_source = str(new_source)
            new_name, _ = parse_uvc_named_source(new_source)
            left_old = self._normalize_camera_input(self.left_camera_var.get())
            right_old = self._normalize_camera_input(self.right_camera_var.get())
            old_key = self._camera_tracking_state_key(left_old, right_old)
            # One camera thread feeds both eyes when they share a source
            # (Bigscreen / same device), so both fields move together.
            if left_old is not None and left_old == right_old:
                targets = [(self.left_camera_var, left_old), (self.right_camera_var, right_old)]
            elif eye_id == EyeId.LEFT:
                targets = [(self.left_camera_var, left_old)]
            else:
                targets = [(self.right_camera_var, right_old)]
            for var, old in targets:
                # Leave a field the user has since pointed elsewhere alone.
                if not is_uvc_named_source(old) or parse_uvc_named_source(old)[0] != new_name:
                    continue
                label = var.get().strip()
                if label in self._source_display_map:
                    # Keep the friendly dropdown label; just re-target it.
                    self._source_display_map[label] = new_source
                else:
                    var.set(new_source)
                if var is self.left_camera_var:
                    config.left_eye.capture_source = new_source
                else:
                    config.right_eye.capture_source = new_source
            # Same layout, new address: don't let the next apply_camera_inputs
            # read this as a source change and restart both eyes.
            if self._last_camera_tracking_key == old_key:
                self._last_camera_tracking_key = self._camera_tracking_state_key(
                    self._normalize_camera_input(self.left_camera_var.get()),
                    self._normalize_camera_input(self.right_camera_var.get()),
                )

        def _normalize_camera_input(self, raw_value: str):
            value = (raw_value or "").strip()
            if value == "":
                return None
            # If the user picked (or typed) one of the friendly labels from
            # the scan dropdown, translate it back to the encoded
            # uvc:<name>@<address> capture-source string before any further
            # parsing; otherwise it'd fall through to the "looks like a URL?"
            # branch below and get http://-prefixed.
            mapped = self._source_display_map.get(value)
            if mapped is not None:
                value = mapped
            try:
                return int(value)
            except ValueError:
                lower_value = value.lower()
                if (
                    len(value) > 5
                    and "://" not in value
                    and not value.startswith(("COM", "/dev", "uvc:"))
                    and not lower_value.endswith((".mp4", ".avi", ".mkv", ".mov"))
                ):
                    return http_source_url(value)
                return value

        def on_mode_change(self):
            mode = self.mode_var.get()
            is_bigscreen = mode == "bigscreen"
            is_frame = mode == "frame"
            # Frame mode pins both sources to the headset's eye cameras; leaving
            # it clears them so the next mode starts from empty fields.
            sources_changed = False
            for var, frame_source in (
                (self.left_camera_var, FRAME_LEFT_SOURCE),
                (self.right_camera_var, FRAME_RIGHT_SOURCE),
            ):
                current = var.get().strip()
                # The PSVR2's picture holds both eyes: only Bigscreen mode splits it.
                leaving = is_frame_capture_source(current) or (
                    not is_bigscreen and psvr2_toolkit.is_psvr2_source(self._normalize_camera_input(current))
                )
                wanted = frame_source if is_frame else ("" if leaving else current)
                if current != wanted:
                    var.set(wanted)
                    sources_changed = True
            if is_frame:
                self.left_camera_entry.state(["disabled"])
                self.right_camera_entry.state(["disabled"])
                self.left_camera_label.configure(text=tr("tracking.frame_left_source"))
                self.right_camera_label.configure(text=tr("tracking.frame_right_source"))
            elif is_bigscreen:
                self.left_camera_entry.state(["!disabled"])
                self.right_camera_entry.state(["disabled"])
                self.left_camera_label.configure(text=tr("tracking.source_uvc_index"))
                self.right_camera_label.configure(text=tr("tracking.right_same_source"))
            else:
                self.left_camera_entry.state(["!disabled"])
                self.right_camera_entry.state(["!disabled"])
                self.left_camera_label.configure(text=tr("tracking.left_eye_btn"))
                self.right_camera_label.configure(text=tr("tracking.right_eye_btn"))
            # Persist so the next launch reopens in the same mode rather than
            # falling back to ETVR (which then reuses the BSB-era right_eye
            # source, the same camera as the left).
            if getattr(config.settings, "gui_setup_mode", None) != mode:
                config.settings.gui_setup_mode = mode
                config.save()

            # Auto-pick the matching model variant for the setup mode, unless the
            # user has manually chosen one (then we leave their choice alone).
            # Routed through config.update so the settings combobox stays in sync.
            if not getattr(config.settings, "gui_model_variant_user_set", False):
                default_variant = "BSB" if is_bigscreen else "ETVR"
                if getattr(config.settings, "gui_model_variant", None) != default_variant:
                    config.update({"gui_model_variant": default_variant}, save=True)

            # Switching into or out of Frame mode rewrote the sources: connect
            # right away, like picking a source from the dropdown. At startup the
            # tracking page applies them once the window is up.
            if sources_changed and self._mode_ui_ready:
                self.apply_camera_inputs()

        def _refresh_source_choices(self):
            """Fill both camera dropdowns, also each time one opens: the PSVR2's
            cameras are only offered in PSVR2 mode."""
            values = ["", *psvr2_toolkit.dropdown_labels(config.settings), *self._source_choices]
            for entry in (self.left_camera_entry, self.right_camera_entry):
                entry.configure(values=values)

        def scan_sources(self, on_update=None):
            """on_update(source_map, done), if given, runs on the Tk thread after each partial result."""
            # A scan is a request for the devices plugged in now, not the cached list.
            invalidate_uvc_camera_cache(force=True)
            self._scan_generation += 1
            generation = self._scan_generation
            finished = [False]

            def _scan():
                # Results dict: None means that source is still in-flight.
                results: dict[str, list | None] = {
                    "uvc": None,
                    "mdns": None,
                    "serial": None,
                }

                def _apply_partial():
                    if finished[0]:
                        return
                    pending = [k for k, v in results.items() if v is None]
                    if generation != self._scan_generation:
                        if not pending:
                            finished[0] = True
                            if on_update is not None:
                                on_update(dict(self._source_display_map), True)
                        return
                    uvc_cams = results["uvc"] or []
                    mdns_values = results["mdns"] or []
                    serial_pairs = results["serial"] or []

                    name_totals: dict[str, int] = {}
                    for c in uvc_cams:
                        name_totals[c["name"]] = name_totals.get(c["name"], 0) + 1
                    seen: dict[str, int] = {}
                    source_map: dict[str, str] = {}
                    uvc_display_values: list[str] = []
                    for c in uvc_cams:
                        n = c["name"]
                        seen[n] = seen.get(n, 0) + 1
                        label = n if name_totals[n] == 1 else f"{n} ({seen[n]})"
                        source_map[label] = format_uvc_named_source(n, c["address"])
                        uvc_display_values.append(label)

                    # When UVC scan is still in flight, preserve the previous UVC
                    # entries. Without this, mDNS/serial returning first empties
                    # source_map of UVC entries, and any navigation that triggers
                    # apply_camera_inputs will see _source_display_map without the
                    # friendly labels, causing _normalize_camera_input to treat
                    # "Camera (1)" as a URL and corrupt the saved config.
                    if results["uvc"] is None:
                        for k, v in self._source_display_map.items():
                            if is_uvc_named_source(v) and k not in source_map:
                                source_map[k] = v
                                uvc_display_values.append(k)

                    for v in mdns_values:
                        source_map[v] = v

                    serial_display_values: list[str] = []
                    for lbl, device in serial_pairs:
                        display_label = lbl if lbl not in source_map else f"{lbl} [serial]"
                        source_map[display_label] = device
                        serial_display_values.append(display_label)

                    source_map.update(psvr2_toolkit.dropdown_sources())
                    # mDNS → serial → UVC ordering in the dropdown (network
                    # trackers are the primary source; UVC is fallback).
                    self._source_choices = mdns_values + serial_display_values + uvc_display_values
                    self._source_display_map = source_map
                    self._refresh_source_choices()
                    encoded_to_label = {v: k for k, v in source_map.items()}
                    for var in (self.left_camera_var, self.right_camera_var):
                        cur = var.get()
                        if cur in encoded_to_label:
                            var.set(encoded_to_label[cur])

                    if not pending:
                        finished[0] = True
                    if on_update is not None:
                        on_update(dict(source_map), not pending)

                with ThreadPoolExecutor(max_workers=3) as pool:
                    futures = {
                        pool.submit(list_uvc_cameras): "uvc",
                        pool.submit(lambda: discover_quest_sources() + discover_etvr_mdns_sources()): "mdns",
                        # Configured ports are skipped: on Linux/macOS a probe
                        # would share the live tracker port and steal its bytes.
                        pool.submit(
                            discover_etvr_serial_cameras,
                            skip_devices=(
                                config.left_eye.capture_source,
                                config.right_eye.capture_source,
                            ),
                        ): "serial",
                    }
                    for fut in as_completed(futures):
                        key = futures[fut]
                        try:
                            results[key] = fut.result()
                        except Exception:
                            results[key] = []
                        try:
                            self.root.after(0, _apply_partial)
                        except (tk.TclError, RuntimeError):
                            return

            threading.Thread(target=_scan, daemon=True).start()

        def open_setup_wizard(self):
            """Show the setup wizard page: a paused wizard at its step, else a new one (setup_wizard.WizardPage)."""
            self.show_page("wizard")

        def _camera_tracking_state_key(self, left_source, right_source):
            # Use explicit None checks: UVC index 0 is a valid source but is falsy in Python,
            # so `not left_source` would mis-classify it as "no source" and skip starting trackers.
            has_left = left_source is not None and left_source != ""
            has_right = right_source is not None and right_source != ""
            if not has_left and not has_right:
                return ("none",)
            if has_left and not has_right:
                return ("left", left_source)
            if has_right and not has_left:
                return ("right", right_source)
            return ("dual", left_source, right_source, left_source == right_source)

        def _sync_timer_resolution(self):
            active = any(e.started() for e in eyes)
            if active:
                if not self._timer_high_res:
                    set_timer_resolution(True)
                    self._timer_high_res = True
            else:
                if self._timer_high_res:
                    set_timer_resolution(False)
                    self._timer_high_res = False

        def apply_camera_inputs(self):
            if self._tracking_paused:
                return  # in the background with no game: _resume_tracking applies them
            saved_state = (
                config.left_eye.capture_source,
                config.right_eye.capture_source,
                config.settings.tracker_single_eye,
                config.eye_display_id,
            )
            left_source = self._normalize_camera_input(self.left_camera_var.get())
            if self.mode_var.get() == "bigscreen":
                right_source = left_source
                self.right_camera_var.set("" if left_source is None else str(left_source))
            else:
                right_source = self._normalize_camera_input(self.right_camera_var.get())
            config.left_eye.capture_source = left_source
            config.right_eye.capture_source = right_source

            new_key = self._camera_tracking_state_key(left_source, right_source)
            if new_key != self._last_camera_tracking_key:
                # Signal both, then one short shared wait: this runs on the Tk thread, and a
                # camera stuck in a network read would freeze the window for 5 s per eye.
                # A thread still alive is kept as stale and start() waits for it.
                for eye in (eyes[1], eyes[0]):
                    eye.request_stop()
                stop_deadline = time.monotonic() + 1.0
                for eye in (eyes[1], eyes[0]):
                    eye.stop(join_timeout=max(0.0, stop_deadline - time.monotonic()), warn_if_alive=False)
                self._last_camera_tracking_key = new_key

            # UVC index 0 is falsy but valid; check for explicit "set" rather than truthiness.
            has_left = left_source is not None and left_source != ""
            has_right = right_source is not None and right_source != ""

            if has_left and has_right:
                shared = left_source == right_source
                already_running = eyes[0].started() and eyes[1].started()
                if not already_running:
                    eyes[0].camera.set_extra_output_queues([])
                    eyes[0].camera.is_split = False
                    eyes[1].detach_shared_capture_event()
                    if shared:
                        eyes[0].camera.set_extra_output_queues([eyes[1].capture_queue])
                        eyes[0].camera.is_split = self.mode_var.get() == "bigscreen"
                        eyes[1].capture_event = eyes[0].capture_event
                        eyes[1].ransac.capture_event = eyes[0].capture_event
                        eyes[1].uses_shared_capture_event = True
                        eyes[1]._shared_capture_source = eyes[0].camera
                        eyes[0].start()
                        eyes[1].start(run_camera_thread=False)
                    else:
                        eyes[0].start()
                        eyes[1].start()
                config.settings.tracker_single_eye = 0
                config.eye_display_id = EyeId.BOTH
            elif has_left:
                if not eyes[1].started():
                    eyes[0].camera.set_extra_output_queues([])
                    eyes[1].detach_shared_capture_event()
                    eyes[0].stop()
                    eyes[1].start()
                config.settings.tracker_single_eye = 1
                config.eye_display_id = EyeId.LEFT
            elif has_right:
                if not eyes[0].started():
                    eyes[0].camera.set_extra_output_queues([])
                    eyes[1].detach_shared_capture_event()
                    eyes[1].stop()
                    eyes[0].start()
                config.settings.tracker_single_eye = 2
                config.eye_display_id = EyeId.RIGHT
            else:
                eyes[0].stop()
                eyes[1].stop()
                config.settings.tracker_single_eye = 0
                config.eye_display_id = EyeId.BOTH

            if saved_state != (
                config.left_eye.capture_source,
                config.right_eye.capture_source,
                config.settings.tracker_single_eye,
                config.eye_display_id,
            ):
                config.save()
            self._sync_timer_resolution()

        # ------------------------------------------------ run in background (background_mode.py)

        def _background_enabled(self) -> bool:
            return bool(getattr(config.settings, "gui_background_mode", False))

        def _window_visible(self) -> bool:
            try:
                return self.root.state() in ("normal", "zoomed")
            except tk.TclError:
                return False

        def _from_tray(self, action) -> None:
            """Tray icon callbacks come from its own thread: run them on Tk's."""
            try:
                self.root.after(0, action)
            except (tk.TclError, RuntimeError):
                pass  # the window is gone

        def show_window(self) -> None:
            if getattr(self, "_shutting_down", False):
                return
            try:
                self.root.deiconify()
                self.root.lift()
                self.root.focus_force()
            except tk.TclError:
                return
            self._background_tick(force=True)

        def _on_root_map(self, event) -> None:
            if event.widget is not self.root or self._window_shown:
                return
            # First show after starting hidden: what was put off until someone looks.
            self._window_shown = True
            apply_theme_to_titlebar(self.root)
            callbacks, self._on_first_show = self._on_first_show, []
            for callback in callbacks:
                self.root.after(500, callback)

        def _on_root_unmap(self, event) -> None:
            if event.widget is not self.root or self._tray is None:
                return
            # Minimized with the tray icon up: leave the taskbar, the icon brings it back.
            try:
                if self.root.state() == "iconic":
                    self.root.after_idle(self.root.withdraw)
            except tk.TclError:
                pass

        def _on_background_config_update(self, data: dict) -> None:
            if "gui_background_mode" not in data:
                return
            login_autostart.set_enabled(bool(data["gui_background_mode"]))
            try:
                self.root.after(0, self._sync_background_mode)
            except (tk.TclError, RuntimeError):
                pass

        def _sync_background_mode(self) -> None:
            """Put the tray icon up or take it down to match the setting."""
            enabled = self._background_enabled()
            dfr_controller.scene_wanted = enabled  # the SteamVR game monitor runs for it
            if enabled and self._tray is None and tray_icon.supported():
                tray = tray_icon.TrayIcon(
                    "EyeTrackVR",
                    resource_path("assets/images/logo.ico"),
                    on_open=lambda: self._from_tray(self.show_window),
                    on_quit=lambda: self._from_tray(self.shutdown),
                    labels={"open": tr("background.tray_open"), "quit": tr("background.tray_quit")},
                )
                if tray.start():
                    self._tray = tray
                else:
                    tray.stop()
                    logger.warning("Run in background: no tray icon, minimizing to the taskbar instead")
            elif not enabled and self._tray is not None:
                tray, self._tray = self._tray, None
                tray.stop()
            try:
                if self._tray is None and self.root.state() == "withdrawn":
                    self.root.iconify()  # nothing to bring it back from: keep it on the taskbar
            except tk.TclError:
                pass
            self._background_tick(force=True)

        def _pause_tracking(self) -> None:
            logger.info("Run in background: no VR game running, cameras off until one starts")
            self._tracking_paused = True
            for eye in (eyes[1], eyes[0]):
                eye.request_stop()
            stop_deadline = time.monotonic() + 1.0
            for eye in (eyes[1], eyes[0]):
                eye.stop(join_timeout=max(0.0, stop_deadline - time.monotonic()), warn_if_alive=False)
            self._last_camera_tracking_key = None  # the next apply starts them again
            self._sync_timer_resolution()

        def _resume_tracking(self, game: str) -> None:
            if game:
                logger.info("Run in background: %s is running, tracking", game)
            self._tracking_paused = False
            self.apply_camera_inputs()

        def _background_tick(self, force: bool = False) -> None:
            now = time.monotonic()
            if not force and now < self._background_next:
                return
            self._background_next = now + background_mode.CHECK_INTERVAL_S
            enabled = self._background_enabled()
            game = dfr_controller.running_game() if enabled else ""
            wanted = self._tracking_gate.update(enabled, self._window_visible(), game, now)
            if wanted and self._tracking_paused:
                self._resume_tracking(game)
            elif not wanted and not self._tracking_paused:
                self._pause_tracking()
            if self._tray is not None:
                if self._tracking_paused:
                    status = tr("background.waiting")
                elif game:
                    status = tr("background.tracking_game", name=game)
                else:
                    status = tr("background.tracking")
                self._tray.set_status(status, f"EyeTrackVR - {status}")

        def _page_frame(self, page_name: str):
            frame = self._page_frames.get(page_name)
            if frame is None:
                frame = self._page_frames[page_name] = self._page_builders[page_name]()
            return frame

        def show_page(self, page_name: str):
            """Switch tabs. Heavy work (camera thread joins, config apply) is deferred so the UI can redraw first."""
            if page_name == "vrcft" and not self._vrcft_module_settings_enabled():
                page_name = "settings"
            if page_name == "bug":
                self._build_bug_report()
            if page_name == "data" and not self._data_collection.build():
                page_name = "tracking"
            # "<page>_advanced": that settings page's Advanced page, built with it.
            base_page = page_name.removesuffix("_advanced")
            if base_page != page_name:
                self._page_frame(base_page)
                if page_name not in self._page_frames:
                    page_name = base_page
            self._nav_teardown_seq += 1
            seq = self._nav_teardown_seq
            self.current_page = page_name
            for frame in [self.tracking_page, *self._page_frames.values()]:
                frame.pack_forget()
            if self._data_collection.window is not None:
                self._data_collection.window.pack_forget()
            if self._bug_report is not None:
                self._bug_report.window.pack_forget()
            if not self._nav.winfo_manager():
                self._nav.pack(**self._nav_pack, before=self.content)
            # Shows or pauses the setup wizard; hides the navigation while it shows.
            if not self._wizard_page.sync(page_name):
                page_name = self.current_page = "tracking"

            if page_name == "bug":
                self._help_actions_row.pack_forget()
                if self._issues_popup_visible:
                    self._on_issues_popup_close()
            elif not self._help_actions_row.winfo_manager():
                bottom_row = self._help_actions_row.master
                first = bottom_row.pack_slaves()
                self._help_actions_row.pack(side="left", **({"before": first[0]} if first else {}))

            if base_page in ("settings", "algo", "vrcft"):
                self._page_frame(base_page)  # builds it, so its Advanced page is known
                if page_name == base_page and f"{base_page}_advanced" in self._page_frames:
                    self._advanced_btn.pack(side="right")
                else:
                    self._advanced_btn.pack_forget()
                self._settings_actions_row.pack(side="right")
            else:
                self._settings_actions_row.pack_forget()

            if page_name == "tracking":
                self.tracking_page.pack(fill="both", expand=True)
                self._sync_nav_buttons()
                self.root.update_idletasks()
                self.root.after(0, lambda s=seq: self._deferred_enter_tracking(s))
            elif page_name == "settings":
                self._page_frame("settings").pack(fill="both", expand=True)
                self._sync_nav_buttons()
                self.root.update_idletasks()
                self.root.after(0, lambda s=seq: self._deferred_enter_settings(s))
            elif page_name == "algo":
                self._page_frame("algo").pack(fill="both", expand=True)
                self._sync_nav_buttons()
                self.root.update_idletasks()
                self.root.after(0, lambda s=seq: self._deferred_enter_algo(s))
            elif page_name == "vrcft":
                self._page_frame("vrcft").pack(fill="both", expand=True)
                self._sync_nav_buttons()
                self.root.update_idletasks()
                self.root.after(0, lambda s=seq: self._deferred_enter_vrcft(s))
            elif page_name == "wizard":
                # Cameras run as on the Tracking page while the wizard checks them.
                self.root.update_idletasks()
                self.root.after(0, lambda s=seq: self._deferred_enter_tracking(s))
            elif page_name != base_page:
                # Like the setup wizard: no navigation, its own Back button is the way out.
                self._nav.pack_forget()
                self._page_frames[page_name].pack(fill="both", expand=True)
                self.root.update_idletasks()
                enter = {
                    "settings": self._deferred_enter_settings,
                    "algo": self._deferred_enter_algo,
                    "vrcft": self._deferred_enter_vrcft,
                }[base_page]
                self.root.after(0, lambda s=seq: enter(s))
            elif page_name == "data":
                # Like the setup wizard: no navigation, its own Close button is the way out.
                self._nav.pack_forget()
                self._data_collection.window.pack(fill="both", expand=True)
                # Cameras run as on the Tracking page so they can be recorded.
                self.root.update_idletasks()
                self.root.after(0, lambda s=seq: self._deferred_enter_tracking(s))
            elif page_name == "bug":
                # Like data collection: no navigation, its own Close button returns to Tracking.
                self._nav.pack_forget()
                self._bug_report.show()  # before packing, so it lays out at its final size
                self._bug_report.window.pack(fill="both", expand=True)
                self.root.update_idletasks()
                self.root.after(0, lambda s=seq: self._deferred_enter_tracking(s))
            # Some pages are wider than the default window in longer languages
            # (French Advanced Algorithms); widen for them once they have laid out.
            self.root.after(100, self._grow_to_fit)

        def _deferred_enter_tracking(self, seq: int) -> None:
            if seq != self._nav_teardown_seq:
                return
            settings[0].stop()
            settings[1].stop()
            settings[2].stop()
            self.apply_camera_inputs()
            self._sync_timer_resolution()

        def _deferred_enter_settings(self, seq: int) -> None:
            if seq != self._nav_teardown_seq:
                return
            # Keep eye trackers running while on a settings page so users can
            # see live effects of tweaks. Camera-config changes that require
            # a thread restart (capture_source, ROI, rotation, focal length)
            # are handled via on_config_update which soft-restarts only the
            # affected eye. Algo/filter toggles are read live by eye_processor
            # each iteration and apply without restart.
            self.apply_camera_inputs()
            settings[1].stop()
            settings[2].stop()
            settings[0].start()
            self._sync_timer_resolution()

        def _deferred_enter_algo(self, seq: int) -> None:
            if seq != self._nav_teardown_seq:
                return
            self.apply_camera_inputs()
            settings[0].stop()
            settings[2].stop()
            settings[1].start()
            self._sync_timer_resolution()

        def _deferred_enter_vrcft(self, seq: int) -> None:
            if seq != self._nav_teardown_seq:
                return
            self.apply_camera_inputs()
            settings[0].stop()
            settings[1].stop()
            settings[2].start()
            self._sync_timer_resolution()

        def _toggle_issues_popup(self):
            if self._issues_popup_visible:
                self._on_issues_popup_close()
            else:
                self._show_issues_popup()

        def _open_data_collection(self):
            if self.current_page != "data":
                self.show_page("data")

        def _build_bug_report(self):
            # Built on first use so startup never pays for it.
            if self._bug_report is None:
                from contributions.report_window import ReportWindow

                self._bug_report = ReportWindow(
                    self.content, details=_bug_report_details, on_hide=lambda: self.show_page("tracking")
                )

        def _show_issues_popup(self):
            popup = self._issues_popup
            popup.transient(self.root)
            popup.update_idletasks()
            mw = self.root.winfo_width()
            mh = self.root.winfo_height()
            mx = self.root.winfo_rootx()
            my = self.root.winfo_rooty()
            pw = popup.winfo_reqwidth()
            ph = popup.winfo_reqheight()
            x = mx + max(0, (mw - pw) // 2)
            y = my + max(0, (mh - ph) // 2)
            popup.geometry(f"+{x}+{y}")
            popup.deiconify()
            if not self._issues_popup_themed:
                self._issues_popup_themed = True
                from contributions.native import decorate

                decorate(popup)
            popup.lift()
            popup.focus_set()
            self._issues_popup_visible = True

        def _on_issues_popup_close(self):
            self._issues_popup_visible = False
            try:
                self._issues_popup.withdraw()
            except tk.TclError:
                pass

        def _any_eye_calibrating(self):
            for eye in eyes:
                rs = getattr(eye, "ransac", None)
                if rs is not None and rs.calibration_start_time is not None:
                    return True
            return False

        def _on_global_calibration_toggle(self):
            # NEXT calibrates via the Smart Calib overlay dot sequence; the
            # ellipse spiral would collect nothing, because the NEXT path never
            # feeds cal_osc. Every other tracker gets the spiral.
            use_smartcal = _next_smartcal_selected()
            if self._overlay_run_is(calibration_state.OVERLAY_RUN_SMARTCAL):
                # The button reads Stop Calibration while a Smart Calib runs.
                calibration_state.request_overlay_stop()
                return
            if config.settings.gui_use_overlay_cal:
                if use_smartcal:
                    self._on_next_smartcal()
                else:
                    self._on_ellipse_calibration()
                return
            if use_smartcal:
                # No on-screen equivalent exists for the NEXT smart calibration,
                # and the classic sampler would never finish (cal_osc is never
                # fed by the NEXT path).
                logger.warning(
                    "NEXT Smart Calib requires the SteamVR overlay. Enable "
                    "'Use SteamVR Overlay for Calibration' in General Settings, "
                    "or switch to another tracker for the classic on-screen "
                    "calibration."
                )
                calibration_state.notify_user("status.next_needs_overlay")
                return
            # Classic on-screen calibration toggle: stop if running, start if not.
            if self._any_eye_calibrating():
                for eye in eyes:
                    rs = getattr(eye, "ransac", None)
                    if rs is not None:
                        rs.calibration_start_time = None
            else:
                for eye in eyes:
                    if eye.started():
                        eye.recalibrate_eyes()

        def _show_tracking_frames(self):
            self.left_frame.grid_forget()
            self.right_frame.grid_forget()
            self.left_frame.grid(row=0, column=0, sticky="nsew", padx=(0, 4))
            self.right_frame.grid(row=0, column=1, sticky="nsew", padx=(4, 0))

        def _show_crop_frames(self, eye_name: str):
            self.left_frame.grid_forget()
            self.right_frame.grid_forget()
            # One eye at a time: across both columns, centred.
            frame = self.left_frame if eye_name == "left" else self.right_frame
            frame.grid(row=0, column=0, columnspan=2, sticky="ns")

        def _on_crop_eye_select(self, eye_name: str):
            self._crop_active_eye = eye_name
            self._crop_left_btn.configure(style="Accent.TButton" if eye_name == "left" else "TButton")
            self._crop_right_btn.configure(style="Accent.TButton" if eye_name == "right" else "TButton")
            if eye_name == "left":
                eyes[0]._set_tracking_mode()
                eyes[1]._set_roi_mode()
            else:
                eyes[1]._set_tracking_mode()
                eyes[0]._set_roi_mode()
            self._show_crop_frames(eye_name)

        def _on_global_tracking_mode(self):
            for eye in eyes:
                eye._set_tracking_mode()
            self._show_tracking_frames()
            self._sync_global_mode_buttons()

        def _on_global_roi_mode(self):
            active = self._crop_active_eye
            if active == "left":
                eyes[0]._set_tracking_mode()
                eyes[1]._set_roi_mode()
            else:
                eyes[1]._set_tracking_mode()
                eyes[0]._set_roi_mode()
            self._show_crop_frames(active)
            self._sync_global_mode_buttons()

        def _sync_global_mode_buttons(self):
            in_roi = any(getattr(e, "in_roi_mode", False) for e in eyes)
            next_tracker = bool(config.settings.gui_NEXT) or bool(config.settings.gui_NEXT_BSB)

            # NEXT consumes the uncropped camera frame, in both the regular
            # ETVR setup and Bigscreen Beyond setup.  Cropping is therefore not
            # applicable.  Also leave crop mode if NEXT was selected while the
            # user was already editing an ROI, so no hidden state remains
            # active after the button disappears.
            if next_tracker and in_roi:
                for eye in eyes:
                    eye._set_tracking_mode()
                self._show_tracking_frames()
                in_roi = False

            # Runs every UI tick: only touch the widgets when an input changed.
            state = (in_roi, next_tracker, hasattr(self, "_tracking_actions"), hasattr(self, "_crop_eye_row"))
            if state == getattr(self, "_mode_buttons_state", None):
                return
            self._mode_buttons_state = state

            # NEXT has no cropping, so a lone Tracking Mode button would do
            # nothing: hide the whole mode row (both buttons and its padding).
            if next_tracker:
                self._mode_row.pack_forget()
            elif not self._mode_row.winfo_manager():
                # Restore it above the eye panels (first call runs before they exist).
                before = {"before": self.tracking_eyes_row} if hasattr(self, "tracking_eyes_row") else {}
                self._mode_row.pack(fill="x", pady=(0, 32), **before)

            if hasattr(self, "_tracking_actions"):
                if in_roi:
                    self._tracking_actions.pack_forget()
                else:
                    self._tracking_actions.pack(fill="x", pady=(24, 0))
            if hasattr(self, "_crop_eye_row"):
                if in_roi:
                    self._crop_eye_row.pack(fill="x")
                else:
                    self._crop_eye_row.pack_forget()
            self._global_roi_btn.configure(style="Accent.TButton" if in_roi else "TButton")
            self._global_tracking_btn.configure(style="TButton" if in_roi else "Accent.TButton")

        @staticmethod
        def _overlay_run_is(run) -> bool:
            """Whether ``run`` (calibration_state.OVERLAY_RUN_*) has the
            overlay. Its button then stops it."""
            return calibration_state.var.overlay_run == run

        def _on_ellipse_calibration(self):
            from overlay_calibration import overlay_ellipse_calibrate

            eps = [eye.ransac for eye in eyes if eye.started() and getattr(eye, "ransac", None) is not None]
            if not eps:
                calibration_state.notify_user("status.no_camera")
                return
            config.settings.calib_mode = "classic"
            config.save()
            overlay_ellipse_calibrate(eps, config.settings, config, notify=True)

        def _on_next_smartcal(self):
            from next_smartcal import next_smartcal_overlay

            eps = [eye.ransac for eye in eyes if eye.started() and getattr(eye, "ransac", None) is not None]
            if not eps:
                calibration_state.notify_user("status.no_camera")
                return
            next_smartcal_overlay(eps, config.settings, config, notify=True)

        def _on_next_refine(self):
            from next_refine_overlay import next_expression_refine_overlay

            if not any(e.started() for e in eyes):
                calibration_state.notify_user("status.no_camera")
                return
            next_expression_refine_overlay(config.settings, config, notify=True)

        def _on_next_refine_clear(self):
            from next_refine_overlay import reset_next_expression_refinement

            reset_next_expression_refinement(config)

        @staticmethod
        def _next_refined() -> bool:
            return getattr(config.settings, "next_refine_expression", None) is not None

        def _on_next_refine_toggle(self):
            if self._next_refined():
                self._on_next_refine_clear()
            else:
                self._on_next_refine()
            self._sync_next_refine_buttons()

        def _sync_next_refine_buttons(self):
            shown = _next_smartcal_selected() and any(e.started() for e in eyes)
            state = (shown, self._next_refined())
            if state == self._next_refine_state:
                return
            self._next_refine_state = state
            refined = state[1]
            self._next_refine_btn.configure(text=tr("refine.clear_button" if refined else "refine.button"))
            self._next_refine_tip.update_text(tr("refine.clear_button_tip" if refined else "refine.button_tip"))
            self._actions_row.show(self._next_refine_btn, shown)

        def _sync_global_calibration_button(self):
            calibrating = self._any_eye_calibrating() or self._overlay_run_is(calibration_state.OVERLAY_RUN_SMARTCAL)
            text = tr("tracking.stop_calibration") if calibrating else tr("tracking.start_calibration")
            if self._calibration_btn_text.get() != text:
                self._calibration_btn_text.set(text)
                self.root.after_idle(self._actions_row.fit)  # Start and Stop differ in width

        def _tick(self):
            # The tick drives SteamVR quit detection as well as rendering, so
            # an exception in one frame must never end the after() chain.
            interval = 33
            try:
                interval = self._tick_body()
            except Exception:
                logger.exception("UI tick failed; continuing")
            if interval is not None:
                self.root.after(interval, self._tick)

        def _check_quest_switch(self):
            """Ask once when the Quest app starts tracking for this PC, or goes back to
            sending its cameras: one Yes changes both eyes' capture sources to match."""
            now = time.monotonic()
            if now < self._quest_switch_next:
                return
            self._quest_switch_next = now + 1.0
            offer = quest_link.current_switch_offer()
            if offer is None:
                self._quest_switch_seen = None
                return
            key = (offer.device.address, offer.device.mode)
            if key == self._quest_switch_seen or self.current_page != "tracking":
                return
            self._quest_switch_seen = key
            # Outside the tick: the dialog waits for its answer and the tick must keep running.
            self.root.after(0, lambda: self._offer_quest_switch(offer))

        def _offer_quest_switch(self, offer):
            import ui_dialog

            tracks = offer.device.mode == quest_link.MODE_TRACK
            message = tr(
                "camera.quest_switch_track" if tracks else "camera.quest_switch_stream", name=offer.device.name
            )
            if not ui_dialog.ask_yes_no(self.root, tr("camera.quest_switch_title"), message):
                return
            for var, source in ((self.left_camera_var, offer.left), (self.right_camera_var, offer.right)):
                var.set("" if source is None else str(source))
            self.apply_camera_inputs()

        def _tick_body(self):
            """One UI frame. Returns the delay to the next tick, or None after shutdown."""
            if osc_recalibrate_pending.is_set():
                osc_recalibrate_pending.clear()
                for eye in eyes:
                    if eye.started():
                        eye.recalibrate_eyes()
            if openvr_service is not None:
                try:
                    quit_requested = openvr_service.poll_quit_event()
                except Exception:
                    logger.exception("SteamVR poll failed")
                    quit_requested = False
                if quit_requested:
                    logger.info("SteamVR quit, shutting down EyeTrackApp")
                    self.shutdown()
                    return None

            self._background_tick()
            if not self._tracking_paused:
                self._check_quest_switch()
            try:
                has_focus = self.root.focus_displayof() is not None
            except KeyError:
                has_focus = True
            interval = 33
            if has_focus:
                if self.focus_paused:
                    self.focus_paused = False
                    self.focus_label.pack_forget()
                if self.current_page == "tracking":
                    self._recenter_btn.sync()
                    self._sync_global_mode_buttons()
                    for eye in eyes:
                        if eye.started():
                            eye.render_tick()
                    self._sync_global_calibration_button()
                    self._sync_next_refine_buttons()
                    self._maybe_grow_to_fit()
            else:
                if not self.focus_paused:
                    self.focus_paused = True
                    self.focus_label.pack(side="left", padx=12)
                interval = 100

            # Run settings validation + debounce-save regardless of focus so
            # changes made while the SteamVR overlay has focus still apply
            # within ~650 ms without requiring a page switch.
            for setting in settings:
                if setting.started():
                    setting.render_tick()

            return interval

        def shutdown(self):
            if getattr(self, "_shutting_down", False):
                return
            self._shutting_down = True
            logger.info("Exiting EyeTrackApp")
            # Whatever fails below, the process must exit: a half-stopped app
            # left running after SteamVR quits would hold cameras and ports.
            # A watchdog ends a shutdown that hangs in native code.
            threading.Timer(8.0, lambda: os._exit(0)).start()
            if self._tray is not None:
                try:
                    self._tray.stop()  # else a dead icon stays in the tray until hovered
                except Exception:
                    logger.debug("Removing the tray icon failed", exc_info=True)
            # The window goes away at once; the rest happens behind it.
            try:
                self.root.withdraw()
                self.root.update_idletasks()
            except Exception:
                logger.debug("Hiding the window failed", exc_info=True)
            # os._exit below would leave a preview or calibration overlay in the
            # headset, holding its exe open. First, so a teardown that hangs until
            # the watchdog can't skip it; bounded, so a hung overlay is killed.
            try:
                from overlay_calibration import stop_gaze_preview
                from utils.overlay_launch import stop_live_overlays

                stop_gaze_preview()
                calibration_state.request_overlay_stop()
                stop_live_overlays(timeout=1.0)
            except Exception:
                logger.warning("Stopping the overlay failed", exc_info=True)
            try:
                # Keep settings edited within the debounce window.
                for setting in settings:
                    try:
                        setting.flush_pending_save()
                    except Exception:
                        logger.exception("Could not save pending settings on exit")
                eye_save_pending = False
                for eye in eyes:
                    after_id = eye._config_save_after_id
                    if after_id is None:
                        continue
                    eye._config_save_after_id = None
                    eye_save_pending = True
                    try:
                        self.root.after_cancel(after_id)
                    except tk.TclError:
                        pass
                if eye_save_pending:
                    try:
                        config.save()
                    except Exception:
                        logger.exception("Could not save pending camera settings on exit")
                # Signal every eye before joining any of them.  A dead HTTP camera
                # can leave FFmpeg inside its native open timeout, and the old
                # sequential five-second joins made Tk look hung (up to ten seconds
                # for two eyes).  Normal camera restarts still use stop()'s longer
                # orderly wait; final process shutdown gets one small shared budget.
                for eye in eyes:
                    eye.request_stop()
                shutdown_deadline = time.monotonic() + 0.5
                cancellation_event.set()
                # While the eye threads wind down, not after them.
                dfr_controller.stop()  # turns DFR off in a running game
                osc_manager.shutdown()
                for eye in eyes:
                    eye.stop(
                        join_timeout=max(0.0, shutdown_deadline - time.monotonic()),
                        warn_if_alive=False,
                    )
                if getattr(self, "_timer_high_res", False):
                    set_timer_resolution(False)
            except Exception:
                logger.exception("Error during shutdown")
            finally:
                try:
                    if openvr_service is not None:
                        openvr_service._shutdown()
                except Exception:
                    logger.warning("OpenVR shutdown failed", exc_info=True)
                try:
                    self.root.destroy()
                except Exception:
                    logger.debug("Destroying the root window failed", exc_info=True)
                logging.shutdown()
                os._exit(0)

    app = AppUI()
    if (not is_macos) and (openvr_service is not None):
        openvr_service.window = app
    import update_dialog

    update_dialog.install(app.root, config, APP_VERSION, app.shutdown, apply_theme_to_titlebar)

    # Once the window is up, and not on top of the first-run setup wizard.
    def _startup_update_check():
        if not config.settings.gui_setup_wizard_done:
            return
        if app._window_shown:
            update_dialog.check_at_startup()
        else:  # started in the background: ask once the user opens the window
            app._on_first_show.append(update_dialog.check_at_startup)

    app.root.after(2000, _startup_update_check)
    # Buttons of the SteamVR dashboard panel do what the main window's buttons do.
    dfr_controller.run_on_ui = lambda action: app.root.after(0, action)

    def _notify_user(key):
        # Called from calibration worker threads too: Tk only on its own thread.
        def show():
            if not getattr(app, "_shutting_down", False):
                import ui_dialog

                ui_dialog.show_warning(app.root, "EyeTrackVR", tr(key))

        try:
            app.root.after(0, show)
        except (tk.TclError, RuntimeError):
            pass  # the window is gone

    calibration_state.set_user_notifier(_notify_user)
    dfr_controller.actions.update(
        recalibrate=app._on_global_calibration_toggle,
        recenter=app._recenter_btn.press,
        refine=app._on_next_refine_toggle,
    )
    # The panel's refine button follows the window's: there with a running NEXT
    # tracker, and worded Clear once a refinement is stored.
    dfr_controller.refine_state = lambda: (
        _next_smartcal_selected() and any(eye.started() for eye in eyes),
        app._next_refined(),
    )
    # Populate the UVC dropdowns at launch so the user sees the current
    # cameras without having to click "Scan". after(0) defers it until the
    # event loop is running; scan_sources itself does the enumeration on a
    # background thread.
    app.root.after(0, app.scan_sources)
    # Before the first page applies the source fields (that writes them to config).
    from setup_wizard import run_first_run_check

    run_first_run_check(app.root, config, app.open_setup_wizard)
    app.root.mainloop()


if __name__ == "__main__":
    main()
