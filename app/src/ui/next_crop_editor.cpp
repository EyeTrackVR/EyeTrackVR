#include "ui/next_crop_editor.hpp"

#include <algorithm>
#include <cmath>
#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>

#include "camera/quest_link.hpp"
#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "trackers/img_utils.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace {

constexpr double kGrip = 7;   // points around an edge that take hold of it

// The edges a point takes hold of
struct Hold {
    bool near = false;  // on or in the box
    bool left = false, right = false, top = false, bottom = false;
    bool edge() const { return left || right || top || bottom; }
};

Hold hold_at(const CropBox& box, cv::Point2d at, double grip_x, double grip_y) {
    const auto [x, y, w, h] = box;
    // Leave the centre grabbable even at the minimum size on a short picture
    grip_x = std::min(grip_x, w / 3);
    grip_y = std::min(grip_y, h / 3);
    const double right = x + w, bottom = y + h;
    Hold hold;
    hold.near = x - grip_x <= at.x && at.x <= right + grip_x && y - grip_y <= at.y && at.y <= bottom + grip_y;
    if (!hold.near) return hold;
    hold.left = std::abs(at.x - x) <= grip_x;
    hold.right = std::abs(at.x - right) <= grip_x;
    hold.top = std::abs(at.y - y) <= grip_y;
    hold.bottom = std::abs(at.y - bottom) <= grip_y;
    return hold;
}

struct Pose {
    int turn;
    bool flip_h, flip_v;
};
Pose pose_of(const CameraConfig& camera) { return {quarter_turn(camera.rotation_angle), camera.next_flip_h, camera.next_flip_v}; }

CropBox stored_box(const CameraConfig& camera) {
    const Pose pose = pose_of(camera);
    return crop_to_seen(clean_crop(camera.next_crop).value_or(kWholePicture), pose.turn, pose.flip_h, pose.flip_v);
}

struct Painted {
    CropBox box;
    float width, height;  // of the picture, in the middle of the canvas
};

void paint_box(cui_ctx* ctx, cui_rect area, void* user) {
    const auto& p = *static_cast<const Painted*>(user);
    const float left = area.x + (area.w - p.width) / 2, top = area.y + (area.h - p.height) / 2;
    const auto at = [](double fraction, float size) { return std::round(static_cast<float>(fraction) * size); };
    // On whole pixels: the dark areas meet there, and half covered rows would show as lines
    const float dpi = cui_dpi_scale(ctx);
    const auto whole = [dpi](float y) { return std::round(y * dpi) / dpi; };
    const float x0 = left + at(p.box[0], p.width), y0 = whole(top + at(p.box[1], p.height));
    const float x1 = left + at(p.box[0] + p.box[2], p.width), y1 = whole(top + at(p.box[1] + p.box[3], p.height));
    const cui_color dark = cui_alpha(cui_color{0, 0, 0, 255}, 2.0f / 3);  // outside the crop
    const auto fill = [&](float x, float y, float w, float h, cui_color color) {
        if (w > 0 && h > 0) cui_draw_rect(ctx, {x, y, w, h}, CUI_CORNERS(0), color);
    };
    fill(left, top, p.width, y0 - top, dark);
    fill(left, y1, p.width, top + p.height - y1, dark);
    fill(left, y0, x0 - left, y1 - y0, dark);
    fill(x1, y0, left + p.width - x1, y1 - y0, dark);
    const cui_color accent = cui_token_color(ctx, CUI_TOKEN_ACCENT);
    cui_draw_rect_border(ctx, {x0, y0, x1 - x0, y1 - y0}, CUI_CORNERS(0), CUI_TRANSPARENT, accent, 1.5f);
    const float knob = std::max(1.0f, std::min({3.0f, (x1 - x0) / 4, (y1 - y0) / 4}));
    for (const float corner_x : {x0, x1})
        for (const float corner_y : {y0, y1}) {
            // Kept on the canvas, where the box reaches its edge
            const float x = std::clamp(corner_x, area.x + knob, area.x + area.w - knob);
            const float y = std::clamp(corner_y, area.y + knob, area.y + area.h - knob);
            fill(x - knob, y - knob, 2 * knob, 2 * knob, accent);
        }
}

cui_cursor cursor_for(const CropBox& box, cv::Point2d at, double grip_x, double grip_y) {
    const Hold hold = hold_at(box, at, grip_x, grip_y);
    const bool sideways = hold.left || hold.right, upright = hold.top || hold.bottom;
    if (sideways != upright) return sideways ? CUI_CURSOR_RESIZE_EW : CUI_CURSOR_RESIZE_NS;
    return sideways || (hold.near && box != kWholePicture) ? CUI_CURSOR_MOVE : CUI_CURSOR_ARROW;
}

}  // namespace

