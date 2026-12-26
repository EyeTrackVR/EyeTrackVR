#include "ui/settings_page.hpp"

#include "ui/settings_advanced_page.hpp"
#include "ui/settings_outputs.hpp"
#include "ui/update_dialog.hpp"
#include "ui/widgets.hpp"

namespace etvr {

using settings::OutputMode;

namespace {

const char* babble_status_key(BabbleState state) {
    switch (state) {
        case BabbleState::Waiting: return "osc.babble_waiting";
        case BabbleState::Receiving: return "osc.babble_receiving";
        case BabbleState::Blocked: return "osc.babble_blocked";
        case BabbleState::Off: break;
    }
    return nullptr;
}

}  // namespace

SettingsPage::SettingsPage(AppContext app, const OscManager& osc, SettingsAdvancedPage& advanced)
    : app_(app), osc_(osc), advanced_(advanced), form_(app.config) {}

PageStyle SettingsPage::style() const {
    const auto config = app_.config.get();
    const bool live = config->settings.gui_pyvrcft && config->settings.gui_babble;
    return {.icon = icons::kSettings, .refresh_hz = live ? 2.0f : 0.0f};
}

void SettingsPage::frame(cui_ctx* ctx) {
    const auto page = settings::page(ctx, "settings");
    general(ctx);
    output(ctx);
    if (advanced_.foveation()) {
        const auto box = settings::section(ctx, tr("preferences.foveation"), 12);
        form_.checkbox(ctx, "gui_foveation_gaze", tr("dfr.support"), {.tooltip = tr("dfr.support_tip")});
        if (form_.get<bool>("gui_foveation_gaze")) settings::hint(ctx, tr("preferences.game_hint"));
    }
    updates(ctx);
}

void SettingsPage::bottom_row(cui_ctx* ctx) { advanced_.open_button(ctx); }

void SettingsPage::general(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("preferences.app"));
    const auto config = app_.config.get();
    const bool small = settings::short_window(ctx);
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 20});
        {
            const auto& tip = tr("settings_general.language_tip");
            const auto option = settings::option(ctx, tr("settings_general.language"), tip, small);
            std::vector<std::string> names;
            int index = -1;
            std::string current = config->settings.gui_language;
            if (current.empty()) current = "en";
            for (const auto& language : languages_) {
                if (language.code == current) index = static_cast<int>(names.size());
                names.push_back(language.native_name);
            }
            if (ui::select(ctx, "language", names, index, {.placeholder = current, .tooltip = tip})) {
                form_.flush();
                settings::change_and_restart(app_, {{"gui_language", languages_[static_cast<size_t>(index)].code}},
                                             "settings_general.language_restart_title", "settings_general.language_restart_note", advanced_.restart());
            }
        }
        const auto& tip = tr("preferences.theme_tip");
        const auto option = settings::option(ctx, tr("preferences.theme"), tip, small);
        int theme = config->settings.gui_light_mode ? 1 : 0;
        if (ui::select(ctx, "theme", {tr("preferences.dark"), tr("preferences.light")}, theme, {.tooltip = tip})) {
            form_.flush();
            settings::change_and_restart(app_, {{"gui_light_mode", theme == 1}}, "settings_general.light_mode_restart_title",
                                         "settings_general.light_mode_restart_note", advanced_.restart());
        }
    }
    if (advanced_.steamvr())
        form_.checkbox(ctx, "gui_openvr_autostart", tr("settings_general.start_stop_steamvr"),
                       {.tooltip = tr("settings_general.start_stop_steamvr_tip")});
}

