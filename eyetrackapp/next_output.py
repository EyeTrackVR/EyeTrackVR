"""NEXT avatar output selection. Gaze includes pupil size."""

OUTPUT_PRESETS = ("all", "eyelid_gaze", "gaze", "eyelid_eyebrow", "eyelid", "eyebrow")
ALL_CHANNELS = frozenset(("eyelid", "gaze", "eyebrow", "squeeze"))
_CHANNELS = {name: frozenset(name.split("_")) for name in OUTPUT_PRESETS}
_CHANNELS["all"] = ALL_CHANNELS


def output_channels(settings) -> frozenset[str]:
    if not getattr(settings, "gui_NEXT", True) and not getattr(settings, "gui_NEXT_BSB", False):
        return ALL_CHANNELS
    return _CHANNELS.get(getattr(settings, "gui_NEXT_output_preset", "all"), ALL_CHANNELS)
