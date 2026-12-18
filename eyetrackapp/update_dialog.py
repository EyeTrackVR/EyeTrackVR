# The "a new version is available" window, and the checks that open it

import logging
import threading
import tkinter as tk
import webbrowser
from tkinter import ttk

import ui_dialog

from localization import tr
from utils import markdown_text, updater

logger = logging.getLogger(__name__)

NOTES_MAX_CHARS = 20000
# The notes' size in characters and lines of text; longer notes scroll
NOTES_WIDTH = 72
NOTES_ROWS = (2, 22)
MODAL_RETRY_MS = 1000
# The window is shown this long after its notes are sized, or after it opens if they never are
REVEAL_MS = (40, 500)

# Set by install(): what check_now() needs from the running app
_app: dict = {}
# The UpdateWindow on screen, and whether a check the user asked for is under way
_state: dict = {"window": None, "manual": False}


def install(root, config, version: str, quit_app, style_window=None) -> None:
    # Remember the running app, for the startup check and General settings' button. quit_app closes the app
    _app.update(root=root, config=config, version=version, quit_app=quit_app, style_window=style_window)


def check_at_startup() -> None:
    if _app and getattr(_app["config"].settings, "gui_update_check", True):
        _check(manual=False)


def check_now() -> None:
    # The user asked: also say so when there is nothing new, or it failed
    if _app:
        _check(manual=True)


def _modal_open(root) -> bool:
    # A dialog that takes all of the app's input is up
    try:
        return bool(root.tk.call("grab", "current", root._w))
    except Exception:
        return False


def _show_update(update) -> None:
    current = _state["window"]
    if current is not None and current.window is not None:
        current.to_front()  # one window, however many checks find the update
        return
    root = _app["root"]
    if _modal_open(root):
        # Under a dialog's grab this window would be dead, and it could cover the dialog that holds it
        try:
            root.after(MODAL_RETRY_MS, lambda: _show_update(update))
        except (tk.TclError, RuntimeError):
            pass
        return
    window = UpdateWindow(root, update, _app["config"], _app["quit_app"], _app["style_window"])
    _state["window"] = window
    window.show()


def _check(manual: bool) -> None:
    root, settings, version = _app["root"], _app["config"].settings, _app["version"]
    if manual:
        current = _state["window"]
        if current is not None and current.window is not None:
            current.to_front()
            return
        if _state["manual"]:
            return  # pressed again before the answer came
        _state["manual"] = True
    prereleases = bool(getattr(settings, "gui_update_beta", False))
    # A manual check shows a version the user chose to skip again
    skipped = "" if manual else str(getattr(settings, "gui_update_skip_version", "") or "")

    def work():
        update, failed = None, False
        try:
            update = updater.check(version, prereleases, skipped)
        except Exception:
            failed = True
            logger.info("Could not check for updates.", exc_info=True)

        def show():
            if manual:
                _state["manual"] = False
            if update is not None:
                logger.info("Update available: %s (installed: %s)", update.version, version)
                _show_update(update)
            elif manual and failed:
                ui_dialog.show_warning(root, tr("update.title"), tr("update.check_failed"))
            elif manual:
                ui_dialog.show_info(root, tr("update.title"), tr("update.up_to_date", version=version))
            else:
                logger.info("No newer release than %s.", version)

        try:
            root.after(0, show)
        except (tk.TclError, RuntimeError):
            _state["manual"] = False  # the app closed meanwhile

    threading.Thread(target=work, daemon=True, name="UpdateCheck").start()


