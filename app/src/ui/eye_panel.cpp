#include "ui/eye_panel.hpp"

#include <algorithm>
#include <cmath>

#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "ui/output_visualizer.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace {

constexpr float kTitleHeight = 18, kStatusHeight = 20, kGap = 6;
constexpr float kStatusSize = 13;
constexpr float kHandleReach = 10;  // points around the crop box that take hold of it
constexpr float kMargin = 6;        // around the camera picture, for the half of a handle that sticks out
constexpr float kControlsWidth = 360;
constexpr float kRatesGap = 12;
constexpr float kRatesShift = 8;  // latencies are longer than frame rates: together they are centred this far left of the middle
constexpr double kFrameWaitS = 1;

struct Box {
    cui_rect box;     // relative to the canvas, like the rest
    cui_rect picture;
    cui_vec2 cross;   // the pointer
    bool has_box, has_cross;
};

void paint_box(cui_ctx* ctx, cui_rect area, void* user) {
    const auto& b = *static_cast<const Box*>(user);
    constexpr cui_color kBox{0x7f, 0x78, 0xff, 255}, kWhite{255, 255, 255, 255};  // on a camera picture, in both themes
    const auto moved = [&](cui_rect r) { return cui_rect{area.x + r.x, area.y + r.y, r.w, r.h}; };
    if (b.has_box) {
        const cui_rect r = moved(b.box);
        cui_draw_rect_border(ctx, r, CUI_CORNERS(0), CUI_TRANSPARENT, kBox, 1.5f);
        constexpr float kHalf = 4;
        for (int i = 0; i < 9; i++) {
            if (i == 4) continue;
            const float x = r.x + r.w * static_cast<float>(i % 3) / 2, y = r.y + r.h * static_cast<float>(i / 3) / 2;
            cui_draw_rect_border(ctx, {x - kHalf, y - kHalf, 2 * kHalf, 2 * kHalf}, CUI_CORNERS(1), kBox, kWhite, 1);
        }
    }
    if (b.has_cross) {
        const cui_rect p = moved(b.picture);
        const float x = std::floor(area.x + b.cross.x), y = std::floor(area.y + b.cross.y);  // whole pixels: a line across two is thick
        cui_draw_rect(ctx, {x, p.y, 1, p.h}, CUI_CORNERS(0), kWhite);
        cui_draw_rect(ctx, {p.x, y, p.w, 1}, CUI_CORNERS(0), kWhite);
    }
}

cui_cursor cursor_for(RoiEditor::Handle handle) {
    using Handle = RoiEditor::Handle;
    switch (handle) {
        case Handle::None: return CUI_CURSOR_ARROW;
        case Handle::Left:
        case Handle::Right: return CUI_CURSOR_RESIZE_EW;
        case Handle::Top:
        case Handle::Bottom: return CUI_CURSOR_RESIZE_NS;
        default: return CUI_CURSOR_MOVE;
    }
}

}  // namespace

EyePanel::EyePanel(EyeId eye, ConfigStore& store, TrackingController& tracking) : eye_(eye), store_(store), tracking_(tracking) {}

const std::string& EyePanel::name() const { return tr(eye_ == EyeId::Left ? "tracking.left_eye_btn" : "tracking.right_eye_btn"); }

float EyePanel::tracking_view_height(float size) {
    return kTitleHeight + kStatusHeight + size + ui::output_visualizer_height(size) + 3 * kGap;
}

void EyePanel::picture(cui_ctx* ctx, float size, const std::string& status, bool no_camera) {
    const auto square = ui::stack(ctx, {.width = CUI_PX(size), .height = CUI_PX(size), .align = CUI_ALIGN_CENTER,
                                        .justify = CUI_JUSTIFY_CENTER, .bg = theme::colors(ctx).surface, .radius = 8});
    if (no_camera) {
        // The source field already says that no camera is selected.
        ui::icon(ctx, CUI_ICON_CAMERA, 24, CUI_COLOR_TEXT_MUTED);
        return;
    }
    const bool has_picture = preview_ && !preview_->picture.empty();
    if (has_picture) ui::image(ctx, "picture", preview_->picture, preview_version_, {.width = size, .height = size, .radius = 8});
    if (status.empty()) return;
    cui_box over{.width = CUI_FILL, .height = CUI_FILL, .pad_x = 14, .justify = CUI_JUSTIFY_CENTER, .radius = 8};
    if (has_picture) over.bg = {0, 0, 0, 175};
    const auto text = ui::column(ctx, over);
    ui::text(ctx, status, {.size = kStatusSize, .color = has_picture ? cui_color{255, 255, 255, 255} : theme::colors(ctx).muted,
                           .align = CUI_TEXT_CENTER, .width = CUI_FILL});
}

