#include <algorithm>
#include <initializer_list>
#include <regex>
#include <stdexcept>

#include "ui/settings_outputs.hpp"
#include "ui/settings_page.hpp"
#include "ui/widgets.hpp"

namespace etvr {

using settings::OutputMode;

namespace {

// Host name, IPv4 or IPv6 literal
Json parse_host(const std::string& typed) {
    static const std::regex host(R"(\s*([A-Za-z0-9._:-]{1,253})\s*)");
    std::smatch match;
    if (!std::regex_match(typed, match, host)) throw std::invalid_argument("OSC address must be a host name or IP address");
    return match[1].str();
}

// The filter values are kept as the text that was typed
settings::Parse number_text(bool zero_allowed, const char* reason) {
    return [zero_allowed, reason](const std::string& typed) -> Json {
        const double value = settings::parse_float(typed);
        if (value < 0 || (value == 0 && !zero_allowed)) throw std::invalid_argument(reason);
        const size_t first = typed.find_first_not_of(" \t"), last = typed.find_last_not_of(" \t");
        return typed.substr(first, last - first + 1);
    };
}

constexpr float kNumberWidth = 90, kPortWidth = 80;

}  // namespace

SettingsAdvancedPage::SettingsAdvancedPage(AppContext app, settings::Restart restart)
    : AdvancedPage(app, SettingsPage::kId, "settings_base.advanced_page_title", std::move(restart)) {}

void SettingsAdvancedPage::content(cui_ctx* ctx) {
    general(ctx);
    smoothing(ctx);
    osc(ctx);
    osc_addresses(ctx);
}

void SettingsAdvancedPage::general(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("settings_base.section_general"));
    const auto body = settings::body(ctx, 12);
    {
        // The left and right eye's options are pairs
        const auto grid = settings::check_columns(
            ctx, {tr("settings_general.flip_x_left"), tr("settings_general.flip_x_right"), tr("settings_general.flip_y"),
                  tr("settings_general.use_overlay_cal"), tr("settings_general.force_left_dominant"),
                  tr("settings_general.force_right_dominant"), tr("settings_general.outer_falloff"), tr("settings_general.background_mode"),
                  tr("settings_general.gpu_drawing")});
        const auto check = [&](const char* key, const char* label, const char* tip) { form_.checkbox(ctx, key, tr(label), {.tooltip = tr(tip)}); };
        check("gui_flip_x_axis_left", "settings_general.flip_x_left", "settings_general.flip_x_left_tip");
        check("gui_flip_x_axis_right", "settings_general.flip_x_right", "settings_general.flip_x_right_tip");
        check("gui_flip_y_axis", "settings_general.flip_y", "settings_general.flip_y_tip");
        check("gui_use_overlay_cal", "settings_general.use_overlay_cal", "settings_general.use_overlay_cal_tip");
        check("gui_left_eye_dominant", "settings_general.force_left_dominant", "settings_general.force_left_dominant_tip");
        check("gui_right_eye_dominant", "settings_general.force_right_dominant", "settings_general.force_right_dominant_tip");
        check("gui_outer_side_falloff", "settings_general.outer_falloff", "settings_general.outer_falloff_tip");
        check("gui_background_mode", "settings_general.background_mode", "settings_general.background_mode_tip");
        bool gpu = app_.config.get()->settings.gui_gpu_drawing;
        if (ui::checkbox(ctx, tr("settings_general.gpu_drawing"), gpu,
                         {.id = "gui_gpu_drawing", .tooltip = tr("settings_general.gpu_drawing_tip")}))
            settings::change_and_restart(app_, "gui_gpu_drawing", gpu, "settings_general.gpu_drawing_restart_title",
                                         "settings_general.gpu_drawing_restart_note", restart_);
    }
    const auto row = ui::row(ctx, {.gap = 12});
    ui::text(ctx, tr("settings_general.eye_diff_threshold"), {.tooltip = tr("settings_general.eye_diff_threshold_tip")});
    form_.entry(ctx, "gui_eye_dominant_diff_thresh", settings::parse_float, {.width = CUI_PX(kNumberWidth)});
}

void SettingsAdvancedPage::smoothing(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("settings_base.section_oneeuro"));
    const auto body = settings::body(ctx, 12);
    const char* const kManual = "gui_one_euro_manual";
    if (form_.checkbox(ctx, kManual, tr("oneeuro.manual_override"), {.tooltip = tr("oneeuro.manual_override_tip")}) &&
        !form_.get<bool>(kManual))
        settings::derive_one_euro(form_);

    const bool manual = form_.get<bool>(kManual);
    const auto grid = settings::columns(ctx, settings::widest(ctx, {tr("oneeuro.min_cutoff"), tr("oneeuro.speed_coefficient")}) + kNumberWidth + 12);
    const auto field = [&](const char* key, const char* label, const settings::Parse& parse) {
        const auto row = ui::row(ctx, {.gap = 12});
        ui::text(ctx, tr(label));
        form_.entry(ctx, key, parse, {.enabled = manual, .width = CUI_PX(kNumberWidth)});
    };
    field("gui_min_cutoff", "oneeuro.min_cutoff", number_text(false, "Min cutoff must be above 0"));
    field("gui_speed_coefficient", "oneeuro.speed_coefficient", number_text(true, "Speed coefficient must be 0 or more"));
}

void SettingsAdvancedPage::osc(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("settings_base.section_osc"));
    const auto body = settings::body(ctx, 12);
    const auto grid = settings::columns(ctx);
    {
        // One choice with the outputs on the main page
        const auto row = ui::row(ctx, {.gap = 12});
        ui::text(ctx, tr("osc.other_outputs"));
        settings::output_radio(ctx, form_, OutputMode::Native, tr("osc.mode_native"), tr("osc.mode_native_tip"));
    }
    form_.checkbox(ctx, "gui_osc_oscquery", tr("osc.oscquery"), {.tooltip = tr("osc.oscquery_tip")});
}

void SettingsAdvancedPage::osc_addresses(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("settings_base.section_osc_advanced"));
    const auto body = settings::body(ctx, 12);
    struct Field {
        const char *key, *label;
        settings::Parse parse;
    };
    const auto fields = [&](std::initializer_list<Field> list, bool fill) {
        float labels = 0;
        for (const Field& f : list) labels = std::max(labels, settings::widest(ctx, {tr(f.label)}));
        const cui_size width = fill ? CUI_FILL : CUI_FIT;
        const auto column = ui::column(ctx, {.width = width, .gap = 8});
        for (const Field& f : list) {
            const auto line = ui::row(ctx, {.width = width, .gap = 10});
            ui::text(ctx, tr(f.label), {.nowrap = true, .width = CUI_PX(labels)});
            form_.entry(ctx, f.key, f.parse, {.width = fill ? CUI_FILL : CUI_PX(kPortWidth)});
        }
    };
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 16});
    fields({{"gui_osc_address", "osc_advanced.address", parse_host},
            {"gui_osc_recenter_address", "osc_advanced.recenter_address", settings::parse_text},
            {"gui_osc_recalibrate_address", "osc_advanced.recalibrate_address", settings::parse_text}},
           true);
    fields({{"gui_osc_port", "osc_advanced.port", settings::parse_port},
            {"gui_osc_receiver_port", "osc_advanced.receiver_port", settings::parse_port},
            {"gui_babble_port", "osc_advanced.babble_port", settings::parse_port}},
           false);
}

}  // namespace etvr
