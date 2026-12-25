#include "ui/tracking_page.hpp"

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

#include "core/i18n.hpp"
#include "pipeline/next_processing.hpp"
#include "ui/output_visualizer.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace {

constexpr float kPad = 16, kSide = 8;  // together the shell's distance from the window's edge
constexpr float kColumnGap = 24, kEyeGap = 16, kSectionGap = 18;
constexpr float kMainTop = 12;  // the eyes' names are level with the sidebar's title
constexpr float kMinSize = 140, kMaxSize = 340;  // of an eye's picture

}  // namespace

struct TrackingPage::Life {
    int scans = 0;  // running ones this page started
};

TrackingPage::TrackingPage(AppContext app, TrackingController& tracking, CalibrationActions& actions, std::function<bool()> setup_paused)
    : app_(app), tracking_(tracking), actions_(actions), setup_paused_(std::move(setup_paused)),
      panels_{EyePanel(EyeId::Left, app.config, tracking), EyePanel(EyeId::Right, app.config, tracking)},
      life_(std::make_shared<Life>()) {}

TrackingPage::~TrackingPage() = default;

const std::string& TrackingPage::title() const { return tr("nav.tracking"); }

PageStyle TrackingPage::style() const {
    PageStyle style{.icon = icons::kHome};
    if (live_ && tracking_.any_started()) style.refresh_hz = kRefreshHz;
    return style;
}

void TrackingPage::on_hide() {
    for (EyePanel& panel : panels_) panel.end_cropping();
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
    if (edit.submitted) action_ = [this] { tracking_.apply_sources(); };
}

void TrackingPage::source_buttons(cui_ctx* ctx) {
    const auto column = ui::column(ctx, {.width = CUI_FILL, .gap = 8});
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 8});
        if (ui::button(ctx, tr("tracking.scan_btn"), {.busy = life_->scans > 0, .id = "scan", .tooltip = tr("tracking.scan_btn_tip")}))
            action_ = [this] { scan(); };
        if (ui::button(ctx, tr("tracking.connect_btn"), {.look = ui::Look::Accent, .width = CUI_FILL, .id = "connect",
                                                         .tooltip = tr("tracking.connect_btn_tip")}))
            action_ = [this] { tracking_.apply_sources(); };
    }
    const bool paused = setup_paused_ && setup_paused_();
    if (ui::button(ctx, tr(paused ? "wizard.continue_btn" : "wizard.open_btn"),
                   {.look = paused ? ui::Look::Accent : ui::Look::Normal, .width = CUI_FILL, .id = "wizard", .tooltip = tr("wizard.open_btn_tip")}))
        app_.navigator.show("wizard");
}

void TrackingPage::sidebar(cui_ctx* ctx, float width) {
    const std::string& mode = tracking_.setup_mode();
    const auto box = ui::section(ctx, tr("tracking.camera_settings"), {.width = CUI_PX(width), .gap = 12, .id = "sources"});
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
    source_buttons(ctx);
}

// Not for NEXT, which has no cropping here: it sees the whole camera picture
void TrackingPage::mode_buttons(cui_ctx* ctx) {
    const auto cropping = tracking_.cropping();
    const auto look = [](bool on) { return on ? ui::Look::Accent : ui::Look::Normal; };
    const auto column = ui::column(ctx, {.id = "modes", .width = CUI_FILL, .gap = 10});
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 8, .wrap = true, .justify = CUI_JUSTIFY_CENTER});
        if (ui::button(ctx, tr("tracking.tracking_mode_btn"), {.look = look(!cropping), .id = "tracking mode",
                                                               .tooltip = tr("tracking.tracking_mode_btn_tip")}))
            action_ = [this] { tracking_.set_cropping(std::nullopt); };
        if (ui::button(ctx, tr("tracking.cropping_mode_btn"), {.look = look(cropping.has_value()), .id = "cropping mode",
                                                               .tooltip = tr("tracking.cropping_mode_btn_tip")}))
            action_ = [this] { tracking_.set_cropping(crop_eye_); };
    }
    if (!cropping) return;
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 8, .wrap = true, .justify = CUI_JUSTIFY_CENTER});
    for (const EyePanel& panel : panels_) {
        const EyeId eye = panel.eye();
        if (ui::button(ctx, panel.name(), {.look = look(eye == *cropping), .id = eye == EyeId::Left ? "crop left" : "crop right"}))
            action_ = [this, eye] {
                crop_eye_ = eye;
                tracking_.set_cropping(eye);
            };
    }
}

