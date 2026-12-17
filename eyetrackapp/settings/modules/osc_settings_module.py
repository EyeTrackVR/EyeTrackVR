from pydantic import model_validator

from settings.modules.base_module import BaseSettingsModule, BaseValidationModel
import tkinter as tk
from tkinter import ttk

import ui_theme
from osc import babble_input
from utils.tooltips import attach_tooltip

from localization import tr

# Babble input state -> its text
_BABBLE_STATUS = {
    babble_input.WAITING: "osc.babble_waiting",
    babble_input.RECEIVING: "osc.babble_receiving",
    babble_input.BLOCKED: "osc.babble_blocked",
}


class OSCValidationModel(BaseValidationModel):
    gui_ROSC: bool
    gui_osc_oscquery: bool
    gui_vrc_native: bool
    gui_osc_vrcft_v1: bool
    gui_osc_vrcft_v2: bool
    gui_pyvrcft: bool
    gui_use_module: bool
    gui_babble: bool

    @model_validator(mode="after")
    def check_osc_vrcft_versions(self):
        if self.gui_osc_vrcft_v1 and self.gui_osc_vrcft_v2:
            raise ValueError(tr("osc.err_one_vrcft_version"))
        return self

    @model_validator(mode="after")
    def check_osc_output_mode(self):
        exclusive = [
            self.gui_vrc_native,
            self.gui_osc_vrcft_v1,
            self.gui_osc_vrcft_v2,
            self.gui_pyvrcft,
        ]
        if sum(bool(x) for x in exclusive) > 1:
            raise ValueError(tr("osc.err_output_mode_conflict"))
        return self