void EyePanel::tracking_view(cui_ctx* ctx, float size, bool live) {
    EyeRuntime& eye = tracking_.eye(eye_);
    const EyeReadout readout = eye.readout();
    if (live)
        if (auto preview = eye.take_preview()) {
            preview_ = std::move(preview);
            preview_version_++;
        }
    if (!readout.show_output) preview_.reset();
    // The camera runs, but the tracker has no result yet: it still loads its model
    const bool starting = readout.status_key.empty() && readout.show_output && !readout.needs_crop && !preview_ && !readout.fps.value_or(0);
    const std::string status = starting ? tr("camera.status_connecting") : readout.status_key.empty() ? std::string() : tr(readout.status_key);
    // Above the picture when it fits on one line there, else in its place or on top of it: both eyes stay level
    const bool above = preview_ && !preview_->picture.empty() &&
                       cui_measure_text(ctx, CUI_FONT_BODY, kStatusSize, status.c_str(), -1).width < size;

    const auto scope = ui::id_scope(ctx, static_cast<int>(eye_));
    const auto column = ui::column(ctx, {.width = CUI_PX(size), .gap = kGap});
    ui::text(ctx, name(), {.align = CUI_TEXT_CENTER, .bold = true, .width = CUI_FILL});
    {
        const auto line = ui::row(ctx, {.width = CUI_FILL, .min_height = kStatusHeight, .gap = kRatesGap});
        if (above && !status.empty()) {
            ui::muted(ctx, status, {.size = kStatusSize, .align = CUI_TEXT_CENTER, .width = CUI_FILL});
        } else if (!starting && readout.fps && readout.latency_ms) {
            ui::text(ctx, format_fps(*readout.fps),
                     {.align = CUI_TEXT_RIGHT, .nowrap = true, .tabular = true, .width = CUI_PX(size / 2 - kRatesGap / 2 - kRatesShift)});
            ui::text(ctx, format_latency(*readout.latency_ms), {.nowrap = true, .tabular = true, .width = CUI_FILL});
        }
    }
    picture(ctx, size, above ? std::string() : status, readout.status_key == "camera.status_no_camera");
    if (readout.needs_crop) {
        const auto box = ui::column(ctx, {.width = CUI_FILL, .height = CUI_PX(ui::output_visualizer_height(size)), .pad_x = 8,
                                          .justify = CUI_JUSTIFY_CENTER});
        ui::text(ctx, tr("camera.roi_prompt"), {.align = CUI_TEXT_CENTER, .width = CUI_FILL});
    } else {
        ui::output_visualizer(ctx, "output", preview_ ? &preview_->info : nullptr, size);
    }
}

// ---- Cropping mode ----

// Written without telling the listeners: the tracking thread reads these every frame, and the camera needs no restart
void EyePanel::change(const std::function<void(CameraConfig&)>& change) {
    store_.edit([&](Config& config) { change(config.eye(eye_)); });
    tracking_.save_soon();
}

void EyePanel::rotation_controls(cui_ctx* ctx, const CameraConfig& camera) {
    float angle = static_cast<float>(camera.rotation_angle);
    bool turned = false;
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 8});
        ui::text(ctx, tr("camera.rotation"));
        ui::gap(ctx, 4);
        turned |= ui::slider(ctx, "rotation", angle, 0, 360, {.step = 1, .format = nullptr});
        const auto bump = [&](const char* id, const char* glyph, float by) {
            if (!ui::icon_button(ctx, id, glyph, {.small = true})) return;
            angle += by;
            turned = true;
        };
        bump("less", CUI_ICON_MINUS, -1);
        ui::text(ctx, std::to_string(std::lround(angle)) + "\u00b0",
                 {.align = CUI_TEXT_CENTER, .nowrap = true, .tabular = true, .width = CUI_PX(38)});
        bump("more", CUI_ICON_PLUS, 1);
    }
    const int degrees = std::clamp(static_cast<int>(std::lround(angle)), 0, 360);
    if (turned && degrees != camera.rotation_angle) change([&](CameraConfig& c) { c.rotation_angle = degrees; });
    bool padding = camera.gui_rotation_ui_padding;
    if (ui::checkbox(ctx, tr("camera.widget_padding"), padding)) change([&](CameraConfig& c) { c.gui_rotation_ui_padding = padding; });
}