void TrackingPage::action_buttons(cui_ctx* ctx) {
    const auto row = ui::row(ctx, {.id = "actions", .width = CUI_FILL, .gap = 8, .wrap = true, .justify = CUI_JUSTIFY_CENTER});
    if (ui::button(ctx, tr(actions_.calibrating() ? "tracking.stop_calibration" : "tracking.start_calibration"),
                   {.look = ui::Look::Accent, .id = "calibrate", .tooltip = tr("tracking.start_calibration_tip")}))
        action_ = [this] { actions_.toggle_calibration(); };
    if (ui::button(ctx, tr("tracking.recenter_btn"), {.enabled = tracking_.recenter_available(), .id = "recenter",
                                                      .tooltip = tr("tracking.recenter_btn_tip")}))
        action_ = [this] { tracking_.press_recenter(); };
    const auto refine = actions_.refine_state();
    if (refine.available && ui::button(ctx, tr(refine.refined ? "refine.clear_button" : "refine.button"),
                                       {.id = "refine", .tooltip = tr(refine.refined ? "refine.clear_button_tip" : "refine.button_tip")}))
        action_ = [this] { actions_.toggle_refinement(); };
}

void TrackingPage::eyes(cui_ctx* ctx, const Config& config, float width, float height) {
    const auto cropping = tracking_.cropping();
    for (EyePanel& panel : panels_)
        if (cropping != panel.eye()) panel.end_cropping();
    if (cropping) {
        EyePanel& panel = panels_[*cropping == EyeId::Left ? 0 : 1];
        panel.cropping_view(ctx, config.eye(panel.eye()), width, height, live_);
        return;
    }
    // As large as fits without scrolling
    float size = std::min((width - kEyeGap) / 2, kMaxSize);
    while (size > kMinSize && EyePanel::tracking_view_height(size) > height) size--;
    size = std::floor(std::max(size, kMinSize));
    const auto row = ui::row(ctx, {.gap = kEyeGap, .align = CUI_ALIGN_START});
    for (EyePanel& panel : panels_) panel.tracking_view(ctx, size, live_);
}

void TrackingPage::frame(cui_ctx* ctx) {
    live_ = cui_window_focused(ctx);
    const ConfigPtr config = app_.config.get();
    const cui_box outer{.id = "tracking area", .width = CUI_FILL, .height = CUI_FILL};
    const cui_id area = cui_box_begin(ctx, &outer);
    const ui::Scope close(ctx, cui_box_end);
    cui_rect space = cui_get_rect(ctx, area);  // of the frame before
    if (space.w <= 0) {
        const cui_vec2 window = cui_viewport_size(ctx);
        space = {0, 0, window.x, window.y - 106};
        cui_request_redraw(ctx);
    }
    const auto height_of = [&](const char* id, float first) {
        const float height = cui_get_rect(ctx, cui_make_id(ctx, id)).h;
        return height > 0 ? height : first;
    };

    const auto page = ui::page(ctx, "tracking", {.pad = kPad});
    const auto row = ui::row(ctx, {.width = CUI_FILL, .pad_x = kSide, .gap = kColumnGap, .align = CUI_ALIGN_START});
    const float side = std::clamp(space.w * 0.3f, 240.0f, 280.0f);
    sidebar(ctx, side);

    const bool modes = !next_selected(config->settings), cropping = tracking_.cropping().has_value();
    const float width = space.w - 2 * (kPad + kSide) - side - kColumnGap;
    float height = space.h - 2 * kPad;
    height -= modes ? height_of("modes", 30) + kSectionGap : kMainTop;
    if (!cropping) height -= height_of("actions", 30) + kSectionGap;
    {
        const auto main = ui::column(ctx, {.width = CUI_FILL, .pad_top = modes ? 0 : kMainTop, .gap = kSectionGap,
                                           .align = CUI_ALIGN_CENTER});
        if (modes) mode_buttons(ctx);
        eyes(ctx, *config, width, height);
        if (!cropping) action_buttons(ctx);
    }
    if (action_) {
        cui_request_redraw(ctx);  // shows what it changed
        std::exchange(action_, nullptr)();
    }
}

}  // namespace etvr
