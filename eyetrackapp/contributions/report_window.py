"""Bug report window: a written description plus app logs, encrypted end to end.

Reports use the service's separate "issue" kind: their own consent notice,
90-day retention, quotas and receipt folder (issue_home), apart from dataset
contributions. Worker threads communicate only through a queue."""

import logging
from pathlib import Path
import queue
import re
import tempfile
import threading
import time
import tkinter as tk
from tkinter import ttk

import requests

from localization import tr

from .client import ContributionClient, Paused, issue_home
from .window import ACCENT, FONT_HEADING, FONT_TITLE, MUTED, NOTICE_STYLE, render_notice, setup_styles, style_notice
from ui_theme import color

logger = logging.getLogger(__name__)

MAX_DESCRIPTION = 20000
# At most this much of each session's log is attached (see write_tail); issue_bundle caps the
# report at 8 MiB.
LOG_TAIL_BYTES = 3 * 1024**2
# The app log's line prefix (utils.logging_utils): a line without one continues the entry above.
_LOG_TIMESTAMP = re.compile(r"\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2},\d{3} ")
_LOG_PROBLEM = re.compile(_LOG_TIMESTAMP.pattern + r"(?:WARNING|ERROR|CRITICAL)\b")
# Short checkbox labels (language keys); ticking them gives the two numbered confirmations at the
# top of the notice.
ISSUE_CONSENTS = ("bug_report.consent_notice", "bug_report.consent_transfer")
# Starting text of the description box (language key); the user writes over it.
DESCRIPTION_TEMPLATE = "bug_report.description_template"
# Form rows that change weight at runtime.
DESCRIPTION_ROW = 4
NOTICE_ROW = 11
# Vertical space around the lines between the form's sections.
SECTION_GAP = 12


def previous_log(current):
    """The most recent log from an earlier session (the one that crashed, if any)."""
    from utils.logging_utils import LOG_NAME_PREFIX, log_directory

    logs = sorted(log_directory().glob(f"{LOG_NAME_PREFIX}-*.log"), key=lambda path: path.stat().st_mtime, reverse=True)
    current = Path(current).resolve() if current else None
    return next((path for path in logs if path.resolve() != current), None)


def session_log_files(source):
    """One session's log files, oldest first: the rotated ``<name>.N`` (the highest N is the
    oldest), then ``source`` itself, which the app is still writing."""
    source = Path(source)
    rotated = []
    for path in source.parent.glob(source.name + ".*"):
        number = path.name[len(source.name) + 1 :]
        if number.isdigit():
            rotated.append((int(number), path))
    return [path for _number, path in sorted(rotated, reverse=True)] + [source]


def _log_entries(lines):
    """Log lines grouped into entries: a timestamped line with the lines that continue it (a
    traceback). Lines before the first timestamp are one entry each."""
    entries, stamped = [], False
    for line in lines:
        if stamped and not _LOG_TIMESTAMP.match(line):
            entries[-1] += "\n" + line
        else:
            entries.append(line)
            stamped = bool(_LOG_TIMESTAMP.match(line))
    return entries


def _fold_repeats(entries):
    """Each run of entries that differ only in their timestamp becomes the first one plus a
    count. One repeating line (python-osc logged one per OSC message VRChat sent) otherwise
    fills the attachment and leaves no room for the warning that explains the bug."""
    folded, previous, repeats, last = [], None, 0, ""

    def close_run():
        if repeats:
            until = f", last at {last}" if last else ""
            folded.append(f"    [the entry above repeated {repeats} more time{'s' if repeats > 1 else ''}{until}]")

    for entry in entries:
        stamp = _LOG_TIMESTAMP.match(entry)
        key = entry[stamp.end() :] if stamp else entry
        if key == previous and key.strip():
            repeats, last = repeats + 1, stamp.group().strip() if stamp else ""
            continue
        close_run()
        folded.append(entry)
        previous, repeats = key, 0
    close_run()
    return folded


def _newest_bytes(text, limit):
    """The last ``limit`` bytes of ``text``, from the first whole line in them."""
    data = text.encode("utf-8")
    if len(data) <= limit:
        return text
    return data[len(data) - limit :].decode("utf-8", errors="replace").split("\n", 1)[-1]