void EyePanel::crop_box(cui_ctx* ctx, float width, float height) {
    const double scale = static_cast<double>(std::min((width - 2 * kMargin) / static_cast<float>(turned_.cols),
                                                      (height - 2 * kMargin) / static_cast<float>(turned_.rows)));
    const float w = std::round(static_cast<float>(turned_.cols * scale)), h = std::round(static_cast<float>(turned_.rows * scale));
    const auto stack = ui::stack(ctx, {.width = CUI_PX(w + 2 * kMargin), .height = CUI_PX(h + 2 * kMargin), .align = CUI_ALIGN_CENTER,
                                       .justify = CUI_JUSTIFY_CENTER});
    ui::image(ctx, "camera", turned_, turned_version_, {.width = w, .height = h});

    auto& shown = *static_cast<Box*>(cui_frame_alloc(ctx, sizeof(Box)));  // painted at the end of the frame
    const cui_canvas_result area = cui_canvas(ctx, "crop", CUI_FILL, CUI_FILL, paint_box, &shown, 0);
    const cv::Point2d at{static_cast<double>(area.mouse.x - kMargin) / scale, static_cast<double>(area.mouse.y - kMargin) / scale};
    const double reach = static_cast<double>(kHandleReach) / scale;
    if (area.pressed && !editor_.pressed()) {
        editor_.press(at, reach);
        pointer_ = at;
    } else if (area.pressed) {
        // Only where the pointer moved: a click on a handle's rim changes nothing
        if (at != pointer_) editor_.drag(at);
        pointer_ = at;
    } else if (editor_.pressed()) {
        if (const auto roi = editor_.release(at)) {
            change([&](CameraConfig& c) { set_roi(c, *roi); });
            roi_ = *roi;
        }
    } else if (area.hovered) {
        editor_.move(at);
    }
    if (area.hovered || area.pressed) cui_set_cursor(ctx, cursor_for(editor_.handle_at(at, reach)));

    const auto on_canvas = [&](double v) { return kMargin + static_cast<float>(v * scale); };
    shown.picture = {kMargin, kMargin, w, h};
    if (const auto box = editor_.box(); box && (editor_.pressed() || !box->empty())) {
        shown.has_box = true;
        shown.box = {on_canvas(box->x), on_canvas(box->y), static_cast<float>(box->width * scale),
                     static_cast<float>(box->height * scale)};
    }
    if (const auto hover = editor_.hover(); hover && area.hovered) {
        shown.cross = {on_canvas(hover->x), on_canvas(hover->y)};
        const auto within = [](float v, float length) { return v >= kMargin && v <= kMargin + length; };
        shown.has_cross = within(shown.cross.x, w) && within(shown.cross.y, h);
    }
}

void EyePanel::cropping_view(cui_ctx* ctx, const CameraConfig& camera, float width, float height, bool live) {
    EyeRuntime& eye = tracking_.eye(eye_);
    // Without the camera its last picture would only look like a live one
    if (eye.camera_state() != CameraState::Connected) end_cropping();
    std::optional<cv::Mat> taken = live ? eye.take_roi_frame() : std::nullopt;
    if (taken) {
        frame_ = std::move(*taken);
        frame_at_ = now_s();
    } else if (live && now_s() - frame_at_ > kFrameWaitS) {
        frame_at_ = now_s();
        eye.set_roi_mode(true);  // an eye that was started again gives its camera pictures only when asked again
    }
    // Changed elsewhere: a Bigscreen camera's first frame, or the setup wizard
    const bool moved = roi_of(camera) != roi_ && !editor_.pressed();
    if (moved) {
        editor_.clear();
        roi_ = roi_of(camera);
    }
    const bool turned = camera.rotation_angle != turned_angle_ || camera.gui_rotation_ui_padding != turned_padding_;
    if (!frame_.empty() && (taken || moved || turned || turned_.empty())) {
        turned_ = editor_.set_frame(frame_, camera);
        turned_version_++;
        turned_angle_ = camera.rotation_angle;
        turned_padding_ = camera.gui_rotation_ui_padding;
    }

    const auto scope = ui::id_scope(ctx, static_cast<int>(eye_));
    const auto column = ui::column(ctx, {.width = CUI_FILL, .gap = 10, .align = CUI_ALIGN_CENTER});
    constexpr float kControlsHeight = 26 + 8 + 24 + 10;
    height = std::max(height - kControlsHeight, 220.0f);
    {
        // As wide as a square picture
        const auto controls = ui::column(ctx, {.width = CUI_PX(std::min(width, std::max(height - 2 * kMargin, kControlsWidth))), .gap = 8});
        rotation_controls(ctx, camera);
    }
    if (!turned_.empty()) {
        crop_box(ctx, width, height);
        return;
    }
    // No picture yet: says why, where it will be
    const EyeReadout readout = eye.readout();
    const float side = std::min(width, height) - 2 * kMargin;
    const auto margin = ui::column(ctx, {.pad_y = kMargin});
    const auto empty = ui::column(ctx, {.width = CUI_PX(side), .height = CUI_PX(side), .pad_x = 14, .justify = CUI_JUSTIFY_CENTER,
                                        .bg = theme::colors(ctx).surface, .radius = 8});
    ui::muted(ctx, tr(readout.status_key.empty() ? "camera.status_connecting" : readout.status_key),
              {.size = kStatusSize, .align = CUI_TEXT_CENTER, .width = CUI_FILL});
}

void EyePanel::end_cropping() {
    if (frame_.empty()) return;
    frame_.release();
    turned_.release();
    editor_ = {};
    pointer_.reset();
}

}  // namespace etvr
