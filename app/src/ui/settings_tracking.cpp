#include "ui/settings_advanced_page.hpp"

#include <algorithm>
#include <stdexcept>

#include "camera/quest_link.hpp"
#include "ui/settings_outputs.hpp"

namespace etvr {
namespace {

// Keep the user's decimal precision in the shared file.
settings::Parse number_text(bool zero_allowed) {
    return [zero_allowed](const std::string& typed) -> Json {
        const double value = settings::parse_float(typed);
        if (value < 0 || (value == 0 && !zero_allowed)) throw std::invalid_argument("Invalid filter value");
        const size_t first = typed.find_first_not_of(" \t"), last = typed.find_last_not_of(" \t");
        return typed.substr(first, last - first + 1);
    };
}

}  // namespace

void SettingsAdvancedPage::tracking(cui_ctx* ctx) {
    const auto config = app_.config.get();
    const bool local = !quest_tracks(*config);
    bool next = next_selected(config->settings);
    if (local) {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 20, .align = CUI_ALIGN_START});
        {
            const std::string& tip = tr(next ? "algo_tracking.next_tip" : "algo_tracking.leap_tip");
            const auto cell = settings::option(ctx, tr("preferences.tracker"), tip);
            int tracker = next ? 0 : 1;
            if (ui::select(ctx, "tracker", {"NEXT", "LEAP"}, tracker, {.tooltip = tip})) {
                next = tracker == 0;
                form_.set("gui_NEXT", next);
                form_.set("gui_LEAP", !next);
                form_.flush();
            }
        }
        device_.frame(ctx);
    } else if (!next && ui::button(ctx, tr("camera.status_quest_needs_next"), {.id = "use next"})) {
        next = true;
        app_.config.update({{"gui_NEXT", true}, {"gui_LEAP", false}}, true);
    }
    const float width = std::max(154.0f, settings::widest(ctx, {tr("algo_tracking.gaze_scale_x"), tr("algo_tracking.gaze_scale_y")}));
    for (const auto& [key, label] :
         {std::pair{"gui_gaze_scale_x", "algo_tracking.gaze_scale_x"}, std::pair{"gui_gaze_scale_y", "algo_tracking.gaze_scale_y"}})
        settings::stepper(ctx, form_, key, tr(label), 0, 2,
                          {.step = 0.01f, .format = "%.2f", .label_width = width, .tooltip = tr("algo_tracking.gaze_scale_tip")});
    ui::separator(ctx);
    const bool small = settings::short_window(ctx);
    const auto tracker_option = [&] {
        if (next)
            form_.checkbox(ctx, "gui_NEXT_squint_y_hold", tr("algo_tracking.next_squint_y_hold"),
                           {.tooltip = tr("algo_tracking.next_squint_y_hold_tip")});
        else
            form_.checkbox(ctx, "gui_use_overlay_cal", tr("settings_general.use_overlay_cal"), {.tooltip = tr("preferences.overlay_tip")});
    };
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = small ? 10.0f : 28.0f, .wrap = true});
        for (const auto& [key, label] : {std::pair{"gui_flip_x_axis_left", "settings_general.flip_x_left"},
                                        std::pair{"gui_flip_x_axis_right", "settings_general.flip_x_right"},
                                        std::pair{"gui_flip_y_axis", "settings_general.flip_y"}})
            form_.checkbox(ctx, key, tr(label), {.tooltip = tr(std::string(label) + "_tip")});
        if (small) tracker_option();
    }
    if (!small) tracker_option();
    ui::separator(ctx);
    constexpr const char* kManual = "gui_one_euro_manual";
    if (form_.checkbox(ctx, kManual, tr("oneeuro.manual_override"), {.tooltip = tr("oneeuro.manual_override_tip")}) &&
        !form_.get<bool>(kManual))
        settings::derive_one_euro(form_);
    if (!form_.get<bool>(kManual)) return;
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 24});
    for (const bool cutoff : {true, false}) {
        const auto cell = ui::column(ctx, {.width = CUI_FILL});
        const auto field = ui::field(ctx, tr(cutoff ? "oneeuro.min_cutoff" : "preferences.speed"));
        form_.entry(ctx, cutoff ? "gui_min_cutoff" : "gui_speed_coefficient", number_text(!cutoff),
                    {.width = CUI_PX(cui_viewport_size(ctx).x < 800 ? 112 : 146)});
    }
}

void SettingsAdvancedPage::camera(cui_ctx* ctx) {
    const auto config = app_.config.get();
    if (next_selected(config->settings)) {
        const auto scope = ui::id_scope(ctx, "next camera");
        return crop_.frame(ctx);
    }
    if (auto current = tracking_.cropping()) {
        crop_eye_ = current;
    } else {
        if (!crop_eye_ || is_quest_source(config->eye(*crop_eye_).capture_source)) {
            const auto& left = config->left_eye.capture_source;
            const auto& right = config->right_eye.capture_source;
            crop_eye_ = is_quest_source(left) || (!has_source(left) && has_source(right)) ? EyeId::Right : EyeId::Left;
        }
        for (auto& panel : leap_)
            if (tracking_.eye(panel.eye()).readout().needs_crop) {
                crop_eye_ = panel.eye();
                break;
            }
    }
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 8});
        for (auto& panel : leap_) {
            const EyeId eye = panel.eye();
            if (is_quest_source(config->eye(eye).capture_source)) continue;
            if (ui::button(ctx, panel.name(), {.look = eye == crop_eye_ ? ui::Look::Accent : ui::Look::Normal,
                                               .id = eye == EyeId::Left ? "crop left" : "crop right"}))
                crop_eye_ = eye;
        }
        ui::muted(ctx, tr("camera.roi_prompt"));
    }
    if (tracking_.cropping() != crop_eye_) {
        for (auto& panel : leap_) panel.end_cropping();
        tracking_.set_cropping(crop_eye_);
    }
    auto& panel = leap_[crop_eye_ == EyeId::Left ? 0 : 1];
    const auto window = cui_viewport_size(ctx);
    panel.cropping_view(ctx, config->eye(*crop_eye_), std::min(window.x - 88, 960.0f),
                        std::clamp(window.y - (settings::short_window(ctx) ? 366 : 522), 174.0f, 480.0f), cui_window_focused(ctx));
}

}  // namespace etvr
