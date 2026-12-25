#include "ui/wizard_rotate.hpp"

#include <algorithm>
#include <cmath>
#include <opencv2/imgproc.hpp>
#include <vector>

#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "next/next_view.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace {

const log::Logger logger("setup_wizard");

constexpr double kRetapS = 1;  // a camera that was restarted has let go of the tap
constexpr float kExampleWidth = 252, kExampleHeight = 52;

// ---- The example: both eyes with their outer corners low (right) and high (wrong), as a camera picture shows them ----

void draw_example_eye(cui_ctx* ctx, cui_vec2 centre, float degrees, const theme::Palette& colors) {
    constexpr float kHalfWidth = 16, kLid = 7.5f, kPast = 7;
    constexpr int kSteps = 24;
    const float c = std::cos(degrees * 3.14159265f / 180), s = std::sin(degrees * 3.14159265f / 180);
    const auto at = [&](float x, float y) { return cui_vec2{centre.x + x * c - y * s, centre.y + x * s + y * c}; };
    cui_draw_line(ctx, at(-kHalfWidth - kPast, 0), at(kHalfWidth + kPast, 0), 1.4f, colors.border);
    // An almond: a full upper lid and a flatter lower one, meeting at the corners
    std::vector<cui_vec2> outline;
    const auto lid = [&](int step) { return 1 - std::pow(2.0f * static_cast<float>(step) / kSteps - 1, 2.0f); };
    const auto across = [&](int step) { return kHalfWidth * (2.0f * static_cast<float>(step) / kSteps - 1); };
    for (int i = 0; i <= kSteps; i++) outline.push_back(at(across(i), -kLid * std::pow(lid(i), 0.75f)));
    for (int i = kSteps - 1; i > 0; i--) outline.push_back(at(across(i), kLid * 0.75f * std::pow(lid(i), 0.85f)));
    cui_draw_polygon(ctx, outline.data(), static_cast<int>(outline.size()), colors.bg);
    cui_draw_circle(ctx, centre, 4.6f, colors.accent);
    cui_draw_polyline(ctx, outline.data(), static_cast<int>(outline.size()), 1.6f, colors.fg, true);
}

void draw_example(cui_ctx* ctx, cui_rect rect, void*) {
    const theme::Palette& colors = theme::colors(ctx);
    const float y = rect.y + rect.h / 2;
    const auto pair = [&](float x, float tilt, const char* mark, cui_color color) {
        draw_example_eye(ctx, {x + 24, y}, -tilt, colors);
        draw_example_eye(ctx, {x + 72, y}, tilt, colors);
        cui_draw_icon(ctx, mark, {x + 98, y - 9, 18, 18}, 15, color);
    };
    pair(rect.x, 22, CUI_ICON_CHECK, colors.wide_point);
    pair(rect.x + 134, -22, CUI_ICON_X, colors.blink_point);
}

}  // namespace

cv::Mat wizard_preview(const cv::Mat& picture, std::string_view mode, EyeId eye, double degrees, int box, const std::optional<NextView>& view) {
    const cv::Mat seen = eye_frame(picture, mode, eye == EyeId::Left, degrees, view);
    if (seen.empty()) return {};
    const double scale = static_cast<double>(box) / std::max(seen.cols, seen.rows);
    const auto side = [&](int length) { return std::max(1, static_cast<int>(std::lround(length * scale))); };
    cv::Mat out;
    cv::resize(seen, out, {side(seen.cols), side(seen.rows)}, 0, 0, scale < 1 ? cv::INTER_AREA : cv::INTER_LINEAR);
    return out;
}

bool WizardRotate::any_camera() const {
    const ConfigPtr config = config_.get();
    return has_source(config->left_eye.capture_source) || has_source(config->right_eye.capture_source);
}

void WizardRotate::leave() {
    for (Eye& eye : eyes_) eye = Eye{.id = eye.id, .version = eye.version};
}

void WizardRotate::refresh(Eye& eye, const Config& config, std::string_view mode, int pixels) {
    Camera& camera = tracking_.eye(eye.id).camera();
    const double now = now_s();
    if (!eye.tap || eye.camera != &camera || now - std::max(eye.seen, eye.tapped) > kRetapS) {
        eye.tap.reset();
        eye.tap = std::make_unique<FrameTap>(camera);
        eye.camera = &camera;
        eye.tapped = now;
    }
    bool fresh = false;
    if (std::optional<CameraFrame> frame = eye.tap->take()) {
        eye.raw = std::move(frame->image);
        eye.seen = now;
        fresh = true;
    }
    if (eye.raw.empty()) return;
    if (now - eye.seen > kFrameWaitS) {
        eye.raw.release();
        eye.shown.release();
        return;
    }
    const CameraConfig& settings = config.eye(eye.id);
    Eye::Pose pose{std::string(mode), settings.rotation_angle, pixels, next_view(config.settings, settings)};
    if (!fresh && pose == eye.pose) return;
    try {
        eye.shown = wizard_preview(eye.raw, mode, eye.id, pose.degrees, pixels, pose.view);
        eye.version++;
    } catch (const cv::Exception& e) {
        logger.debug("Could not show the camera picture: {}", e.what());
    }
    eye.pose = std::move(pose);
}

