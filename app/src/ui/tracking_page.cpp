#include "ui/tracking_page.hpp"

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

#include "core/i18n.hpp"
#include "pipeline/next_processing.hpp"
#include "ui/face_panel.hpp"
#include "ui/output_visualizer.hpp"
#include "ui/settings_advanced_page.hpp"

namespace etvr {

namespace {

constexpr float kEyeGap = 16;
constexpr float kMinSize = 140, kMaxSize = 340;  // of an eye's picture

}  // namespace

struct TrackingPage::Life {
    int scans = 0;  // running ones this page started
};

TrackingPage::TrackingPage(AppContext app, TrackingController& tracking, CalibrationActions& actions,
                           SettingsAdvancedPage& advanced, std::function<bool()> setup_paused, FacePanel* face)
    : app_(app), tracking_(tracking), actions_(actions), advanced_(advanced), setup_paused_(std::move(setup_paused)), face_(face),
      panels_{EyePanel(EyeId::Left, app.config, tracking), EyePanel(EyeId::Right, app.config, tracking)},
      life_(std::make_shared<Life>()) {}

TrackingPage::~TrackingPage() = default;

const std::string& TrackingPage::title() const { return tr("nav.tracking"); }

PageStyle TrackingPage::style() const {
    PageStyle style{.icon = icons::kHome};
    if (live_ && (tracking_.any_started() || (face_ && face_->live()))) style.refresh_hz = kRefreshHz;
    return style;
}

void TrackingPage::on_hide() {
    if (face_) face_->apply();
}

void TrackingPage::connect() {
    tracking_.apply_sources();
    if (face_) face_->apply();
}

void TrackingPage::scan() {
    life_->scans++;
    tracking_.scan([life = std::weak_ptr<Life>(life_)](const SourceMap&, bool done) {
        if (const auto alive = life.lock(); alive && done) alive->scans--;
    });
}

void TrackingPage::source_field(cui_ctx* ctx, EyeId eye, const char* label_key, const char* tooltip_key, bool enabled) {
    const SourceFields& fields = tracking_.fields();
    std::string value = eye == EyeId::Left ? fields.left : fields.right;
    const std::string& none = tr("camera.status_no_camera");
    std::vector<std::string> choices = tracking_.source_choices();
    for (std::string& choice : choices)
        if (choice.empty()) choice = none;

    const auto field = ui::column(ctx, {.width = CUI_FILL, .gap = 4});
    ui::text(ctx, tr(label_key), {.width = CUI_FILL});
    const ui::Edit edit = ui::combo(ctx, eye == EyeId::Left ? "left source" : "right source", value, choices,
                                    {.placeholder = none, .enabled = enabled, .tooltip = enabled ? ui::Text(tr(tooltip_key)) : ui::Text()});
    if (edit.changed) tracking_.set_field(eye, value == none ? std::string() : value);
    if (edit.submitted) action_ = [this] { connect(); };
}

void TrackingPage::source_buttons(cui_ctx* ctx) {
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 8});
        if (ui::button(ctx, tr("tracking.scan_btn"), {.icon = CUI_ICON_REFRESH_CW, .busy = life_->scans > 0, .id = "scan", .tooltip = tr("tracking.scan_btn_tip")}))
            action_ = [this] { scan(); };
        if (ui::button(ctx, tr("tracking.connect_btn"), {.width = CUI_FILL, .id = "connect",
                                                         .tooltip = tr("tracking.connect_btn_tip")}))
            action_ = [this] { connect(); };
    }
    const bool paused = setup_paused_ && setup_paused_();
    if (ui::button(ctx, tr(paused ? "wizard.continue_btn" : "wizard.open_btn"),
                   {.look = paused ? ui::Look::Accent : ui::Look::Normal, .width = CUI_FILL, .id = "wizard", .tooltip = tr("wizard.open_btn_tip")}))
        app_.navigator.show("wizard");
}

void TrackingPage::sidebar(cui_ctx* ctx) {
    const std::string& mode = tracking_.setup_mode();
    const auto box = settings::section(ctx, tr("tracking.camera_settings"));
    if (mode == "frame") {
        source_field(ctx, EyeId::Left, "tracking.frame_left_source", "tracking.left_source_tip", false);
        source_field(ctx, EyeId::Right, "tracking.frame_right_source", "tracking.right_source_tip", false);
    } else if (mode == "bigscreen") {
        source_field(ctx, EyeId::Left, "tracking.source_uvc_index", "tracking.left_source_tip", true);
        source_field(ctx, EyeId::Right, "tracking.right_same_source", "tracking.right_source_tip", false);
    } else {
        source_field(ctx, EyeId::Left, "tracking.left_eye_btn", "tracking.left_source_tip", true);
        source_field(ctx, EyeId::Right, "tracking.right_eye_btn", "tracking.right_source_tip", true);
    }
    if (face_ && face_->source_field(ctx)) action_ = [this] { connect(); };
    source_buttons(ctx);
}

