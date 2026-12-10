"""
"Run in background" (Settings > General > Advanced, off by default).

With it on, EyeTrackVR starts minimized when the user signs in (utils/login_autostart.py),
minimizing the window sends it to the tray (utils/tray_icon.py; the taskbar where there is
no tray), and the cameras and tracking only run while they are needed:

- a VR game is running: the SteamVR scene app (ovr/dfr_monitor.py), or an OpenXR app on any
  runtime that EyeTrackVR's OpenXR layer reports (ovr/xr_apps.py); or
- the window is open, so the user can always set things up and see the cameras.

When neither holds any more, tracking stops after a short grace period: switching games,
or SteamVR Home loading between them, doesn't restart the cameras.
"""

from __future__ import annotations

STOP_GRACE_S = 20.0
CHECK_INTERVAL_S = 1.0


class TrackingGate:
    """Decides whether tracking should run. Pure logic; the app does the starting/stopping."""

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
    """Start minimized: launched at sign-in with the option on, and set up already
    (the first-run wizard must be seen)."""
    from utils.login_autostart import BACKGROUND_ARG

    return (
        BACKGROUND_ARG in argv
        and bool(getattr(settings, "gui_background_mode", False))
        and bool(getattr(settings, "gui_setup_wizard_done", False))
    )