CropBox drag_box(const CropBox& box, cv::Point2d start, cv::Point2d now, double grip_x, double grip_y) {
    now = {std::clamp(now.x, 0.0, 1.0), std::clamp(now.y, 0.0, 1.0)};
    const auto [x, y, w, h] = box;
    const Hold hold = hold_at(box, start, grip_x, grip_y);
    if (hold.edge()) {
        double left = x, top = y, right = x + w, bottom = y + h;
        if (hold.left)
            left = std::min(now.x, right - kMinCrop);
        else if (hold.right)
            right = std::max(now.x, left + kMinCrop);
        if (hold.top)
            top = std::min(now.y, bottom - kMinCrop);
        else if (hold.bottom)
            bottom = std::max(now.y, top + kMinCrop);
        return {left, top, right - left, bottom - top};
    }
    if (hold.near && box != kWholePicture)
        return {std::min(1 - w, std::max(0.0, x + now.x - start.x)), std::min(1 - h, std::max(0.0, y + now.y - start.y)), w, h};
    const double new_w = std::max(kMinCrop, std::abs(now.x - start.x)), new_h = std::max(kMinCrop, std::abs(now.y - start.y));
    return {std::min(1 - new_w, std::min(start.x, now.x)), std::min(1 - new_h, std::min(start.y, now.y)), new_w, new_h};
}

void CameraCropEditor::cancel_drag() {
    start_.reset();
    box_.reset();
}

void CameraCropEditor::clear() {
    cancel_drag();
    held_ = false;
    geometry_.reset();
    picture_.release();
    next_refresh_ = 0;
}

void CameraCropEditor::change(const std::function<void(CameraConfig&)>& change) {
    next_refresh_ = 0;
    store_.edit([&](Config& config) { config.edit_camera(eye_, change); }, true);
}

void CameraCropEditor::refresh(const CameraConfig& camera, const std::string& mode, const cv::Mat& raw) {
    if (raw.empty()) {
        cancel_drag();
        geometry_.reset();
        picture_.release();
        return;
    }
    const Pose pose = pose_of(camera);
    Geometry geometry{camera.capture_source, mode, raw.cols, raw.rows, pose.turn, pose.flip_h, pose.flip_v};
    if (geometry != geometry_) {
        cancel_drag();
        geometry_ = std::move(geometry);
    }
    // Split first, then turn and flip only the thumbnail
    const cv::Mat frame = eye_frame(raw, mode, eye_ == EyeId::Left, 0);
    const double scale = 2.0 * static_cast<double>(size_) / std::max(frame.cols, frame.rows);  // sharp on a dense screen
    const auto side = [&](int length) { return std::max(1, static_cast<int>(std::lround(length * std::min(scale, 1.0)))); };
    cv::Mat small;
    cv::resize(frame, small, {side(frame.cols), side(frame.rows)}, 0, 0, cv::INTER_AREA);
    picture_ = eye_frame(small, "standard", true, pose.turn, NextView{std::nullopt, pose.flip_h, pose.flip_v});
    version_++;
}

void CameraCropEditor::canvas(cui_ctx* ctx, const CameraConfig& camera) {
    const auto square = ui::stack(ctx, {.width = CUI_PX(size_), .height = CUI_PX(size_), .align = CUI_ALIGN_CENTER,
                                        .justify = CUI_JUSTIFY_CENTER, .bg = theme::colors(ctx).surface, .radius = 8});
    if (picture_.empty()) {
        held_ = false;
        const auto pad = ui::column(ctx, {.width = CUI_FILL, .pad_x = 8});
        ui::muted(ctx, tr("next_crop.no_picture"), {.align = CUI_TEXT_CENTER, .width = CUI_FILL});
        return;
    }
    const float fit = size_ / static_cast<float>(std::max(picture_.cols, picture_.rows));
    Painted painted{.box = box_.value_or(stored_box(camera)),
                    .width = static_cast<float>(picture_.cols) * fit,
                    .height = static_cast<float>(picture_.rows) * fit};
    ui::image(ctx, "picture", picture_, version_, {.width = painted.width, .height = painted.height});

    auto& shown = *static_cast<Painted*>(cui_frame_alloc(ctx, sizeof(Painted)));  // painted at the end of the frame
    const cui_canvas_result area = cui_canvas(ctx, "crop", CUI_FILL, CUI_FILL, paint_box, &shown, 0);
    const auto along = [](float at, float length) {
        // The last visible pixel must be able to restore the full extent
        return at >= length - 1 && at <= length ? 1.0 : static_cast<double>(at / length);
    };
    const cv::Point2d at{along(area.mouse.x - (size_ - painted.width) / 2, painted.width),
                         along(area.mouse.y - (size_ - painted.height) / 2, painted.height)};
    const double grip_x = kGrip / static_cast<double>(painted.width), grip_y = kGrip / static_cast<double>(painted.height);

    const bool went_down = area.pressed && !held_;
    held_ = area.pressed;
    if (went_down) {
        const bool inside = at.x >= 0 && at.x <= 1 && at.y >= 0 && at.y <= 1;
        box_.reset();
        start_ = inside ? std::optional(at) : std::nullopt;
        before_ = stored_box(camera);
    } else if (start_) {
        if (at != *start_ || box_) box_ = drag_box(before_, *start_, at, grip_x, grip_y);
        // Stored once, at the end: NEXT starts its frame history again after a change
        if (!area.pressed && box_) {
            const Pose pose = pose_of(camera);
            std::optional<CropBox> crop = clean_crop(crop_from_seen(*box_, pose.turn, pose.flip_h, pose.flip_v));
            if (crop)
                for (double& v : *crop) v = std::round(v * 1e4) / 1e4;
            painted.box = *box_;
            cancel_drag();  // before the save, which may throw
            change([&](CameraConfig& c) { c.next_crop = crop; });
        }
        if (!area.pressed) cancel_drag();
    }
    if (box_) painted.box = *box_;
    shown = painted;
    if (area.pressed || area.hovered)
        cui_set_cursor(ctx, start_ ? cursor_for(before_, *start_, grip_x, grip_y) : cursor_for(painted.box, at, grip_x, grip_y));
}

