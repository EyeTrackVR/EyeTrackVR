#include "ui/settings_advanced_page.hpp"

#include <algorithm>
#include <cmath>

#include "core/clock.hpp"
#include "core/runtime_state.hpp"
#include "next/next_eye_coupling.hpp"
#include "ui/eyelid_tuning.hpp"

namespace etvr {
namespace {

constexpr float kEntryWidth = 90;
constexpr double kRedoFlashS = 1.2;

}  // namespace

using settings::SettingsForm;

void SettingsAdvancedPage::recalibrate(cui_ctx* ctx) {
    const double left = redo_until_ - now_s();
    const bool restarting = left > 0;
    if (restarting) cui_request_wakeup(ctx, static_cast<float>(left) + 0.01f);
    if (!ui::button(ctx, tr(restarting ? "algo_blink.restarting" : "algo_blink.redo_eyelid_calib"),
                    {.enabled = !restarting, .id = "redo", .tooltip = tr("algo_blink.redo_eyelid_calib_tip")}))
        return;
    redo_until_ = now_s() + kRedoFlashS;
    app_.config.edit(
        [](Config& config) {
            for (CameraConfig* eye : {&config.left_eye, &config.right_eye, &config.bsb2e}) {
                eye->leap_calib_request_seq++;  // LEAP starts its sampling again on the next frame
                eye->leap_calibrated = false;
                eye->leap_calibration_percentile_90 = 0;
                eye->leap_calibration_percentile_2 = 0;
            }
        },
        true);
}

namespace {

struct LidFields {
    const char *close, *widen;
    double Settings::*close_field;
    double Settings::*widen_field;
};
constexpr LidFields kLeftLid{"leap_lid_close_threshold_left", "leap_lid_widen_threshold_left", &Settings::leap_lid_close_threshold_left,
                             &Settings::leap_lid_widen_threshold_left};
constexpr LidFields kRightLid{"leap_lid_close_threshold_right", "leap_lid_widen_threshold_right",
                              &Settings::leap_lid_close_threshold_right, &Settings::leap_lid_widen_threshold_right};

// Into the configuration at once, so that the eyelids answer while the user tunes
void set_lid(SettingsForm& form, const char* key, double Settings::*field, double value) {
    form.set_live(key, value, [&](Settings& settings) { settings.*field = value; });
}

void lid_entry(cui_ctx* ctx, SettingsForm& form, const char* key, double Settings::*field, const char* label, const char* tip) {
    const auto id = ui::id_scope(ctx, key);
    const auto row = ui::field(ctx, tr(label), {.tooltip = tr(tip)});
    form.entry(ctx, key, settings::parse_float, {.width = CUI_PX(64)},
               {.live = [field](Settings& settings, const Json& value) { settings.*field = value.get<double>(); }, .format = "%.2f"});
    const auto bump = [&](double by) { set_lid(form, key, field, std::round((form.get<double>(key) + by) * 100) / 100); };
    const auto buttons = ui::row(ctx, {.gap = 4});
    if (ui::icon_button(ctx, "less", CUI_ICON_MINUS, {.small = true})) bump(-0.05);
    if (ui::icon_button(ctx, "more", CUI_ICON_PLUS, {.small = true})) bump(0.05);
}

}  // namespace

void SettingsAdvancedPage::eyelid_column(cui_ctx* ctx, EyeId eye) {
    const auto id = ui::id_scope(ctx, static_cast<int>(eye));
    const LidFields& lid = eye == EyeId::Left ? kLeftLid : kRightLid;
    const auto column = ui::column(ctx, {.width = CUI_FILL, .gap = settings::short_window(ctx) ? 6.0f : 10.0f});
    ui::text(ctx, tr(eye == EyeId::Left ? "algo_blink.left_eye" : "algo_blink.right_eye"), {.bold = true});
    lid_entry(ctx, form_, lid.close, lid.close_field, "algo_blink.blink_point", "algo_blink.blink_point_tip");
    lid_entry(ctx, form_, lid.widen, lid.widen_field, "algo_blink.wide_eye_point", "algo_blink.wide_eye_point_tip");
    LidPoints points{form_.get<double>(lid.close), form_.get<double>(lid.widen)};
    if (eyelid_bar(ctx, "bar", points, runtime_state::get_value(eye == EyeId::Left ? "raw_lid_1" : "raw_lid_0"),
                   next_selected(app_.config.get()->settings))) {
        set_lid(form_, lid.close, lid.close_field, points.close);
        set_lid(form_, lid.widen, lid.widen_field, points.widen);
    }
}

void SettingsAdvancedPage::eyelids(cui_ctx* ctx) {
    const bool next = next_selected(app_.config.get()->settings);
    const bool small = settings::short_window(ctx);
    if (next) {
        const float width = settings::widest(ctx, {tr("algo_tracking.next_lid_sync"), tr("algo_tracking.next_brow_sync")});
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 20});
        for (const auto& [key, label, tip] :
             {std::array{"gui_NEXT_lid_sync", "algo_tracking.next_lid_sync", "algo_tracking.next_lid_sync_tip"},
              std::array{"gui_NEXT_brow_sync", "algo_tracking.next_brow_sync", "algo_tracking.next_brow_sync_tip"}}) {
            const auto cell = ui::column(ctx, {.width = CUI_FILL});
            settings::stepper(ctx, form_, key, tr(label), 0, static_cast<float>(kSyncMax),
                              {.bump = 5, .zero = tr("algo_tracking.next_sync_off"), .label_width = std::max(78.0f, width),
                               .value_width = small ? 26.0f : 38.0f, .tooltip = tr(tip)});
        }
    } else {
        const auto columns = ui::row(ctx, {.width = CUI_FILL, .gap = 20});
        {
            const auto cell = ui::column(ctx, {.width = CUI_FILL});
            const auto field = ui::field(ctx, tr("preferences.calibration_time"), {.tooltip = tr("algo_blink.calibration_duration_tip")});
            if (form_.entry(ctx, "calibration_duration", settings::parse_int, {.width = CUI_PX(kEntryWidth)}).changed)
                form_.set("leap_calibration_duration", form_.value("calibration_duration"));
        }
        const auto cell = ui::column(ctx, {.width = CUI_FILL});
        const auto field = ui::field(ctx, tr("preferences.min_blink"), {.tooltip = tr("algo_blink.min_blink_size_tip")});
        form_.entry(ctx, "leap_lid_min_calibration_span", settings::parse_float, {.width = CUI_PX(kEntryWidth)});
    }
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 10, .wrap = true});
        if (next)
            form_.checkbox(ctx, "gui_NEXT_calib_lids_brows", tr("algo_tracking.next_calib_lids_brows"),
                           {.tooltip = tr("algo_tracking.next_calib_lids_brows_tip")});
        else
            recalibrate(ctx);
        ui::spacer(ctx);
        if (ui::button(ctx, tr("preferences.reset_lids"), {.small = small, .id = "reset lids"}))
            for (const LidFields& lid : {kLeftLid, kRightLid}) {
                set_lid(form_, lid.close, lid.close_field, kDefaultLidCloseThreshold);
                set_lid(form_, lid.widen, lid.widen_field, kDefaultLidWidenThreshold);
            }
    }
    ui::separator(ctx);
    const auto columns = ui::row(ctx, {.width = CUI_FILL, .gap = small ? 20.0f : 32.0f, .align = CUI_ALIGN_START});
    eyelid_column(ctx, EyeId::Left);
    eyelid_column(ctx, EyeId::Right);
}

}  // namespace etvr
