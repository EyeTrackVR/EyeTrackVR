#include "ui/settings_outputs.hpp"

#include <algorithm>
#include <cmath>

#include <fmt/format.h>

namespace etvr::settings {

OutputMode output_mode(SettingsForm& form) {
    if (form.get<bool>("gui_pyvrcft")) return OutputMode::PyVrcft;
    if (form.get<bool>("gui_vrc_native")) return OutputMode::Native;
    if (form.get<bool>("gui_osc_vrcft_v1")) return OutputMode::VrcftV1;
    return OutputMode::VrcftV2;
}

void set_output_mode(SettingsForm& form, OutputMode mode) {
    form.set("gui_vrc_native", mode == OutputMode::Native);
    form.set("gui_use_module", mode == OutputMode::VrcftV1 || mode == OutputMode::VrcftV2);
    form.set("gui_osc_vrcft_v1", mode == OutputMode::VrcftV1);
    form.set("gui_osc_vrcft_v2", mode == OutputMode::VrcftV2);
    form.set("gui_pyvrcft", mode == OutputMode::PyVrcft);
}

void output_radio(cui_ctx* ctx, SettingsForm& form, OutputMode mode, ui::Text label, ui::Text tooltip) {
    int chosen = static_cast<int>(output_mode(form));
    if (ui::radio(ctx, label, chosen, static_cast<int>(mode), {.id = "output", .tooltip = tooltip})) set_output_mode(form, mode);
}

std::pair<std::string, std::string> one_euro_params(int intensity) {
    // Picked so that an intensity of 70 roughly hits the old defaults
    const double cutoff_log_max = std::log10(0.5), cutoff_log_min = std::log10(0.00002);  // at 0 and at 100
    constexpr double kBetaMax = 3.0, kBetaMin = 0.05;
    const double t = std::clamp(intensity, 0, 100) / 100.0;
    const double min_cutoff = std::pow(10.0, cutoff_log_max + t * (cutoff_log_min - cutoff_log_max));
    const double beta = kBetaMax + t * (kBetaMin - kBetaMax);
    return {fmt::format("{:.6f}", min_cutoff), fmt::format("{:.4f}", beta)};
}

void derive_one_euro(SettingsForm& form) {
    const auto [min_cutoff, beta] = one_euro_params(form.get<int>("gui_smoothing_intensity"));
    form.revert("gui_min_cutoff");
    form.revert("gui_speed_coefficient");
    form.set("gui_min_cutoff", min_cutoff);
    form.set("gui_speed_coefficient", beta);
}

}  // namespace etvr::settings