class UpdateWindow:
    def __init__(self, root, update: updater.Update, config, quit_app, style_window=None):
        self.root = root
        self.update = update
        self.config = config
        self.quit_app = quit_app
        self.style_window = style_window
        self.window: tk.Toplevel | None = None
        self._cancel = threading.Event()
        self._busy = False
        # A verified installer kept while SteamVR blocks the install: a retry starts it without downloading again
        self._downloaded = None
        # Windows is starting the installer: until it answers, the window only hides
        self._launching = False
        self.notes: tk.Text | None = None
        self._notes_fitted = False

    def show(self) -> None:
        win = self.window = tk.Toplevel(self.root)
        win.withdraw()  # shown once it is built
        win.title(tr("update.title"))
        win.transient(self.root)
        win.resizable(False, False)
        win.protocol("WM_DELETE_WINDOW", self._close)
        if self.style_window is not None:
            try:
                self.style_window(win)
            except Exception:
                logger.debug("Could not theme the update window", exc_info=True)

        body = ttk.Frame(win, padding=16)
        body.pack(fill="both", expand=True)
        ttk.Label(body, text=tr("update.available", version=self.update.version), font=("", 12, "bold")).pack(
            anchor="w"
        )
        detail = tr("update.installed", version=_app.get("version", ""))
        if self.update.prerelease:
            detail += "  " + tr("update.prerelease_note")
        detail_label = ttk.Label(body, text=detail, wraplength=460, justify="left")
        detail_label.pack(anchor="w", fill="x", pady=(2, 8))

        if self.update.notes:
            self._build_notes(body)

        self.status = ttk.Label(body, text="", wraplength=460, justify="left")
        self.status.pack(anchor="w", fill="x")
        for label in (detail_label, self.status):
            # The notes can make the window wider than the labels' first guess
            label.bind("<Configure>", lambda event, label=label: label.configure(wraplength=max(460, event.width)))
        self.progress = ttk.Progressbar(body, mode="determinate", maximum=100)

        buttons = ttk.Frame(body)
        buttons.pack(fill="x", pady=(10, 0))
        # Putting it off on the left; the way to the update on the right, the main one in the accent colour
        self.skip_btn = ttk.Button(buttons, text=tr("update.skip"), command=self._skip)
        self.skip_btn.pack(side="left")
        self.later_btn = ttk.Button(buttons, text=tr("update.later"), command=self._close)
        self.later_btn.pack(side="left", padx=(8, 0))
        installable = self.update.installable
        self.install_btn = ttk.Button(buttons, text=tr("update.install"), style="Accent.TButton", command=self._install)
        if installable:
            self.install_btn.pack(side="right")
            self.status.configure(text=tr("update.install_hint"))
        self.page_btn = ttk.Button(
            buttons,
            text=tr("update.open_page"),
            style="TButton" if installable else "Accent.TButton",
            command=self._open_page,
        )
        self.page_btn.pack(side="right", padx=(24, 8 if installable else 0))

        if self.notes is not None:
            # The notes wrap, and so have a height, only in a window that is on screen: size them before it is seen
            self._set_alpha(0.0)
            self.notes.bind("<Configure>", self._on_notes_size)
            win.after(REVEAL_MS[1], self._reveal)
        win.deiconify()

    def _set_alpha(self, alpha: float) -> None:
        try:
            self.window.attributes("-alpha", alpha)
        except tk.TclError:
            pass  # not every window system can

    def _reveal(self) -> None:
        if self.window is not None:
            self._set_alpha(1.0)

    def _on_notes_size(self, event) -> None:
        if self._notes_fitted or event.width <= 1 or self.window is None:
            return
        self._notes_fitted = True
        self._fit_notes()
        self.window.after(REVEAL_MS[0], self._reveal)  # once the window has taken its new height

    def _build_notes(self, parent) -> None:
        panel = self._notes_panel = ttk.Frame(parent)
        panel.pack(fill="both", expand=True, pady=(0, 10))
        panel.columnconfigure(0, weight=1)
        panel.rowconfigure(0, weight=1)
        notes = self.notes = tk.Text(
            panel, width=NOTES_WIDTH, height=NOTES_ROWS[1], takefocus=False, **markdown_text.text_style()
        )
        notes.grid(row=0, column=0, sticky="nsew")
        try:
            markdown_text.render(notes, markdown_text.shorten(self.update.notes, NOTES_MAX_CHARS))
        except Exception:
            # Notes are whatever the release page holds: show them plain before showing nothing
            logger.warning("Could not format the release notes", exc_info=True)
            notes.configure(state="normal")
            notes.delete("1.0", "end")
            notes.insert("1.0", self.update.notes[:NOTES_MAX_CHARS].replace("\r", ""))
            notes.configure(state="disabled")

    def _fit_notes(self) -> None:
        # As tall as the notes, up to a limit; a scrollbar past it
        low, high = NOTES_ROWS
        try:
            rows = markdown_text.rows_needed(self.notes)
        except tk.TclError:
            logger.debug("Could not measure the release notes", exc_info=True)
            rows = high + 1
        self.notes.configure(height=max(low, min(rows, high)))
        if rows > high:
            scroll = ttk.Scrollbar(self._notes_panel, orient="vertical", command=self.notes.yview)
            scroll.grid(row=0, column=1, sticky="ns")
            self.notes.configure(yscrollcommand=scroll.set)

    def to_front(self) -> None:
        # Also what puts Windows' permission prompt in front: it opens behind for an app in the background
        if self.window is None:
            return
        try:
            self.window.deiconify()
            self.window.lift()
            self.window.focus_force()
        except tk.TclError:
            pass

    # ------------------------------------------------------------- actions

    def _open_page(self) -> None:
        webbrowser.open(self.update.page_url or updater.RELEASES_PAGE)

    def _skip(self) -> None:
        self.config.update({"gui_update_skip_version": self.update.version}, save=True)
        self._close()

    def _close(self) -> None:
        self._cancel.set()  # stops a download in progress
        if self.window is None:
            return
        if self._launching:
            # The installer still starts if the user allows it: keep its file, and this window for a retry
            try:
                self.window.withdraw()
            except tk.TclError:
                pass
            return
        self._destroy()

    def _destroy(self) -> None:
        try:
            self.window.destroy()
        except tk.TclError:
            pass
        self.window = None
        if _state["window"] is self:
            _state["window"] = None

    def _ui(self, callback) -> None:
        # Run on the Tk thread, unless the window is gone

        def run():
            if self.window is not None:
                callback()

        try:
            self.root.after(0, run)
        except (tk.TclError, RuntimeError):
            pass

    def _install(self) -> None:
        if self._busy:
            return
        self._busy = True
        self._cancel.clear()
        self.install_btn.configure(state="disabled")
        self.skip_btn.configure(state="disabled")
        if self._downloaded is not None and self._downloaded.is_file():
            self._run_installer(self._downloaded)
            return
        self.later_btn.configure(text=tr("update.cancel"))
        self.progress.pack(fill="x", pady=(6, 0), after=self.status)
        self.status.configure(text=tr("update.downloading", percent=0))
        last = [-1]

        def progress(done, total):
            percent = int(done * 100 / total) if total else 0
            if percent != last[0]:  # one UI update per percent, not per chunk
                last[0] = percent
                self._ui(lambda: self._show_progress(percent))

        def work():
            try:
                path = updater.download_installer(self.update, progress=progress, cancel=self._cancel)
            except updater.Cancelled:
                return
            except updater.UpdateError as e:
                logger.warning("Update download failed: %s", e)
                self._ui(self._failed)
                return
            self._ui(lambda: self._run_installer(path))

        threading.Thread(target=work, daemon=True, name="UpdateDownload").start()

    def _show_progress(self, percent: int) -> None:
        self.progress.configure(value=percent)
        self.status.configure(text=tr("update.downloading", percent=percent))

    def _failed(self, message: str | None = None) -> None:
        self._busy = False
        self.progress.pack_forget()
        self.status.configure(text=message or tr("update.download_failed"))
        self.install_btn.configure(state="normal")
        self.skip_btn.configure(state="normal")
        self.later_btn.configure(text=tr("update.later"))

    def _run_installer(self, path) -> None:
        if updater.steamvr_running():
            # Checked here, not before the download: SteamVR may have started since
            logger.info("Update held back: SteamVR is running.")
            self._downloaded = path
            self._failed(tr("update.close_steamvr"))
            # A popup too: the line in the window is easy to miss
            self.to_front()
            ui_dialog.show_warning(self.window, tr("update.title"), tr("update.close_steamvr"))
            return
        self._downloaded = path
        self._launching = True
        self.progress.pack_forget()
        self.status.configure(text=tr("update.waiting_permission"))
        self.later_btn.configure(text=tr("update.later"))
        self.to_front()

        def work():
            # Not on the Tk thread: this returns only once Windows has checked the installer and the user has
            # answered its permission prompt, and the app would sit frozen until then
            try:
                updater.launch_installer(path)
            except OSError as e:  # e.g. the permission prompt was declined
                logger.warning("Could not start the installer: %s", e)
                self._on_tk(self._launch_failed)
                return
            logger.info("Installer started for %s; closing the app.", self.update.version)
            self._on_tk(self._quit)

        threading.Thread(target=work, daemon=True, name="UpdateInstall").start()

    def _on_tk(self, callback) -> None:
        # Run on the Tk thread, window or not
        try:
            self.root.after(0, callback)
        except (tk.TclError, RuntimeError):
            pass  # the app closed meanwhile

    def _launch_failed(self) -> None:
        self._launching = False
        if self.window is not None:
            self._failed()

    def _quit(self) -> None:
        # The window first: closing the app takes a few seconds, and it would stay up, dead, for all of them
        self._launching = False
        if self.window is not None:
            self._destroy()
        self.quit_app()
