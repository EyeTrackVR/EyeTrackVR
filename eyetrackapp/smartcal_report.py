"""What a Smart Calib run did, in a line, for the headset and the log.

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0
"""

from localization import tr
from next_smartcal import gaze_fit_applied


def headset_report(results) -> str:
    """The line shown in the headset after the dots: whether the gaze
    calibration was set. Why a run failed is in the log (next_smartcal)."""
    return tr("smartcal.applied" if gaze_fit_applied(results) else "smartcal.failed")


def log_report(results, finished: bool) -> str:
    return headset_report(results) if finished and results else tr("smartcal.stopped")
