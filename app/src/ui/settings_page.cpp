#include "ui/settings_page.hpp"

#include <algorithm>
#include <cmath>

#include "ui/dialogs.hpp"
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

SettingsPage::SettingsPage(AppContext app, const OscManager& osc, DfrController& dfr, SettingsPageDeps deps)
    : app_(app),
      osc_(osc),
      restart_(deps.restart ? std::move(deps.restart) : settings::restart_with(app.navigator)),
      foveation_(deps.foveation),
      form_(app.config),
      dfr_(
          dfr, app.config, [this] { return form_.get<bool>("gui_foveation_gaze"); },
          [this] {
              form_.set("gui_foveation_gaze", true);
              form_.flush();
          },
          std::move(deps.dfr)) {}

PageStyle SettingsPage::style() const {
    const Settings& now = app_.config.get()->settings;
    const bool live = now.gui_babble || (foveation_ && now.gui_foveation_gaze);
    return {.icon = icons::kSettings, .refresh_hz = live ? 2.0f : 0.0f};
}

void SettingsPage::on_show() {
    // Settings without an output, or with several, become the one that is shown
    settings::set_output_mode(form_, settings::output_mode(form_));
}

void SettingsPage::frame(cui_ctx* ctx) {
    const auto page = settings::page(ctx, "settings");
    general(ctx);
    smoothing(ctx);
    osc(ctx);
    if (foveation_) foveation(ctx);
}

void SettingsPage::bottom_row(cui_ctx* ctx) { settings::bottom_buttons(ctx, app_, SettingsAdvancedPage::kId, restart_); }

void SettingsPage::general(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("settings_base.section_general"));
    const auto body = settings::body(ctx, 12);
    const auto grid = settings::check_columns(
        ctx, {tr("settings_general.start_stop_steamvr"), tr("settings_general.use_gpu"), tr("settings_general.vr_dashboard"),
              tr("settings_general.check_updates"), tr("settings_general.light_mode"), tr("settings_general.update_beta")});
    const auto check = [&](const char* key, const char* label, const char* tip) { form_.checkbox(ctx, key, tr(label), {.tooltip = tr(tip)}); };
    check("gui_openvr_autostart", "settings_general.start_stop_steamvr", "settings_general.start_stop_steamvr_tip");
    check("gui_use_gpu", "settings_general.use_gpu", "settings_general.use_gpu_tip");
    check("gui_vr_dashboard", "settings_general.vr_dashboard", "settings_general.vr_dashboard_tip");
    check("gui_update_check", "settings_general.check_updates", "settings_general.check_updates_tip");
    bool light = app_.config.get()->settings.gui_light_mode;
    if (ui::checkbox(ctx, tr("settings_general.light_mode"), light, {.id = "gui_light_mode", .tooltip = tr("settings_general.light_mode_tip")}))
        settings::change_and_restart(app_, "gui_light_mode", light, "settings_general.light_mode_restart_title",
                                     "settings_general.light_mode_restart_note", restart_);
    check("gui_update_beta", "settings_general.update_beta", "settings_general.update_beta_tip");
    language(ctx);
    const auto cell = ui::row(ctx);
    if (ui::button(ctx, tr("settings_general.check_now"), {.id = "check now", .tooltip = tr("settings_general.check_now_tip")})) {
        form_.flush();  // the beta tick may be newer than the last save
        update_dialog::check_now();
    }
}

void SettingsPage::language(cui_ctx* ctx) {
    const auto row = ui::row(ctx, {.gap = 12});
    ui::text(ctx, tr("settings_general.language"), {.tooltip = tr("settings_general.language_tip")});
    std::vector<std::string> names;
    int index = -1;
    std::string current = app_.config.get()->settings.gui_language;
    if (current.empty()) current = "en";
    for (const auto& language : languages_) {
        if (language.code == current) index = static_cast<int>(names.size());
        names.push_back(language.native_name);
    }
    if (ui::select(ctx, "language", names, index,
                   {.placeholder = current, .width = CUI_PX(180), .tooltip = tr("settings_general.language_tip")}))
        settings::change_and_restart(app_, "gui_language", languages_[static_cast<size_t>(index)].code,
                                     "settings_general.language_restart_title", "settings_general.language_restart_note", restart_);
}

void SettingsPage::smoothing(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("settings_base.section_oneeuro"));
    const auto body = settings::body(ctx, 12);
    const auto width = ui::column(ctx, {.width = CUI_FILL, .max_width = 560});
    float intensity = static_cast<float>(form_.get<int>("gui_smoothing_intensity"));
    if (!settings::stepper(ctx, "intensity", tr("oneeuro.smoothing_intensity"), intensity, 0, 100,
                           {.tooltip = tr("oneeuro.smoothing_intensity_tip")}))
        return;
    form_.set("gui_smoothing_intensity", static_cast<int>(std::lround(intensity)));
    // With the override on, the typed filter values stay as they are
    if (!form_.get<bool>("gui_one_euro_manual")) settings::derive_one_euro(form_);
}

void SettingsPage::osc(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("settings_base.section_osc"));
    const auto body = settings::body(ctx, 12);
    {
        // VRC Native is the same choice, on the Advanced page
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 20, .wrap = true});
        settings::output_radio(ctx, form_, OutputMode::PyVrcft, tr("osc.mode_pyvrcft"), tr("osc.mode_pyvrcft_tip"));
        settings::output_radio(ctx, form_, OutputMode::VrcftV2, tr("osc.mode_vrcft"), tr("osc.mode_vrcft_tip"));
        ui::gap(ctx, 4);
        form_.checkbox(ctx, "gui_ROSC", tr("osc.receive"), {.tooltip = tr("osc.receive_tip")});
    }
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 16, .wrap = true});
    // Only the pyVRCFT output can send a mouth
    const bool can_send = settings::output_mode(form_) == OutputMode::PyVrcft;
    form_.checkbox(ctx, "gui_babble", tr("osc.babble"), {.enabled = can_send, .tooltip = tr("osc.babble_tip")});
    if (const char* key = babble_status_key(osc_.babble_state()))
        ui::muted(ctx, tr(key, {{"port", std::to_string(app_.config.get()->settings.gui_babble_port)}}));
}

void SettingsPage::foveation(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("dfr.section"));
    const auto body = settings::body(ctx, 12);
    form_.checkbox(ctx, "gui_foveation_gaze", tr("dfr.support"), {.tooltip = tr("dfr.support_tip")});
    if (form_.get<bool>("gui_foveation_gaze")) dfr_.frame(ctx);
}

}  // namespace etvr
