"""Smoothing Intensity slider.

The OneEuroFilter has two knobs: ``min_cutoff`` (rest-cutoff in Hz) and
``beta`` (speed coefficient). The relationship between them and the
perceived smoothing is non-obvious to almost everyone. This module replaces
both raw entries with a single 0..100 slider; the underlying parameters are
derived from a tuned curve: the default (50) gives min_cutoff=0.003162,
beta=1.525 (the config.py defaults), 70 lands near the historical defaults
(min_cutoff=0.0004, beta=0.9), 0 is "almost no smoothing", and 100 is "very
heavy smoothing".

When the user moves the slider we expand the change into the three fields
(intensity + the two derived values) so the rest of the codebase keeps reading
``gui_min_cutoff`` / ``gui_speed_coefficient`` directly.

Advanced has a manual override (``gui_one_euro_manual``): while it is on, the
two values are typed in directly and the slider no longer derives them.
"""

import math

from pydantic import Field, field_validator
from typing_extensions import Annotated

from settings.modules.base_module import (
    BaseSettingsModule,
    BaseValidationModel,
)
import tkinter as tk
from tkinter import ttk

from settings.modules.common_field_validators import finite_float
from utils.tooltips import attach_tooltip

from localization import tr


# Curve endpoints picked so that intensity=70 roughly hits the legacy defaults
# (min_cutoff=0.0004, beta=0.9) and the extremes still feel like meaningful
# choices rather than degenerate ones. min_cutoff is log-interpolated, beta
# linear: matches how each affects the filter perceptually.
_MIN_CUTOFF_LOG_MAX = math.log10(0.5)  # intensity=0
_MIN_CUTOFF_LOG_MIN = math.log10(0.00002)  # intensity=100
_BETA_MAX = 3.0  # intensity=0
_BETA_MIN = 0.05  # intensity=100


def _derive_one_euro_params(intensity: int) -> tuple[str, str]:
    """Map a 0..100 slider value to (min_cutoff, beta) as the strings that
    config / eye_processor expect."""
    t = max(0, min(100, int(intensity))) / 100.0
    log_cutoff = _MIN_CUTOFF_LOG_MAX + t * (_MIN_CUTOFF_LOG_MIN - _MIN_CUTOFF_LOG_MAX)
    min_cutoff = 10.0**log_cutoff
    beta = _BETA_MAX + t * (_BETA_MIN - _BETA_MAX)
    # Format to a stable precision so the validate() change-detection
    # compares as equal across saves (otherwise every move triggers a write).
    return f"{min_cutoff:.6f}", f"{beta:.4f}"


class OneEuroFilterValidationModel(BaseValidationModel):
    gui_smoothing_intensity: Annotated[int, Field(ge=0, le=100)]
    gui_one_euro_manual: bool
    # Kept as the text config stores; the filter reads them with float().
    gui_min_cutoff: str
    gui_speed_coefficient: str

    @field_validator("gui_min_cutoff", mode="before")
    @classmethod
    def _check_min_cutoff(cls, v):
        if finite_float(v) <= 0:
            raise ValueError("Min cutoff must be above 0")
        return str(v).strip()

    @field_validator("gui_speed_coefficient", mode="before")
    @classmethod
    def _check_speed_coefficient(cls, v):
        if finite_float(v) < 0:
            raise ValueError("Speed coefficient must be 0 or more")
        return str(v).strip()