void CameraCropEditor::buttons(cui_ctx* ctx, const CameraConfig& camera) {
    const std::string& reset = tr("next_crop.reset");
    const cui_theme& look = *cui_theme_get(ctx);
    const float reset_width = std::ceil(cui_measure_text(ctx, CUI_FONT_MEDIUM, look.text_body, reset.c_str(), -1).width) + 30;
    const auto column = ui::column(ctx, {.width = CUI_PX(std::max(2 * look.control_md + 6, reset_width)), .gap = 6});
    const auto usable = ui::enabled(ctx, !is_quest_source(camera.capture_source));
    const auto turn = [&](bool clockwise) {
        change([&](CameraConfig& c) {
            c.rotation_angle = next_rotation(quarter_turn(c.rotation_angle), clockwise, c.next_flip_h, c.next_flip_v);
        });
    };
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 6});
        if (ui::icon_button(ctx, "turn left", icons::Drawn::TurnLeft, {.width = CUI_FILL, .tooltip = tr("next_crop.turn_left")})) turn(false);
        if (ui::icon_button(ctx, "turn right", icons::Drawn::TurnRight, {.width = CUI_FILL, .tooltip = tr("next_crop.turn_right")})) turn(true);
    }
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 6});
        const auto shown = [](bool on) { return on ? ui::Look::Accent : ui::Look::Normal; };
        if (ui::icon_button(ctx, "flip h", icons::Drawn::FlipHorizontal,
                            {.look = shown(camera.next_flip_h), .width = CUI_FILL, .tooltip = tr("next_crop.flip_h")}))
            change([](CameraConfig& c) { c.next_flip_h = !c.next_flip_h; });
        if (ui::icon_button(ctx, "flip v", icons::Drawn::FlipVertical,
                            {.look = shown(camera.next_flip_v), .width = CUI_FILL, .tooltip = tr("next_crop.flip_v")}))
            change([](CameraConfig& c) { c.next_flip_v = !c.next_flip_v; });
    }
    if (ui::button(ctx, reset, {.width = CUI_FILL, .id = "reset", .tooltip = tr("next_crop.reset_tip")})) change(reset_view);
}

void CameraCropEditor::frame(cui_ctx* ctx, const Config& config, const std::function<cv::Mat()>& picture) {
    const CameraConfig& camera = config.camera(eye_);
    const double now = now_s();
    if (now >= next_refresh_) {
        next_refresh_ = now + 0.9 / static_cast<double>(kRefreshHz);
        refresh(camera, eye_ ? config.settings.gui_setup_mode : "standard", is_quest_source(camera.capture_source) ? cv::Mat{} : picture());
    }
    const auto row = ui::row(ctx, {.gap = 12});
    canvas(ctx, camera);
    buttons(ctx, camera);
}

NextCropEditor::NextCropEditor(ConfigStore& store, PictureSource picture) : store_(store), picture_(std::move(picture)) {}

void NextCropEditor::cancel_drag() {
    left_.clear();
    right_.clear();
}

void NextCropEditor::frame(cui_ctx* ctx) {
    bool on = store_.get()->settings.gui_next_crop_enabled;
    if (ui::checkbox(ctx, tr("next_crop.enable"), on, {.id = "crop", .tooltip = tr("next_crop.enable_tip")})) {
        // At once, like the eye controls
        store_.update({{"gui_next_crop_enabled", on}}, true);
    }
    if (!on) return cancel_drag();

    ConfigPtr config = store_.get();
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 32, .align = CUI_ALIGN_START});
        for (const EyeId eye : {EyeId::Left, EyeId::Right}) {
            if (is_quest_source(config->eye(eye).capture_source)) continue;
            const auto id = ui::id_scope(ctx, static_cast<int>(eye));
            const auto column = ui::column(ctx, {.width = CUI_FILL, .gap = cui_viewport_size(ctx).y < 680 ? 4.0f : 10.0f});
            ui::text(ctx, tr(eye == EyeId::Left ? "algo_widget.left_eye" : "algo_widget.right_eye"), {.bold = true});
            auto& editor = eye == EyeId::Left ? left_ : right_;
            editor.frame(ctx, *config, [&] { return picture_(eye); });
        }
    }
    ui::muted(ctx, tr("next_crop.hint"));
}

}  // namespace etvr