def condense_log(text, limit, newline_bytes=1):
    """``(text, folded, shortened)``: ``text`` (LF newlines) in at most ``limit`` bytes of UTF-8,
    each newline counted as ``newline_bytes``.

    Repeats are folded first (``folded``). If the log is still too long (``shortened``), what
    is kept is the start of the session (versions, settings, devices), the newest entries, and
    from the part left out in between its warnings and errors, newest first: a size limit
    drops routine lines before it drops problems."""
    ends_with_newline = text.endswith("\n")
    grouped = _log_entries((text[:-1] if ends_with_newline else text).split("\n"))
    entries = _fold_repeats(grouped)
    folded = len(entries) != len(grouped)
    end = "\n" if ends_with_newline else ""
    costs = [len(e.encode("utf-8")) + e.count("\n") * (newline_bytes - 1) + newline_bytes for e in entries]
    if sum(costs) <= limit:
        return "\n".join(entries) + end, folded, False

    head_end = used_head = 0
    while head_end < len(entries) and used_head + costs[head_end] <= limit // 8:
        used_head += costs[head_end]
        head_end += 1
    tail_start, used_tail = len(entries), 0
    while tail_start > head_end and used_tail + costs[tail_start - 1] <= limit - used_head - limit // 4:
        tail_start -= 1
        used_tail += costs[tail_start]
    if tail_start == len(entries):
        # The newest entry alone is over the limit: nothing to choose between, cut by bytes.
        return _newest_bytes("\n".join(entries) + end, limit // newline_bytes), folded, True
    problems, used_problems = [], 0  # indexes, newest first
    for index in range(tail_start - 1, head_end - 1, -1):
        if _LOG_PROBLEM.match(entries[index]) and used_problems + costs[index] <= limit // 4:
            problems.append(index)
            used_problems += costs[index]
    # Room the warnings did not need goes to more of the newest entries.
    spare = limit - used_head - used_tail - used_problems
    while tail_start > head_end:
        if problems and problems[0] == tail_start - 1:
            problems.pop(0)  # already counted
        elif costs[tail_start - 1] <= spare:
            spare -= costs[tail_start - 1]
        else:
            break
        tail_start -= 1

    kept = entries[:head_end]
    if tail_start > head_end:
        left_out = tail_start - head_end - len(problems)
        kept.append(f"[... {left_out} entries left out here; the warnings and errors among them are kept:]")
        kept += [entries[index] for index in reversed(problems)]
        kept.append("[... the newest entries follow]")
    return "\n".join(kept + entries[tail_start:]) + end, folded, True


def write_tail(source, destination, limit=LOG_TAIL_BYTES):
    """Copy a session's log as clean UTF-8 text of about ``limit`` bytes at most.

    The session is ``source`` plus its rotated files: the live file alone starts wherever the
    last 5 MiB rollover happened. A long log is condensed (condense_log) rather than only cut to
    its newest bytes, and the first line says what was done to it."""
    parts = []
    for path in session_log_files(source):
        try:
            parts.append(path.read_bytes())
        except OSError:
            if path == Path(source):
                raise  # a rotated file can be rolled away while it is read; the live one is there
    data = b"".join(parts)
    text = data.decode("utf-8", errors="replace").replace("\x00", "")
    crlf = "\r\n" in text
    text, folded, shortened = condense_log(text.replace("\r\n", "\n"), limit, newline_bytes=2 if crlf else 1)
    if folded or shortened:
        changes = ["repeated entries folded"] if folded else []
        if shortened:
            changes.append("shortened to the start, the warnings and errors, and the newest entries")
        text = f"[this session's log is {len(data) / 1024**2:.1f} MiB: {'; '.join(changes)}]\n" + text
    # Bytes, not text mode: Windows would turn the log's CRLF into CR CR LF.
    Path(destination).write_bytes((text.replace("\n", "\r\n") if crlf else text).encode("utf-8"))


class ReportWindow:
    """The bug report form in its own window, or, given ``on_hide``, as a frame inside
    ``parent`` (EyeTrackVR's main window shows it as a page). ``on_hide`` is called by
    Close so the owner can switch back to another page."""

    def __init__(self, parent, details=None, client=None, on_hide=None):
        self.parent = parent
        self.details = details
        self._client = client
        self._on_hide = on_hide
        self.embedded = on_hide is not None
        if self.embedded:
            self.window = ttk.Frame(parent)
        else:
            self.window = tk.Toplevel(parent)
            self.window.title(tr("bug_report.window_title"))
            self.window.transient(parent)
            self.window.protocol("WM_DELETE_WINDOW", self.close)
        self.events = queue.Queue()
        self.cancel = threading.Event()
        self.busy = False
        self.config = None
        # Two separate consents: the notice, then the transfer to the United States.
        self.agree = tk.BooleanVar(value=False)
        self.agree_transfer = tk.BooleanVar(value=False)
        self.include_log = tk.BooleanVar(value=True)
        self.include_previous = tk.BooleanVar(value=False)
        self.include_details = tk.BooleanVar(value=True)
        self.status = tk.StringVar(value=tr("bug_report.status_connecting"))
        self.sent_id = tk.StringVar()
        self._wrap_width = None
        # True only while a report is being sent; the progress bar is for that, not for loading the notice.
        self.sending = False
        self._last_progress = 0
        # (fingerprint, id) of a report prepared in this window but not yet delivered.
        self._pending = None
        self._build_ui()
        if not self.embedded:
            self._size_window()
        self._poll_job = self.window.after(50, self.poll)
        self.load_config()

    def _size_window(self):
        self.window.update_idletasks()
        width = min(720, max(560, self.window.winfo_screenwidth() - 100))
        height = min(760, max(480, self.window.winfo_screenheight() - 140))
        # The smallest height that fits every fixed row with both text boxes at their minimum.
        needed = min(self.window.winfo_reqheight() + 40, self.window.winfo_screenheight() - 80)
        height = max(height, needed)
        self.window.geometry(f"{width}x{height}")
        self.window.minsize(min(560, width), min(max(480, needed), height))
        from .native import decorate

        self.window.after(50, lambda: decorate(self.window))

    @property
    def client(self):
        # Created on first use so opening the window never blocks on the receipt folder.
        if self._client is None:
            self._client = ContributionClient(directory=issue_home())
        return self._client

    def _build_ui(self):
        self.window.columnconfigure(0, weight=1)
        self.window.rowconfigure(0, weight=1)
        setup_styles(self.window)
        # The form: only the description (and the notice, when opened) grow; everything else keeps
        # its natural size and the window's minimum size always fits it (see __init__).
        body = self.form = ttk.Frame(self.window, padding=(24, 20, 24, 8))
        body.grid(row=0, column=0, sticky="nsew")
        body.columnconfigure(0, weight=1)
        body.rowconfigure(DESCRIPTION_ROW, weight=1)

        def heading(row, key, top=0):
            ttk.Label(body, text=tr(key), font=FONT_HEADING).grid(row=row, column=0, sticky="w", pady=(top, 6))

        def divider(row):
            ttk.Separator(body).grid(row=row, column=0, sticky="ew", pady=SECTION_GAP)

        # Header (row 2 is free: the intro's own spacing separates it).
        ttk.Label(body, text=tr("bug_report.title"), font=FONT_TITLE).grid(row=0, column=0, sticky="w")
        self.intro = ttk.Label(
            body,
            wraplength=640,
            justify="left",
            style="Muted.TLabel",
            foreground=MUTED,
            text=tr("bug_report.intro"),
        )
        self.intro.grid(row=1, column=0, sticky="ew", pady=(4, 16))

        # What went wrong: the only part that grows with the window (with the notice, when open).
        heading(3, "bug_report.description_heading")
        description_panel = ttk.Frame(body)
        description_panel.grid(row=DESCRIPTION_ROW, column=0, sticky="nsew")
        description_panel.columnconfigure(0, weight=1)
        description_panel.rowconfigure(0, weight=1)
        self.description = tk.Text(
            description_panel,
            width=1,  # the grid sets the width; the default 80 columns would widen the page
            height=4,
            wrap="word",
            font=NOTICE_STYLE["font"],
            undo=True,
            # Looks like an input field: a raised background and a border that turns accent on focus.
            background=color("panel"),
            foreground=color("text_fg"),
            insertbackground=color("text_fg"),
            selectbackground=color("text_select"),
            relief="flat",
            highlightthickness=1,
            highlightbackground=color("border"),
            highlightcolor=color("accent"),
            padx=12,
            pady=10,
        )
        self.description.grid(row=0, column=0, sticky="nsew")
        description_scroll = ttk.Scrollbar(description_panel, orient="vertical", command=self.description.yview)
        description_scroll.grid(row=0, column=1, sticky="ns")
        self.description.configure(yscrollcommand=description_scroll.set)
        self.description.insert("1.0", tr(DESCRIPTION_TEMPLATE))
        self.description.bind("<<Modified>>", self._description_changed)

        # What to include.
        heading(5, "bug_report.attachments_heading", top=14)
        attachments = ttk.Frame(body)
        attachments.grid(row=6, column=0, sticky="ew")
        self.log_check = ttk.Checkbutton(
            attachments, variable=self.include_log, text=tr("bug_report.attach_log"), style="Wrap.TCheckbutton"
        )
        self.log_check.grid(row=0, column=0, sticky="w", pady=1)
        self.previous_check = ttk.Checkbutton(
            attachments,
            variable=self.include_previous,
            text=tr("bug_report.attach_previous_log"),
            style="Wrap.TCheckbutton",
        )
        self.previous_check.grid(row=1, column=0, sticky="w", pady=1)
        self.details_check = ttk.Checkbutton(
            attachments,
            variable=self.include_details,
            text=tr("bug_report.include_details"),
            style="Wrap.TCheckbutton",
        )
        self.details_check.grid(row=2, column=0, sticky="w", pady=1)
        self.attach_hint = ttk.Label(
            body,
            style="Small.TLabel",
            foreground=MUTED,
            wraplength=640,
            justify="left",
            text=tr("bug_report.attach_hint"),
        )
        self.attach_hint.grid(row=7, column=0, sticky="ew", pady=(6, 0))
        divider(8)

        # Before you send: a layered notice (short summary, full notice one click away) and consent.
        heading(9, "bug_report.privacy_heading")
        summary = ttk.Frame(body)
        summary.grid(row=10, column=0, sticky="ew")
        summary.columnconfigure(0, weight=1)
        self.notice_summary = ttk.Label(
            summary,
            wraplength=500,
            justify="left",
            text=tr("bug_report.notice_summary"),
        )
        self.notice_summary.grid(row=0, column=0, sticky="w")
        self.notice_toggle = ttk.Button(summary, text=tr("bug_report.read_notice_btn"), command=self.toggle_notice)
        self.notice_toggle.grid(row=0, column=1, sticky="ne", padx=(16, 0))
        self.notice_panel = ttk.Frame(body)
        self.notice_panel.grid(row=NOTICE_ROW, column=0, sticky="nsew", pady=(10, 0))
        self.notice_panel.columnconfigure(0, weight=1)
        self.notice_panel.rowconfigure(0, weight=1)
        self.notice = tk.Text(self.notice_panel, width=1, height=6, takefocus=True, **NOTICE_STYLE)
        style_notice(self.notice)
        self.notice.grid(row=0, column=0, sticky="nsew")
        scroll = ttk.Scrollbar(self.notice_panel, orient="vertical", command=self.notice.yview)
        scroll.grid(row=0, column=1, sticky="ns")
        self.notice.configure(yscrollcommand=scroll.set)
        self._set_notice(tr("bug_report.notice_loading"))
        self.notice_panel.grid_remove()
        self.consent = ttk.Checkbutton(
            body,
            variable=self.agree,
            command=self.update_buttons,
            text=tr(ISSUE_CONSENTS[0]),
            style="Consent.TCheckbutton",
        )
        self.consent.grid(row=12, column=0, sticky="ew", pady=(12, 0))
        self.consent_transfer = ttk.Checkbutton(
            body,
            variable=self.agree_transfer,
            command=self.update_buttons,
            text=tr(ISSUE_CONSENTS[1]),
            style="Consent.TCheckbutton",
        )
        self.consent_transfer.grid(row=13, column=0, sticky="ew", pady=(4, 0))
        # Says why Send report is unavailable.
        self.send_hint = ttk.Label(body, style="Small.TLabel", foreground=MUTED, wraplength=640, justify="left")
        self.send_hint.grid(row=14, column=0, sticky="w", pady=(6, 0))
        self.progress = ttk.Progressbar(body, maximum=100)
        self.progress.grid(row=15, column=0, sticky="ew", pady=(10, 0))

        # Shown instead of the form once a report is delivered.
        self.sent_panel = ttk.Frame(self.window, padding=(24, 40, 24, 8))
        self.sent_panel.grid(row=0, column=0, sticky="nsew")
        self.sent_panel.columnconfigure(1, weight=1)
        ttk.Label(self.sent_panel, text="✓", style="Mark.TLabel", foreground=ACCENT).grid(
            row=0, column=0, rowspan=2, sticky="n", padx=(0, 16)
        )
        self.sent_title = ttk.Label(self.sent_panel, text=tr("bug_report.sent_title"), font=FONT_TITLE)
        self.sent_title.grid(row=0, column=1, sticky="w", pady=(6, 6))
        self.sent_text = ttk.Label(self.sent_panel, wraplength=520, justify="left")
        self.sent_text.grid(row=1, column=1, sticky="ew")
        id_row = ttk.Frame(self.sent_panel)
        id_row.grid(row=2, column=1, sticky="w", pady=(18, 0))
        ttk.Label(id_row, text=tr("bug_report.report_id"), style="Muted.TLabel", foreground=MUTED).pack(side="left")
        self.id_label = ttk.Label(id_row, textvariable=self.sent_id, font=FONT_HEADING)
        self.id_label.pack(side="left", padx=(10, 14))
        self.copy_button = ttk.Button(id_row, text=tr("bug_report.copy_id_btn"), command=self.copy_id)
        self.copy_button.pack(side="left")
        ttk.Button(self.sent_panel, text=tr("bug_report.new_report_btn"), command=self.new_report).grid(
            row=3, column=1, sticky="w", pady=(24, 0)
        )
        self.sent_panel.grid_remove()

        # The status line is only for errors and live progress; it hides itself when empty.
        ttk.Separator(self.window).grid(row=1, column=0, sticky="ew")
        footer = ttk.Frame(self.window, padding=(24, 12, 24, 16))
        footer.grid(row=2, column=0, sticky="ew")
        footer.columnconfigure(0, weight=1)
        self.status_label = ttk.Label(footer, textvariable=self.status, wraplength=440, justify="left")
        self.status_label.grid(row=0, column=0, sticky="ew")
        self.status.trace_add(
            "write", lambda *_: self.status_label.grid() if self.status.get() else self.status_label.grid_remove()
        )
        self.send_button = ttk.Button(footer, text=tr("bug_report.send_btn"), style="Accent.TButton", command=self.send)
        self.send_button.grid(row=0, column=1, padx=(12, 0))
        ttk.Button(footer, text=tr("bug_report.close_btn"), command=self.close).grid(row=0, column=2, padx=(8, 0))
        self.window.bind("<Configure>", self._resize_wrap, add="+")
        self.update_buttons()

    def _resize_wrap(self, event):
        if event.widget is self.window:
            self._wrap_to(event.width)

    def _wrap_to(self, width):
        """Wrap every long label to the page width. Skips unchanged widths so the layout never reflows for nothing."""
        if width <= 1 or width == self._wrap_width:
            return
        self._wrap_width = width
        for widget in (self.intro, self.attach_hint, self.send_hint):
            widget.configure(wraplength=max(280, width - 64))
        beside_button = width - 64 - self.notice_toggle.winfo_reqwidth() - 24
        self.notice_summary.configure(wraplength=max(240, beside_button))
        self.sent_text.configure(wraplength=max(240, width - 140))
        self.status_label.configure(wraplength=max(240, width - 260))
        style = ttk.Style(self.window)
        style.configure("Consent.TCheckbutton", wraplength=max(280, width - 90))
        style.configure("Wrap.TCheckbutton", wraplength=max(280, width - 90))

    def toggle_notice(self):
        """Open or close the full notice; while open it shares the spare height with the description."""
        if self.notice_panel.winfo_ismapped():
            self.notice_panel.grid_remove()
            self.form.rowconfigure(NOTICE_ROW, weight=0)
            self.notice_toggle.configure(text=tr("bug_report.read_notice_btn"))
        else:
            self.notice_panel.grid()
            self.form.rowconfigure(NOTICE_ROW, weight=2)
            self.notice_toggle.configure(text=tr("bug_report.hide_notice_btn"))
            self.notice.yview_moveto(0)

    def new_report(self):
        """Back to an empty form after a report was sent."""
        self.sent_panel.grid_remove()
        self.form.grid()
        self.send_button.grid()
        self.description.configure(state="normal")
        self.description.delete("1.0", "end")
        self.description.insert("1.0", tr(DESCRIPTION_TEMPLATE))
        self.progress.configure(value=0)
        self.sent_id.set("")
        self.status.set("")
        self.update_buttons()

    def _set_notice(self, text):
        self.notice.configure(state="normal")
        self.notice.delete("1.0", "end")
        self.notice.insert("1.0", text, "body")
        self.notice.configure(state="disabled")

    def _description_changed(self, _event=None):
        self.description.edit_modified(False)
        self.update_buttons()

    def description_text(self):
        return self.description.get("1.0", "end-1c").strip()

    def update_buttons(self):
        text = self.description_text()
        ready = (
            not self.busy
            and self.config is not None
            and self.config["enabled"]
            and self.consented()
            and 0 < len(text) <= MAX_DESCRIPTION
        )
        self.send_button.configure(state="normal" if ready else "disabled")
        if not text:
            hint = tr("bug_report.hint_describe")
        elif not self.consented():
            hint = tr("bug_report.hint_tick_both")
        else:
            hint = ""
        self.send_hint.configure(text=hint)
        # The progress bar only appears while sending or once a report went out.
        if self.sending or float(self.progress.cget("value")) > 0:
            self.progress.grid()
        else:
            self.progress.grid_remove()
        for widget in (self.log_check, self.previous_check, self.details_check, self.consent, self.consent_transfer):
            widget.configure(state="disabled" if self.busy else "normal")
        self.description.configure(state="disabled" if self.busy else "normal")

    def consented(self):
        return self.agree.get() and self.agree_transfer.get()

    def load_config(self):
        self.run(lambda: ("config", self.client.config()))

    def run(self, operation):
        if self.busy:
            return
        self.cancel.clear()
        self.busy = True
        self.update_buttons()

        def worker():
            try:
                with self.client.exclusive():
                    self.events.put(("done", operation()))
            except Paused as error:
                self.events.put(("error", str(error)))
            except requests.RequestException:
                self.events.put(("error", tr("bug_report.error_unreachable")))
            except ValueError as error:
                self.events.put(("error", str(error)))
            except Exception as error:
                # The type only: the message may hold private paths.
                logger.warning("Contribution operation failed: %s", type(error).__name__)
                self.events.put(("error", tr("bug_report.error_failed")))

        threading.Thread(target=worker, daemon=True).start()

    def report_progress(self, text, done, total):
        current = time.monotonic()
        if current - self._last_progress > 0.1 or done == total:
            self.events.put(("progress", (text, done, total)))
            self._last_progress = current

    def _discard_unsent(self, keep=None):
        """Cancel undelivered reports this one replaces, so stale ciphertext doesn't pile up."""
        for record in self.client.receipts():
            if record["id"] != keep and record.get("state") in {"prepared", "uploading"}:
                try:
                    self.client.withdraw(record["id"])
                except (ValueError, OSError, requests.RequestException):
                    pass

    def send(self):
        if self.config is None or not self.consented():
            return
        # Snapshot every Tk value on the Tk thread.
        description = self.description_text()
        if self.include_details.get() and self.details is not None:
            try:
                description += "\n\n--- App details ---\n" + self.details()
            except Exception:
                logger.warning("Could not add app details to the bug report", exc_info=True)
        description = description[:MAX_DESCRIPTION]
        logs = []
        from utils.logging_utils import current_log_path

        current = current_log_path()
        if self.include_log.get() and current and Path(current).is_file():
            logs.append(current)
        if self.include_previous.get():
            earlier = previous_log(current)
            if earlier is not None:
                logs.append(earlier)
        terms = dict(self.config["terms"]["issue"])
        self.agree.set(False)
        self.agree_transfer.set(False)
        from .verification import verify_in_app

        # Retrying an unchanged report resumes its exact ciphertext; an edited one is re-made.
        fingerprint = (description, tuple(str(path) for path in logs), terms["version"])
        pending = self._pending[1] if self._pending and self._pending[0] == fingerprint else None

        def upload():
            sid = pending
            if sid is None:
                self._discard_unsent()
                with tempfile.TemporaryDirectory(prefix="logs-", dir=self.client.directory) as tmp:
                    tails = []
                    for index, path in enumerate(logs):
                        tail = Path(tmp) / f"log-{index + 1}.txt"
                        write_tail(path, tail)
                        tails.append(tail)
                    sid = self.client.prepare_issue(description, tails, terms, self.cancel, self.report_progress)
                self._pending = (fingerprint, sid)
            return (
                "sent",
                sid,
                self.client.resume(sid, verify_in_app, lambda _terms: False, self.cancel, self.report_progress),
            )

        self.status.set(tr("bug_report.status_encrypting"))
        self.sending = True
        self.run(upload)

    def copy_id(self):
        sid = getattr(self, "_sent_sid", None)
        if sid:
            self.window.clipboard_clear()
            self.window.clipboard_append(sid)
            self.copy_button.configure(text=tr("bug_report.copied"))
            self.window.after(
                1500,
                lambda: (
                    self.copy_button.winfo_exists() and self.copy_button.configure(text=tr("bug_report.copy_id_btn"))
                ),
            )

    def poll(self):
        try:
            while True:
                kind, value = self.events.get_nowait()
                if kind == "progress":
                    text, done, total = value
                    if total:
                        self.progress.stop()
                        self.progress.configure(mode="determinate", value=100 * done / total)
                    elif str(self.progress.cget("mode")) != "indeterminate":
                        self.progress.configure(mode="indeterminate")
                        self.progress.start(15)
                    self.status.set(
                        tr("bug_report.progress", text=text, percent=round(100 * done / total)) if total else text
                    )
                    continue
                self.progress.stop()
                self.progress.configure(mode="determinate")
                self.busy = False
                self.sending = False
                if kind == "error":
                    self.progress.configure(value=0)
                    self.status.set(value)
                    if self.config is None:
                        self._set_notice(tr("bug_report.notice_unreachable"))
                elif value[0] == "config":
                    self.config = value[1]
                    render_notice(self.notice, self.config["terms"]["issue"]["text"], title=False)
                    full = self.config.get("issue_quota_full")
                    if not self.config["enabled"]:
                        self.status.set(tr("bug_report.status_closed"))
                    elif full:
                        from .client import ISSUE_QUOTA_MESSAGES

                        self.status.set(ISSUE_QUOTA_MESSAGES[full])
                    else:
                        self.status.set("")
                elif value[0] == "sent":
                    _, sid, state = value
                    self._sent_sid = sid
                    self._pending = None
                    self.progress.configure(value=100)
                    self.status.set("")
                    delivered = state in {"pending", "approved"}
                    self.sent_title.configure(
                        text=tr("bug_report.sent_title") if delivered else tr("bug_report.status_title", state=state)
                    )
                    self.sent_text.configure(
                        text=tr("bug_report.sent_text") if delivered else tr("bug_report.status_text")
                    )
                    self.sent_id.set(sid[:8])
                    self.form.grid_remove()
                    self.send_button.grid_remove()
                    self.sent_panel.grid()
                    self.description.configure(state="normal")
                    self.description.delete("1.0", "end")
                self.update_buttons()
        except queue.Empty:
            pass
        if self.window.winfo_exists():
            self._poll_job = self.window.after(50, self.poll)

    def show(self):
        if self.embedded:
            # Called before the owner packs the frame: wrapping to the page width now means
            # the first layout is the final one, with nothing reflowing once it appears.
            self.parent.update_idletasks()
            self._wrap_to(self.parent.winfo_width())
            self.description.focus_set()
            if self.config is None and not self.busy:
                self.load_config()
            return
        self.window.deiconify()
        self.window.update_idletasks()
        width, height = self.window.winfo_width(), self.window.winfo_height()
        x = self.parent.winfo_rootx() + max(0, (self.parent.winfo_width() - width) // 2)
        y = self.parent.winfo_rooty() + max(0, (self.parent.winfo_height() - height) // 2)
        x = max(0, min(x, self.window.winfo_screenwidth() - width))
        y = max(0, min(y, self.window.winfo_screenheight() - height - 60))
        self.window.geometry(f"+{x}+{y}")
        self.window.lift()
        self.description.focus_set()
        if self.config is None and not self.busy:
            self.load_config()

    def close(self):
        if self.busy:
            self.cancel.set()
            self.status.set(tr("bug_report.status_stopping"))
            return
        if self.embedded:
            self._on_hide()
        else:
            self.window.withdraw()
