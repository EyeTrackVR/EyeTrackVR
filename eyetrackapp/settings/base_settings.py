from datetime import datetime, timedelta
import logging
import os
import threading
import time
from typing import Iterable

import tkinter as tk
from tkinter import ttk

import ui_dialog
from threading import Event
from eye import EyeId
from config import (
    BACKUP_CONFIG_FILE_NAME,
    CONFIG_FILE_NAME,
    EyeTrackConfig,
    EyeTrackSettingsConfig,
)
from localization import tr
from utils.logging_utils import open_logs

logger = logging.getLogger(__name__)


# Section header (LabelFrame) title per settings-module class. Titles are
# otherwise auto-derived from the class name; this maps each to a translatable
# catalog key so the headers localize. Modules not listed here fall back to the
# class-name-derived title.
_SECTION_TITLE_KEYS = {
    "GeneralSettingsModule": "settings_base.section_general",
    "OneEuroSettingsModule": "settings_base.section_oneeuro",
    "OSCSettingsModule": "settings_base.section_osc",
    "AdvancedOSCSettingsModule": "settings_base.section_osc_advanced",
    "FoveationSettingsModule": "dfr.section",
    "TrackingAlgorithmModule": "settings_base.section_tracking_algo",
    "BlinkAlgoSettingsModule": "settings_base.section_blink",
    "AdvancedTrackingAlgoSettingsModule": "settings_base.section_algo_advanced",
    "VRCFTSettingsModule": "settings_base.section_vrcft",
}