void SettingsPage::output(cui_ctx* ctx) {
    const auto box = settings::section(ctx, "VRChat", 12);
    OutputMode mode = settings::output_mode(form_);
    const auto tip = [&]() -> const std::string& {
        switch (mode) {
            case OutputMode::PyVrcft: return tr("preferences.direct_hint");
            case OutputMode::VrcftV2: return tr("osc.mode_vrcft_tip");
            case OutputMode::Native: return tr("osc.mode_native_tip");
            case OutputMode::VrcftV1: return tr("preferences.legacy");
            default: return tr("preferences.no_output");
        }
    };
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 20});
        {
            const auto option = settings::option(ctx, tr("preferences.output"), tip(), true);
            const std::vector<std::string> names{tr("osc.mode_pyvrcft"), tr("osc.mode_vrcft"), tr("osc.mode_native")};
            int index = static_cast<int>(mode);
            if (index >= static_cast<int>(names.size())) index = -1;
            if (ui::select(ctx, "output", names, index, {.placeholder = tip(), .tooltip = tip()})) {
                form_.flush();
                mode = static_cast<OutputMode>(index);
                settings::set_output_mode(app_.config, mode);
            }
        }
        const auto cell = ui::column(ctx, {.width = CUI_FILL});
        if (mode == OutputMode::PyVrcft)
            form_.checkbox(ctx, "gui_babble", tr("osc.babble"), {.tooltip = tr("osc.babble_tip")});
        else if (mode == OutputMode::VrcftV2 &&
                 ui::button(ctx, tr("preferences.module"), {.icon = CUI_ICON_SLIDERS_HORIZONTAL, .id = "module"}))
            advanced_.open(SettingsAdvancedPage::Group::Connection);
    }
    if (!settings::short_window(ctx)) settings::hint(ctx, tip());
    if (mode == OutputMode::PyVrcft && form_.get<bool>("gui_babble"))
        if (const char* key = babble_status_key(osc_.babble_state()))
            settings::hint(ctx, tr(key, {{"port", std::to_string(app_.config.get()->settings.gui_babble_port)}}));
}

void SettingsPage::updates(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("preferences.updates"), 12);
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = settings::short_window(ctx) ? 20.0f : 36.0f, .wrap = true});
    form_.checkbox(ctx, "gui_update_check", tr("preferences.check_start"), {.tooltip = tr("settings_general.check_updates_tip")});
    form_.checkbox(ctx, "gui_update_beta", tr("settings_general.update_beta"), {.tooltip = tr("settings_general.update_beta_tip")});
    ui::spacer(ctx);
    if (ui::button(ctx, tr("settings_general.check_now"), {.icon = CUI_ICON_REFRESH_CW, .id = "check now"})) {
        form_.flush();
        update_dialog::check_now();
    }
}

void SettingsAdvancedPage::application(cui_ctx* ctx) {
    if (steamvr_)
        form_.checkbox(ctx, "gui_vr_dashboard", tr("settings_general.vr_dashboard"), {.tooltip = tr("settings_general.vr_dashboard_tip")});
    form_.checkbox(ctx, "gui_background_mode", tr("settings_general.background_mode"), {.tooltip = tr("settings_general.background_mode_tip")});
    bool gpu = app_.config.get()->settings.gui_gpu_drawing;
    if (ui::checkbox(ctx, tr("settings_general.gpu_drawing"), gpu, {.id = "gui_gpu_drawing", .tooltip = tr("settings_general.gpu_drawing_tip")})) {
        form_.flush();
        settings::change_and_restart(app_, {{"gui_gpu_drawing", gpu}}, "settings_general.gpu_drawing_restart_title",
                                     "settings_general.gpu_drawing_restart_note", restart_);
    }
    if (next_selected(app_.config.get()->settings))
        form_.checkbox(ctx, "gui_NEXT_smartcal_recording", tr("algo_tracking.next_smartcal_recording"),
                       {.tooltip = tr("algo_tracking.next_smartcal_recording_tip")});
    ui::separator(ctx);
    if (ui::button(ctx, tr("tracking.delete_config_btn"), {.look = ui::Look::Danger, .id = "clear"})) {
        form_.flush();
        settings::clear_settings(app_, restart_);
    }
}

}  // namespace etvr
