#include "ui/settings_advanced_page.hpp"

#include <utility>

#include "camera/quest_link.hpp"
#include "core/log.hpp"
#include "osc/vrcft_module_messenger.hpp"
#include "ui/settings_outputs.hpp"

namespace etvr {

SettingsAdvancedPage::SettingsAdvancedPage(AppContext app, TrackingController& tracking, OscQueue& queue, DfrController& dfr,
                                           SettingsPageDeps deps)
    : app_(app),
      tracking_(tracking),
      restart_(deps.restart ? std::move(deps.restart) : settings::restart_with(app.navigator)),
      steamvr_(deps.steamvr),
      foveation_(deps.foveation),
      form_(app.config, [&queue, &config = app.config](const Json& changes) {
          const auto now = config.get();
          if (now->settings.gui_osc_vrcft_v2 && !now->settings.gui_pyvrcft) queue_module_settings(queue, changes);
      }),
      device_(app, form_, restart_, std::move(deps.device)),
      dfr_(dfr, app.config, [&config = app.config] { return config.get()->settings.gui_foveation_gaze; },
           [&config = app.config] { config.update({{"gui_foveation_gaze", true}}, true); }, std::move(deps.dfr)),
      crop_(app.config, [&tracking](EyeId id) {
          EyeRuntime& eye = tracking.eye(id);
          return eye.started() && eye.camera_state() == CameraState::Connected ? eye.processor().raw_frame() : cv::Mat{};
      }),
      face_(deps.face),
      leap_{EyePanel(EyeId::Left, app.config, tracking), EyePanel(EyeId::Right, app.config, tracking)} {}

PageStyle SettingsAdvancedPage::style() const {
    PageStyle style{.navigation = false, .help_buttons = false};
    if (open_ == Group::Foveation) style.refresh_hz = 2;
    if (open_ != Group::Camera && open_ != Group::Eyelids) return style;
    const auto config = app_.config.get();
    if (open_ == Group::Camera && !face_ && next_selected(config->settings) && !NextCropEditor::live(config->settings)) return style;
    if (tracking_.any_started() || (face_ && face_->live())) style.refresh_hz = CameraCropEditor::kRefreshHz;
    return style;
}

void SettingsAdvancedPage::open(Group group) {
    select(group);
    app_.navigator.show(kId);
}

void SettingsAdvancedPage::open_button(cui_ctx* ctx) {
    if (ui::button(ctx, tr("settings_base.show_advanced"), {.small = ui::small_footer(ctx), .id = "advanced"})) open();
}

void SettingsAdvancedPage::select(Group group) {
    form_.flush();
    if (open_ == Group::Camera) {
        crop_.cancel_drag();
        if (face_) face_->end_cropping();
        for (auto& eye : leap_) eye.end_cropping();
        if (tracking_.cropping()) tracking_.set_cropping(std::nullopt);
        tracking_.flush_save();
    }
    open_ = group;
    reveal_ = true;
}

void SettingsAdvancedPage::frame(cui_ctx* ctx) {
    const bool small = settings::short_window(ctx);
    const auto space = [small](float large, float compact) { return small ? compact : large; };
    const ConfigPtr config = app_.config.get();
    const bool next = next_selected(config->settings);
    const auto output = settings::output_mode(form_);
    const bool game = foveation_ && config->settings.gui_foveation_gaze;
    const bool local = !quest_tracks(*config);
    const bool cameras = local || face_;
    if ((!game && open_ == Group::Foveation) || (!cameras && open_ == Group::Camera)) select(Group::None);
    const bool closed = open_ == Group::None;
    const bool network = open_ == Group::Connection;
    const float gap = space(10, 4), pad = space(9, 3);  // the same open or closed: no header moves when a group opens
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .pad_x = 24, .pad_top = space(16, 10), .gap = 12});
        if (ui::button(ctx, tr("wizard.back_btn"), {.look = ui::Look::Accent, .icon = CUI_ICON_CHEVRON_LEFT, .id = "back"}))
            app_.navigator.back();
        ui::heading(ctx, title(), 16);
    }
    const struct {
        Group group;
        const char *id, *icon, *title, *detail;
    } headers[]{
        {Group::Tracking, "tracking group", icons::kConfig, "nav.tracking", local ? "preferences.tracking_detail" : "preferences.gaze_detail"},
        {Group::Camera, "camera group", CUI_ICON_CAMERA, "preferences.camera", "preferences.camera_detail"},
        {Group::Eyelids, "eyelids group", CUI_ICON_EYE, next ? "preferences.eyelids" : "preferences.leap",
         next ? "preferences.eyelids_detail" : "preferences.leap_detail"},
        {Group::Connection, "connection group", CUI_ICON_LINK, "preferences.connection",
         output == settings::OutputMode::VrcftV2 ? "preferences.module_detail" :
         output == settings::OutputMode::PyVrcft && config->settings.gui_babble ? "preferences.babble_detail" : "settings_base.section_osc_advanced"},
        {Group::Foveation, "foveation group", CUI_ICON_MONITOR, "preferences.foveation", "preferences.game_detail"},
        {Group::App, "app group", icons::kSettings, "preferences.app", steamvr_ ? "preferences.app_detail" : "preferences.local_detail"},
    };
    const auto page = ui::page(ctx, "advanced", {.pad = gap, .side = 24 - gap, .gap = gap, .max_width = 1000});
    const bool reveal = std::exchange(reveal_, false);
    if (reveal) {
        cui_scroll_to(ctx, "advanced", 0);
        // Reveal uses the previous layout, so wait for the newly expanded section.
        if (!closed) cui_request_redraw(ctx);
    } else if (reveal_expanded_) {
        cui_scroll_reveal(ctx, "advanced", cui_make_id(ctx, "expanded"));
    }
    reveal_expanded_ = reveal && !closed;
    Group chosen = open_;
    for (const auto& item : headers) {
        if ((item.group == Group::Camera && !cameras) || (item.group == Group::Foveation && !game)) continue;
        const bool active = item.group == open_;
        const float inside = open_ == Group::Tracking ? space(12, 5) : space(16, network ? 9 : 6);
        const auto box = ui::section(ctx, "", {.gap = inside, .id = active ? "expanded" : nullptr, .pad_x = space(18, 14), .pad_y = pad});
        if (settings::group_header(ctx, item.id, item.icon, tr(item.title), tr(item.detail), active))
            chosen = active ? Group::None : item.group;
        if (!active) continue;
        switch (item.group) {
            case Group::Tracking: tracking(ctx); break;
            case Group::Camera:
                if (local) camera(ctx);
                if (face_) face_->cropping_view(ctx);
                break;
            case Group::Eyelids: eyelids(ctx); break;
            case Group::Connection: connection(ctx); break;
            case Group::Foveation: dfr_.frame(ctx); break;
            case Group::App: application(ctx); break;
            case Group::None: break;
        }
        ui::gap(ctx, space(1, 0));  // below the content as much as above it
    }
    if (chosen != open_) {
        select(chosen);
        cui_request_redraw(ctx);
    }
}

void SettingsAdvancedPage::bottom_row(cui_ctx* ctx) {
    if (ui::button(ctx, tr("settings_base.open_logs"), {.icon = CUI_ICON_FILE_TEXT, .small = ui::small_footer(ctx), .id = "logs"}))
        log::open_logs();
}

}  // namespace etvr