void WizardRotate::turn(EyeId eye, bool clockwise) {
    config_.edit(
        [&](Config& config) {
            const std::optional<NextView> view = next_view(config.settings, config.eye(eye));
            int& angle = config.eye(eye).rotation_angle;
            angle = next_rotation(angle, clockwise, view && view->flip_h, view && view->flip_v);
        },
        true);
}

void WizardRotate::mirror(EyeId eye, bool on) {
    config_.edit([&](Config& config) { config.eye(eye).next_flip_h = on; }, true);
}

void WizardRotate::eye_column(cui_ctx* ctx, Eye& eye, const Config& config) {
    const auto id = ui::id_scope(ctx, static_cast<int>(eye.id));
    // Centred in its half of the page
    const auto half = ui::column(ctx, {.width = CUI_FILL, .align = CUI_ALIGN_CENTER});
    const auto column = ui::column(ctx, {.width = CUI_PX(box_), .gap = 8});
    ui::text(ctx, tr(eye.id == EyeId::Left ? "wizard.check_left_eye" : "wizard.check_right_eye"), {.bold = true});
    {
        // A fixed square, so the buttons below don't move as pictures come and go
        const auto square = ui::stack(ctx, {.width = CUI_PX(box_), .height = CUI_PX(box_), .align = CUI_ALIGN_CENTER,
                                            .justify = CUI_JUSTIFY_CENTER, .bg = theme::colors(ctx).surface, .radius = 8});
        if (eye.shown.empty()) {
            const auto pad = ui::column(ctx, {.width = CUI_FILL, .pad_x = 12});
            ui::muted(ctx, tr("wizard.rotate_waiting"), {.align = CUI_TEXT_CENTER, .width = CUI_FILL});
        } else {
            const float fit = box_ / static_cast<float>(std::max(eye.shown.cols, eye.shown.rows));
            ui::image(ctx, "picture", eye.shown, eye.version,
                      {.width = static_cast<float>(eye.shown.cols) * fit, .height = static_cast<float>(eye.shown.rows) * fit, .radius = 8});
        }
    }
    // One row as wide as the picture: a quarter turn each way, and the mirror
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 6});
    const bool mirrored = config.eye(eye.id).next_flip_h;
    try {
        if (ui::icon_button(ctx, "ccw", icons::Drawn::TurnLeft, {.width = CUI_FILL})) turn(eye.id, false);
        if (ui::icon_button(ctx, "cw", icons::Drawn::TurnRight, {.width = CUI_FILL})) turn(eye.id, true);
        if (ui::icon_button(ctx, "mirror", icons::Drawn::FlipHorizontal,
                            {.look = mirrored ? ui::Look::Accent : ui::Look::Normal, .width = CUI_FILL, .tooltip = tr("wizard.rotate_mirror")}))
            mirror(eye.id, !mirrored);
    } catch (const std::exception& e) {
        logger.warning("Could not save the camera's rotation: {}", e.what());
    }
}

void WizardRotate::frame(cui_ctx* ctx, std::string_view mode, float room) {
    ui::text(ctx, tr("wizard.rotate_intro"), {.width = CUI_FILL});
    {
        // Cameras mounted at an angle: which way the leftover tilt should go, in words and as a picture
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 14});
        ui::muted(ctx, tr("wizard.rotate_tilt_hint"), {.width = CUI_FILL});
        cui_canvas(ctx, "example", CUI_PX(kExampleWidth), CUI_PX(kExampleHeight), draw_example, nullptr, 0);
    }
    if (!any_camera()) {
        ui::muted(ctx, tr("wizard.rotate_no_camera"), {.size = cui_theme_get(ctx)->text_body, .width = CUI_FILL});
        return;
    }
    const cui_id shown = cui_make_id(ctx, "eyes");
    if (cui_get_rect(ctx, shown).h > 0) {
        const float box = std::clamp(std::floor(box_ + room), kSmallest, kLargest);
        if (box != box_) cui_request_redraw(ctx);
        box_ = box;
    }
    const ConfigPtr config = config_.get();
    const int pixels = static_cast<int>(std::lround(box_ * cui_dpi_scale(ctx)));
    const auto row = ui::row(ctx, {.id = "eyes", .width = CUI_FILL, .gap = 16, .align = CUI_ALIGN_START});
    for (Eye& eye : eyes_) {
        if (!has_source(config->eye(eye.id).capture_source)) continue;
        refresh(eye, *config, mode, pixels);
        eye_column(ctx, eye, *config);
    }
}

}  // namespace etvr