void TrackingPage::action_buttons(cui_ctx* ctx) {
    const bool small = settings::short_window(ctx);
    const auto box = settings::section(ctx, tr("preferences.calibration"), 12);
    const bool next = next_selected(app_.config.get()->settings);
    if (!next && (tracking_.eye(EyeId::Left).readout().needs_crop || tracking_.eye(EyeId::Right).readout().needs_crop)) {
        if (ui::button(ctx, tr("preferences.crop"), {.look = ui::Look::Accent, .icon = CUI_ICON_CAMERA, .width = CUI_FILL, .id = "crop"}))
            advanced_.open(SettingsAdvancedPage::Group::Camera);
    } else if (!small && next && !(face_ && cui_viewport_size(ctx).y < 740)) {  // a third camera field takes its space
        settings::hint(ctx, tr("preferences.calibration_hint"));
    }
    if (ui::button(ctx, tr(actions_.calibrating() ? "tracking.stop_calibration" : "tracking.start_calibration"),
                   {.look = ui::Look::Accent, .width = CUI_FILL, .id = "calibrate", .tooltip = tr("tracking.start_calibration_tip")}))
        action_ = [this] { actions_.toggle_calibration(); };
    if (ui::button(ctx, tr("tracking.recenter_btn"), {.enabled = tracking_.recenter_available(), .width = CUI_FILL, .id = "recenter",
                                                      .tooltip = tr("tracking.recenter_btn_tip")}))
        action_ = [this] { tracking_.press_recenter(); };
    const auto refine = actions_.refine_state();
    if (refine.available && ui::button(ctx, tr(refine.refined ? "refine.clear_button" : "refine.button"),
                                       {.width = CUI_FILL, .id = "refine", .tooltip = tr(refine.refined ? "refine.clear_button_tip" : "refine.button_tip")}))
        action_ = [this] { actions_.toggle_refinement(); };
}

void TrackingPage::eyes(cui_ctx* ctx, float width, float height) {
    const bool small = settings::short_window(ctx);
    const float columns = face_ ? 3 : 2;
    float size = std::min((width - kEyeGap * (columns - 1)) / columns, kMaxSize);
    const float least = std::min(kMinSize, size);  // three do not fit at that size in the smallest window
    while (size > least && EyePanel::tracking_view_height(size, small) > height) size--;
    const auto display = ui::column(ctx, {.width = CUI_FILL, .gap = small ? 8.0f : 12.0f, .align = CUI_ALIGN_CENTER});
    {
        const auto row = ui::row(ctx, {.gap = kEyeGap, .align = CUI_ALIGN_START});
        for (EyePanel& panel : panels_) panel.tracking_view(ctx, std::floor(std::max(size, least)), live_);
        if (face_) face_->tracking_view(ctx, std::floor(std::max(size, least)), live_);
    }
}

void TrackingPage::frame(cui_ctx* ctx) {
    live_ = cui_window_focused(ctx);
    const cui_box outer{.id = "tracking area", .width = CUI_FILL, .height = CUI_FILL};
    const cui_id area = cui_box_begin(ctx, &outer);
    const ui::Scope close(ctx, cui_box_end);
    cui_rect space = cui_get_rect(ctx, area);  // of the frame before
    if (space.w <= 0) {
        const cui_vec2 window = cui_viewport_size(ctx);
        space = {0, 0, window.x, window.y - 106};
        cui_request_redraw(ctx);
    }
    const bool small = settings::short_window(ctx);
    const float side = std::clamp(space.w * 0.3f, 240.0f, 280.0f);
    const float gap = small ? 16.0f : 24.0f;
    const float pad = small ? 10.0f : 16.0f;
    const auto page = ui::page(ctx, "tracking", {.pad = pad, .side = 24 - pad});
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = gap, .align = CUI_ALIGN_START});
    {
        const auto controls = ui::column(ctx, {.width = CUI_PX(side), .gap = small ? 10.0f : 18.0f});
        sidebar(ctx);
        action_buttons(ctx);
    }
    eyes(ctx, space.w - 48 - side - gap, space.h - 2 * pad);
    if (action_) {
        cui_request_redraw(ctx);  // shows what it changed
        std::exchange(action_, nullptr)();
    }
}

}  // namespace etvr