class BaseSettingsWidget:
    def advanced_title(self) -> str:
        """Title of this widget's Advanced page."""
        return tr("settings_base.advanced_page_title")

    def __init__(self, widget_id: EyeId, main_config: EyeTrackConfig, settings_modules: Iterable):
        self.widget_id = widget_id
        self.main_config = main_config
        self.config = main_config.settings
        self.last_error_printout = datetime.now() - timedelta(seconds=20)
        self.error_printout_timeout = 2
        self.reset_button_key = f"RESET_SETTINGS{widget_id}"
        self.is_saving = False
        self.initialized_modules = self._initialize_modules(settings_modules=settings_modules, widget_id=widget_id)
        self.cancellation_event = Event()
        self.cancellation_event.set()
        self.frame = None
        self._settings_render_interval_s = 0.2
        self._last_settings_render_mono = 0.0
        self._pending_validated: dict | None = None
        self._config_save_after_id = None
        # The Advanced page: a full page of the main window, like the setup
        # wizard. The main window sets these before build(): where the page is
        # built, and how to open it and go back (eyetrackapp.AppUI.show_page).
        self.advanced_parent = None
        self.open_advanced = None
        self.close_advanced = None
        self.advanced_frame = None
        self._advanced_toggle_row = None
        self._advanced_toggle_btn = None
        # Section frame built for each module on the main page, by module id.
        self._module_sections: dict[int, ttk.LabelFrame] = {}
        self._saving_own = False
        register = getattr(main_config, "register_listener_callback", None)
        if callable(register):
            register(self._on_config_update)

    def _on_config_update(self, data: dict) -> None:
        """A setting changed somewhere else (an OSC command, another panel): show it in
        this page's widgets. Otherwise render_tick would see the widget disagree with
        the config and write the old value straight back."""
        if self._saving_own or self.frame is None:
            return

        def apply():
            if self._pending_validated:
                for field in data:
                    self._pending_validated.pop(field, None)
            for module in self.initialized_modules:
                module.apply_external_changes(data)

        if threading.current_thread() is threading.main_thread():
            apply()  # before the next render_tick can queue a save of the old value
            return
        try:
            self.frame.after(0, apply)
        except (tk.TclError, RuntimeError):
            pass  # window closed

    def started(self):
        return not self.cancellation_event.is_set()

    def start(self):
        if not self.cancellation_event.is_set():
            return
        self.cancellation_event.clear()

    def flush_pending_save(self) -> None:
        """Cancel debounce timer, merge pending edits with current UI, and save immediately.
        Call when leaving a settings tab so changes are not lost to throttling or after()."""
        if self._config_save_after_id is not None and self.frame is not None:
            try:
                self.frame.winfo_toplevel().after_cancel(self._config_save_after_id)
            except tk.TclError:
                pass
        self._config_save_after_id = None

        if self.frame is None:
            self._pending_validated = None
            return

        values = self._collect_values()
        validated_data: dict = {}
        errors = []
        for module in self.initialized_modules:
            module_validated_data = module.validate(values)
            if module_validated_data.changes:
                validated_data.update(module_validated_data.changes)
            if module_validated_data.errors:
                errors.append(module_validated_data.errors)

        merged = {**(self._pending_validated or {}), **validated_data}
        self._pending_validated = None

        if errors:
            self._handle_errors(errors)
        if merged:
            self.is_saving = True
            self._update_and_save_config(merged)

    def stop(self):
        if self.cancellation_event.is_set():
            return
        self.flush_pending_save()
        self.cancellation_event.set()

    def _update_and_save_config(self, validated_data: dict):
        self._saving_own = True
        try:
            self.main_config.update(validated_data, save=True)
        finally:
            self._saving_own = False
            self.is_saving = False

    def _cancel_debounced_settings_save(self):
        if self._config_save_after_id is not None and self.frame is not None:
            try:
                self.frame.winfo_toplevel().after_cancel(self._config_save_after_id)
            except tk.TclError:
                pass
        self._config_save_after_id = None
        self._pending_validated = None

    def _schedule_debounced_settings_save(self, validated_data: dict):
        merged = {**(self._pending_validated or {}), **validated_data}
        # render_tick reports an unsaved edit again on every tick (0.2 s), so
        # restarting the 450 ms timer for the same edit meant it never fired and
        # changes only applied on leaving the page.
        unchanged = self._config_save_after_id is not None and merged == self._pending_validated
        self._pending_validated = merged
        if self.frame is None or unchanged:
            return
        top = self.frame.winfo_toplevel()
        if self._config_save_after_id is not None:
            top.after_cancel(self._config_save_after_id)

        def _flush():
            self._config_save_after_id = None
            pending = self._pending_validated
            self._pending_validated = None
            if pending:
                self.is_saving = True
                self._update_and_save_config(pending)

        self._config_save_after_id = top.after(450, _flush)

    def _handle_errors(self, errors):
        now = datetime.now()
        elapsed_seconds = (datetime.now() - self.last_error_printout).seconds
        if elapsed_seconds > self.error_printout_timeout:
            self.last_error_printout = now
            # The log, not print(): the windowed build has no console.
            for module_errors in errors:
                for error in module_errors:
                    logger.warning("Setting not saved: %s", error["msg"])

    def _collect_values(self):
        values = {}
        for module in self.initialized_modules:
            values.update(module.get_values_map())
        return values

    def render_tick(self):
        now = time.monotonic()
        if now - self._last_settings_render_mono < self._settings_render_interval_s:
            return
        self._last_settings_render_mono = now

        values = self._collect_values()
        validated_data, errors = {}, []
        for module in self.initialized_modules:
            module_validated_data = module.validate(values)
            if module_validated_data.changes:
                validated_data.update(module_validated_data.changes)
            if module_validated_data.errors:
                errors.append(module_validated_data.errors)
        # Each module validates on its own: one invalid field (an empty port box) must
        # not hold back, or lose at exit, every other change on the page.
        if errors:
            self._handle_errors(errors)
        if validated_data:
            self._schedule_debounced_settings_save(validated_data)

    def _initialize_modules(self, settings_modules, widget_id):
        return [
            module(config=self.config, settings=self.main_config, widget_id=widget_id) for module in settings_modules
        ]

    def build(self, parent) -> ttk.Frame:
        self.frame = ttk.Frame(parent)
        self._build_module_sections()
        # Reset/Delete buttons live in the persistent bottom row (see eyetrackapp.AppUI).
        return self.frame

    def advanced_module_types(self) -> tuple:
        """Module classes returned here are hidden behind the Advanced toggle."""
        return ()

    def _build_module_sections(self):
        advanced_types = tuple(self.advanced_module_types())
        advanced_modules = []
        for module in self.initialized_modules:
            if advanced_types and isinstance(module, advanced_types):
                advanced_modules.append(module)
                continue
            self._build_module_section(module)
        if advanced_modules:
            self._build_advanced_section(advanced_modules)

    def _build_module_section(self, module, title=None):
        if title is None:
            title_key = _SECTION_TITLE_KEYS.get(module.__class__.__name__)
            title = tr(title_key) if title_key else module.__class__.__name__.replace("Module", "")
        section = ttk.LabelFrame(
            self.frame,
            text=title,
        )
        section.pack(fill="x", padx=8, pady=6, anchor="n")
        module.build(section)
        self._module_sections[id(module)] = section
        return section

    def _build_advanced_section(self, advanced_modules):
        """The button that opens the Advanced page, and the page itself. Built
        eagerly (not when first opened) so every tk var exists for validation and
        saving."""
        self._advanced_toggle_row = ttk.Frame(self.frame)
        self._advanced_toggle_row.pack(fill="x", padx=8, pady=(2, 0))
        self._advanced_toggle_btn = ttk.Button(
            self._advanced_toggle_row,
            text=tr("settings_base.show_advanced"),
            command=self._open_advanced,
        )
        self._advanced_toggle_btn.pack(side="left")

        # Without a page to go to (no main window), it is built but never shown.
        page = self.advanced_frame = ttk.Frame(self.advanced_parent or self.frame)
        # The settings themselves, behind the first-open notice (see
        # _build_advanced_notice). Everything is built either way, so the tk vars
        # exist for validation and saving whether or not it has been accepted.
        self._advanced_content = content = ttk.Frame(page)
        self._advanced_notice = self._build_advanced_notice(page)
        header = ttk.Frame(content)
        header.pack(fill="x", padx=8, pady=(4, 6))
        ttk.Button(header, text=f"‹ {tr('wizard.back_btn')}", command=self._close_advanced).pack(side="left")
        ttk.Label(header, text=self.advanced_title(), font=("Segoe UI", 12, "bold")).pack(side="left", padx=12)

        # One box per module: its own advanced options under its section title.
        advanced_set = set(id(m) for m in advanced_modules)
        for module in self.initialized_modules:
            if id(module) in advanced_set or not hasattr(module, "build_advanced"):
                continue
            module.build_advanced(self._advanced_box(content, module))
        for module in advanced_modules:
            module.build(self._advanced_box(content, module))

        diagnostics_row = ttk.Frame(content)
        diagnostics_row.pack(fill="x", padx=8, pady=(6, 4), anchor="w")
        ttk.Button(diagnostics_row, text=tr("settings_base.open_logs"), command=open_logs).pack(side="left")
        # Options a module wants at the bottom of the page, beside Open Logs.
        for module in self.initialized_modules:
            footer = getattr(module, "build_advanced_footer", None)
            if footer is not None:
                footer(diagnostics_row)
        self._sync_advanced_notice()

    def _build_advanced_notice(self, page):
        """The page shown instead of the settings until the user has accepted it
        once (gui_advanced_acknowledged). Go back is the main button."""
        notice = ttk.Frame(page)
        body = ttk.Frame(notice)
        body.pack(fill="x", padx=24, pady=(48, 0))
        ttk.Label(body, text=tr("settings_base.advanced_notice_title"), font=("Segoe UI", 14, "bold")).pack(anchor="w")
        ttk.Label(
            body,
            text=tr("settings_base.advanced_notice_body"),
            wraplength=520,
            justify="left",
        ).pack(anchor="w", pady=(12, 0))
        buttons = ttk.Frame(body)
        buttons.pack(anchor="w", pady=(24, 0))
        ttk.Button(
            buttons,
            text=tr("settings_base.advanced_notice_back"),
            command=self._close_advanced,
            style="Accent.TButton",
        ).pack(side="left")
        ttk.Button(buttons, text=tr("settings_base.advanced_notice_ack"), command=self._acknowledge_advanced).pack(
            side="left", padx=(8, 0)
        )
        return notice

    def _sync_advanced_notice(self):
        """Show the notice until it has been accepted, the settings after."""
        content = getattr(self, "_advanced_content", None)
        notice = getattr(self, "_advanced_notice", None)
        if content is None or notice is None:
            return
        if getattr(self.config, "gui_advanced_acknowledged", False):
            notice.pack_forget()
            content.pack(fill="both", expand=True)
        else:
            content.pack_forget()
            notice.pack(fill="both", expand=True)

    def _acknowledge_advanced(self):
        self.main_config.update({"gui_advanced_acknowledged": True}, save=True)
        self._sync_advanced_notice()

    def _advanced_box(self, page, module):
        title_key = _SECTION_TITLE_KEYS.get(module.__class__.__name__)
        title = tr(title_key) if title_key else module.__class__.__name__.replace("Module", "")
        box = ttk.LabelFrame(page, text=title)
        box.pack(fill="x", padx=8, pady=6, anchor="n")
        return box

    def _open_advanced(self):
        self._sync_advanced_notice()
        if self.open_advanced is not None:
            self.open_advanced()

    def _close_advanced(self):
        if self.close_advanced is not None:
            self.close_advanced()

    def delete_config(self):
        """Wipe the on-disk config (main + backup) and exit. Next launch will
        start from defaults. We exit rather than re-init the in-memory config
        because the running app holds references to the existing settings
        objects in every module, so a hot-swap would leave stale state
        scattered across the process."""
        parent = self.frame.winfo_toplevel() if self.frame is not None else None
        confirmed = ui_dialog.ask_yes_no(
            parent,
            tr("settings_base.delete_config_title"),
            tr("settings_base.delete_config_message"),
            destructive=True,
        )
        if not confirmed:
            return

        # Cancel any pending debounced save so we don't race a write against
        # the delete we're about to do.
        self._cancel_debounced_settings_save()
        self.is_saving = True

        removed = []
        for path in (CONFIG_FILE_NAME, BACKUP_CONFIG_FILE_NAME):
            try:
                if os.path.exists(path):
                    os.remove(path)
                    removed.append(path)
            except OSError as e:
                # The log, not print(): the windowed build has no console.
                logger.error("Could not delete %s: %s", path, e)
        logger.info("Deleted config file(s): %s", ", ".join(removed) if removed else "none found")

        # Hand off to the main window's shutdown sequence so camera threads,
        # OSC, etc. unwind cleanly. The root's WM_DELETE_WINDOW protocol is
        # bound to AppUI.shutdown() which stops eye threads, the OSC server,
        # and calls os._exit(0); sys.exit() would hang here because those
        # threads are non-daemon.
        if parent is not None:
            try:
                shutdown_cb = parent.protocol("WM_DELETE_WINDOW")
                if shutdown_cb:
                    parent.tk.call(shutdown_cb)
                    return
                parent.destroy()
            except tk.TclError:
                pass
        os._exit(0)

    def ask_reset_config(self):
        """The Reset button: a quick "are you sure", then reset_config()."""
        parent = self.frame.winfo_toplevel() if self.frame is not None else None
        if ui_dialog.ask_yes_no(
            parent,
            tr("settings_base.reset_confirm_title"),
            tr("settings_base.reset_confirm_message"),
            destructive=True,
        ):
            self.reset_config()

    def reset_config(self):
        default_values = {}
        base_settings = EyeTrackSettingsConfig()
        logger.info("Resetting config to defaults")
        for module in self.initialized_modules:
            for key in module.get_key_for_panel_defaults():
                default_val = getattr(base_settings, key)
                widget_key = getattr(module, key)
                default_values[key] = default_val
                if widget_key in module.tk_vars:
                    module.tk_vars[widget_key].set(default_val)
            # Vars that get_values_map derives other keys from (radio groups)
            # would otherwise write the old choice back on the next tick.
            reset_hook = getattr(module, "reset_to_defaults", None)
            if reset_hook is not None:
                reset_hook(base_settings)
        logger.info("Config reset, saving")
        self._cancel_debounced_settings_save()
        self.is_saving = True
        self._update_and_save_config(default_values)