class OSCSettingsModule(BaseSettingsModule):
    def __init__(self, config, widget_id, **kwargs):
        super().__init__(config=config, widget_id=widget_id, **kwargs)
        self.validation_model = OSCValidationModel
        self.gui_ROSC = f"-ROSC{widget_id}-"
        self.gui_osc_oscquery = f"-OSCQUERY{widget_id}-"
        self.gui_vrc_native = f"-VRCNATIVE{widget_id}-"
        self.gui_osc_output_mode = f"-OSCOUTMODE{widget_id}-"
        self.gui_osc_vrcft_v1 = f"-OSCVRCFTV1{widget_id}-"
        self.gui_osc_vrcft_v2 = f"-OSCVRCFTV2{widget_id}-"
        self.gui_pyvrcft = f"-OSCPYVRCFT{widget_id}-"
        self.gui_use_module = f"-OSCUSEMODULE{widget_id}-"
        self.gui_babble = f"-OSCBABBLE{widget_id}-"

    def get_values_map(self) -> dict:
        values = {}
        for key, var in self.tk_vars.items():
            if key == self.gui_osc_output_mode:
                continue
            values[key] = var.get()
        mode = self.tk_vars[self.gui_osc_output_mode].get()
        values[self.gui_vrc_native] = mode == "native"
        values[self.gui_use_module] = mode in ("vrcft_v1", "vrcft_v2")
        values[self.gui_osc_vrcft_v1] = mode == "vrcft_v1"
        values[self.gui_osc_vrcft_v2] = mode == "vrcft_v2"
        values[self.gui_pyvrcft] = mode == "pyvrcft"
        return values

    @staticmethod
    def _output_mode_from(settings) -> str:
        if settings.gui_pyvrcft:
            return "pyvrcft"
        if settings.gui_vrc_native:
            return "native"
        if settings.gui_osc_vrcft_v1:
            return "vrcft_v1"
        return "vrcft_v2"

    def apply_external_changes(self, data: dict) -> None:
        super().apply_external_changes(data)
        mode_fields = ("gui_pyvrcft", "gui_vrc_native", "gui_osc_vrcft_v1", "gui_osc_vrcft_v2", "gui_use_module")
        mode_var = self.tk_vars.get(self.gui_osc_output_mode)
        if mode_var is not None and any(field in data for field in mode_fields):
            mode_var.set(self._output_mode_from(self.config))

    def build(self, parent):
        osc_out_initial = self._output_mode_from(self.config)

        osc_bar = ttk.Frame(parent)
        osc_bar.grid(row=0, column=0, sticky="w", pady=2)
        mode_var = tk.StringVar(value=osc_out_initial)
        self.tk_vars[self.gui_osc_output_mode] = mode_var
        # VRC Native is the same choice, under Advanced (build_advanced)
        pyvrcft_rb = ttk.Radiobutton(osc_bar, text=tr("osc.mode_pyvrcft"), variable=mode_var, value="pyvrcft")
        pyvrcft_rb.pack(side="left", padx=(8, 4))
        attach_tooltip(pyvrcft_rb, tr("osc.mode_pyvrcft_tip"))
        # Through the ETVR module in the VRCFaceTracking app, for people who run it for their mouth
        vrcft_rb = ttk.Radiobutton(osc_bar, text=tr("osc.mode_vrcft"), variable=mode_var, value="vrcft_v2")
        vrcft_rb.pack(side="left", padx=4)
        attach_tooltip(vrcft_rb, tr("osc.mode_vrcft_tip"))

        ros_var = tk.BooleanVar(value=bool(self.config.gui_ROSC))
        self.tk_vars[self.gui_ROSC] = ros_var
        receive_cb = ttk.Checkbutton(osc_bar, text=tr("osc.receive"), variable=ros_var)
        receive_cb.pack(side="left", padx=(24, 8))
        attach_tooltip(receive_cb, tr("osc.receive_tip"))

        babble_bar = ttk.Frame(parent)
        babble_bar.grid(row=1, column=0, sticky="w", pady=2)
        babble_var = tk.BooleanVar(value=bool(self.config.gui_babble))
        self.tk_vars[self.gui_babble] = babble_var
        babble_cb = ttk.Checkbutton(babble_bar, text=tr("osc.babble"), variable=babble_var)
        babble_cb.pack(side="left", padx=8)
        attach_tooltip(babble_cb, tr("osc.babble_tip"))
        status = ttk.Label(babble_bar, foreground=ui_theme.color("muted"))
        status.pack(side="left", padx=8)

        def sync_mode(*_args):
            # Only the pyVRCFT output can send a mouth
            babble_cb.configure(state="normal" if mode_var.get() == "pyvrcft" else "disabled")

        def sync_status():
            if status.winfo_ismapped():
                key = _BABBLE_STATUS.get(babble_input.status())
                status.configure(text=tr(key, port=self.config.gui_babble_port) if key else "")
            status.after(500, sync_status)

        mode_var.trace_add("write", sync_mode)
        sync_mode()
        sync_status()

    def build_advanced(self, parent):
        # The other output mode: one choice with pyVRCFT (same variable)
        mode_var = self.tk_vars[self.gui_osc_output_mode]
        parent.columnconfigure((0, 1), weight=1, uniform="outputs")
        row = ttk.Frame(parent)
        row.grid(row=0, column=0, sticky="w", padx=8, pady=2)
        ttk.Label(row, text=tr("osc.other_outputs")).pack(side="left", padx=(0, 8))
        native_rb = ttk.Radiobutton(row, text=tr("osc.mode_native"), variable=mode_var, value="native")
        native_rb.pack(side="left", padx=4)
        attach_tooltip(native_rb, tr("osc.mode_native_tip"))

        # On by default; off to receive on the fixed Receiver Port (Advanced OSC)
        oscquery_var = tk.BooleanVar(value=bool(getattr(self.config, "gui_osc_oscquery", True)))
        self.tk_vars[self.gui_osc_oscquery] = oscquery_var
        oscquery_cb = ttk.Checkbutton(parent, text=tr("osc.oscquery"), variable=oscquery_var)
        oscquery_cb.grid(row=0, column=1, sticky="w", padx=8, pady=2)
        attach_tooltip(oscquery_cb, tr("osc.oscquery_tip"))