class OneEuroSettingsModule(BaseSettingsModule):
    def __init__(self, config, widget_id, **kwargs):
        super().__init__(config=config, widget_id=widget_id, **kwargs)
        self.gui_smoothing_intensity = f"-SMOOTHINGINTENSITY{widget_id}-"
        self.gui_one_euro_manual = f"-ONEEUROMANUAL{widget_id}-"
        self.gui_min_cutoff = f"-MINCUTOFF{widget_id}-"
        self.gui_speed_coefficient = f"-SPEEDCOEFFICIENT{widget_id}-"
        self.validation_model = OneEuroFilterValidationModel
        self._value_label_var: tk.StringVar | None = None

    def build(self, parent):
        intensity = tk.IntVar(value=int(self.config.gui_smoothing_intensity))
        # Keep tk_vars storing the integer so validate() sees an int directly
        # (the validation model expects an int and doing the conversion here
        # is cleaner than parsing strings later).
        self.tk_vars[self.gui_smoothing_intensity] = intensity
        # The override's vars (widgets in build_advanced), prefilled with the
        # values in use.
        self.tk_vars[self.gui_one_euro_manual] = tk.BooleanVar(value=bool(self.config.gui_one_euro_manual))
        self.tk_vars[self.gui_min_cutoff] = tk.StringVar(value=str(self.config.gui_min_cutoff))
        self.tk_vars[self.gui_speed_coefficient] = tk.StringVar(value=str(self.config.gui_speed_coefficient))

        min_v, max_v = 0, 100
        slider_length = 160
        value_label_var = tk.StringVar(value=str(intensity.get()))
        self._value_label_var = value_label_var

        def sync(*_args):
            value_label_var.set(str(int(round(float(intensity.get())))))

        def bump(delta):
            next_val = int(round(float(intensity.get()))) + delta
            next_val = max(min_v, min(max_v, next_val))
            intensity.set(next_val)

        smooth_lbl = ttk.Label(parent, text=tr("oneeuro.smoothing_intensity"))
        smooth_lbl.grid(row=0, column=0, sticky="w", padx=8, pady=2)
        attach_tooltip(smooth_lbl, tr("oneeuro.smoothing_intensity_tip"))
        ttk.Scale(
            parent,
            from_=min_v,
            to=max_v,
            variable=intensity,
            orient="horizontal",
            length=slider_length,
        ).grid(row=0, column=1, sticky="w", padx=8, pady=2)
        ttk.Button(parent, text="-", width=2, command=lambda: bump(-1)).grid(
            row=0, column=2, sticky="w", padx=(4, 2), pady=2
        )
        ttk.Label(parent, textvariable=value_label_var, width=6, anchor="center").grid(
            row=0, column=3, sticky="w", padx=2, pady=2
        )
        ttk.Button(parent, text="+", width=2, command=lambda: bump(1)).grid(
            row=0, column=4, sticky="w", padx=(2, 8), pady=2
        )
        intensity.trace_add("write", sync)

    def build_advanced(self, parent):
        manual_var = self.tk_vars[self.gui_one_euro_manual]
        manual_cb = ttk.Checkbutton(parent, text=tr("oneeuro.manual_override"), variable=manual_var)
        manual_cb.grid(row=0, column=0, columnspan=2, sticky="w", padx=8, pady=2)
        attach_tooltip(manual_cb, tr("oneeuro.manual_override_tip"))

        parent.columnconfigure((0, 1), weight=1, uniform="filter")
        entries = []
        for column, (label, key) in enumerate(
            (
                ("oneeuro.min_cutoff", self.gui_min_cutoff),
                ("oneeuro.speed_coefficient", self.gui_speed_coefficient),
            )
        ):
            field = ttk.Frame(parent)
            field.grid(row=1, column=column, sticky="w", padx=8, pady=2)
            ttk.Label(field, text=tr(label)).pack(side="left", padx=(0, 10))
            entry = ttk.Entry(field, textvariable=self.tk_vars[key], width=12)
            entry.pack(side="left")
            entries.append(entry)

        def sync_state(*_args):
            state = "normal" if manual_var.get() else "disabled"
            for entry in entries:
                entry.configure(state=state)

        manual_var.trace_add("write", sync_state)
        sync_state()

    def validate(self, values, raise_exception=False):
        """With the override on, the typed filter values are saved as they
        are. Without it they follow the slider: a slider move (or turning the
        override off) is expanded into the two derived values, and the boxes
        show what is in use."""
        manual = bool(values[self.gui_one_euro_manual])
        if not manual:
            # The boxes are read-only here: never let stale text fail validation.
            values = {
                **values,
                self.gui_min_cutoff: self.config.gui_min_cutoff,
                self.gui_speed_coefficient: self.config.gui_speed_coefficient,
            }
        result = super().validate(values, raise_exception=raise_exception)
        if manual or result.changes is None:
            return result
        min_cutoff, beta = self.config.gui_min_cutoff, self.config.gui_speed_coefficient
        if "gui_smoothing_intensity" in result.changes or "gui_one_euro_manual" in result.changes:
            intensity = result.changes.get("gui_smoothing_intensity", self.config.gui_smoothing_intensity)
            min_cutoff, beta = _derive_one_euro_params(intensity)
            if self.config.gui_min_cutoff != min_cutoff:
                result.changes["gui_min_cutoff"] = min_cutoff
            if self.config.gui_speed_coefficient != beta:
                result.changes["gui_speed_coefficient"] = beta
        for key, value in ((self.gui_min_cutoff, min_cutoff), (self.gui_speed_coefficient, beta)):
            var = self.tk_vars.get(key)
            if var is not None and var.get() != value:
                var.set(value)
        return result
