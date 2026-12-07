from settings.modules.base_module import BaseSettingsModule, BaseValidationModel
import tkinter as tk
from tkinter import ttk

from localization import tr


class AdvancedTrackingAlgoSettingsValidationModel(BaseValidationModel):
    gui_thresh_add: int
    gui_pupil_dilation: bool


class AdvancedTrackingAlgoSettingsModule(BaseSettingsModule):
    def __init__(self, config, widget_id, **kwargs):
        super().__init__(config=config, widget_id=widget_id, **kwargs)
        self.validation_model = AdvancedTrackingAlgoSettingsValidationModel

        self.gui_thresh_add = f"-THRESHADD{widget_id}-"
        self.gui_pupil_dilation = f"-EBPD{widget_id}-"

    def _add_slider_with_controls(self, parent, row, label, var, min_v, max_v):
        slider_length = 160
        value_label_var = tk.StringVar(value=str(int(var.get())))

        def sync(*_args):
            value_label_var.set(str(int(round(float(var.get())))))

        def bump(delta):
            next_val = int(round(float(var.get()))) + delta
            next_val = max(min_v, min(max_v, next_val))
            var.set(next_val)

        ttk.Label(parent, text=label).grid(row=row, column=0, sticky="w", padx=8, pady=2)
        ttk.Scale(
            parent,
            from_=min_v,
            to=max_v,
            variable=var,
            orient="horizontal",
            length=slider_length,
        ).grid(row=row, column=1, sticky="w", padx=8, pady=2)
        ttk.Button(parent, text="-", width=2, command=lambda: bump(-1)).grid(
            row=row, column=2, sticky="w", padx=(4, 2), pady=2
        )
        ttk.Label(parent, textvariable=value_label_var, width=6, anchor="center").grid(
            row=row, column=3, sticky="w", padx=2, pady=2
        )
        ttk.Button(parent, text="+", width=2, command=lambda: bump(1)).grid(
            row=row, column=4, sticky="w", padx=(2, 8), pady=2
        )
        var.trace_add("write", sync)

    def build(self, parent):
        dilation_var = tk.BooleanVar(value=self.config.gui_pupil_dilation)
        self.tk_vars[self.gui_pupil_dilation] = dilation_var
        ttk.Checkbutton(parent, text=tr("algo_advanced.ellipse_pupil_dilation"), variable=dilation_var).grid(
            row=0, column=0, columnspan=5, sticky="w", padx=8, pady=2
        )

        thresh_var = tk.IntVar(value=int(self.config.gui_thresh_add))
        self.tk_vars[self.gui_thresh_add] = thresh_var
        self._add_slider_with_controls(parent, 1, tr("algo_advanced.ransac_thresh_add"), thresh_var, 1, 50)
