// The choice of where the eyes go, one for both settings pages, and the smoothing filter behind the slider
// (settings/modules/osc_settings_module.py, settings/modules/one_euro_settings_module.py)
#pragma once
#include <string>
#include <utility>

#include "ui/settings_common.hpp"

namespace etvr::settings {

enum class OutputMode { PyVrcft, Native, VrcftV1, VrcftV2 };
OutputMode output_mode(SettingsForm& form);
// Only one mode's settings can be on
void set_output_mode(SettingsForm& form, OutputMode mode);
// A radio button for one of them
void output_radio(cui_ctx* ctx, SettingsForm& form, OutputMode mode, ui::Text label, ui::Text tooltip);

// Smoothing intensity 0 to 100 as the One Euro filter's gui_min_cutoff and gui_speed_coefficient
std::pair<std::string, std::string> one_euro_params(int intensity);
// Stores them for the intensity in the form
void derive_one_euro(SettingsForm& form);

}  // namespace etvr::settings
