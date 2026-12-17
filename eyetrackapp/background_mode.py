# "Run in background" (Settings > General > Advanced, off by default)

from __future__ import annotations

STOP_GRACE_S = 20.0
CHECK_INTERVAL_S = 1.0


class TrackingGate:
    # Decides whether tracking should run

    def __init__(self, grace_s: float = STOP_GRACE_S):
        self.grace_s = grace_s
        self._last_needed: float | None = None

    def update(self, enabled: bool, window_visible: bool, game: str, now: float) -> bool:
        if not enabled or window_visible or game:
            self._last_needed = now
            return True
        if self._last_needed is None:  # started in the background: nothing needed it yet
            return False
        return now - self._last_needed < self.grace_s


def start_hidden(argv, settings) -> bool:
    # Start minimized: launched at sign-in with the option on, and set up already (the first-run wizard must be seen)
    from utils.login_autostart import BACKGROUND_ARG

    return (
        BACKGROUND_ARG in argv
        and bool(getattr(settings, "gui_background_mode", False))
        and bool(getattr(settings, "gui_setup_wizard_done", False))
    )
