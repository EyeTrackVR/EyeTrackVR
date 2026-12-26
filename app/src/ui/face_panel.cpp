#include "ui/face_panel.hpp"

#include <algorithm>
#include <opencv2/imgproc.hpp>

#include "core/i18n.hpp"
#include "trackers/img_utils.hpp"
#include "ui/widgets.hpp"

namespace etvr {

CaptureSource FacePanel::chosen(const Config& config) const {
    return draft_ ? normalize_camera_input(*draft_, tracking_.source_labels()) : config.face_camera->capture_source;
}

bool FacePanel::source_field(cui_ctx* ctx) {
    const ConfigPtr config = config_.get();
    const SourceMap& labels = tracking_.source_labels();
    const std::string& none = tr("camera.status_no_camera");
    std::string value = draft_.value_or(source_text(config->face_camera->capture_source));
    if (const auto* label = labels.label_of(value); label && !draft_) value = *label;
    std::vector<std::string> choices{none};
    for (const auto& [label, address] : labels.entries())
        if (usable_face_source(normalize_camera_input(address, {}), *config)) choices.push_back(label);

    const auto field = ui::column(ctx, {.width = CUI_FILL, .gap = 4});
    ui::text(ctx, tr("face.title"), {.width = CUI_FILL});
    const ui::Edit edit = ui::combo(ctx, "face source", value, choices, {.placeholder = none});
    if (edit.changed) draft_ = value == none ? std::string() : value;
    const CaptureSource next = chosen(*config);
    if (has_source(next) && !usable_face_source(next, *config))
        ui::text(ctx, tr("face.separate_camera"), {.color = CUI_COLOR_DANGER, .width = CUI_FILL});
    return edit.submitted;
}

void FacePanel::apply() {
    const ConfigPtr config = config_.get();
    const CaptureSource next = chosen(*config);
    if (has_source(next) && !usable_face_source(next, *config)) return;
    draft_.reset();
    if (next == config->face_camera->capture_source) return;
    face_.request_stop();
    editor_.clear();
    picture_.release();
    config_.edit([&](Config& c) { c.edit_camera(std::nullopt, [&](CameraConfig& camera) { camera.capture_source = next; }); }, true);
}

void FacePanel::tracking_view(cui_ctx* ctx, float width, bool live) {
    const ConfigPtr config = config_.get();
    const CameraConfig& camera = *config->face_camera;
    if (!this->live()) {
        picture_.release();
    } else if (const cv::Mat raw = live ? face_.picture() : cv::Mat(); !raw.empty()) {
        // What the tracker gets, at most twice the size: sharp on a dense screen
        const cv::Mat seen = eye_frame(raw, "standard", false, camera.rotation_angle,
                                       NextView{clean_crop(camera.next_crop), camera.next_flip_h, camera.next_flip_v});
        const double scale = std::min(1.0, 2.0 * static_cast<double>(width) / std::max(seen.cols, seen.rows));
        cv::Mat small;
        cv::resize(seen, small, {std::max(1, cvRound(seen.cols * scale)), std::max(1, cvRound(seen.rows * scale))}, 0, 0, cv::INTER_AREA);
        picture_ = small;
        version_++;
    }

    const auto scope = ui::id_scope(ctx, "face");
    const bool compact = cui_viewport_size(ctx).y < 680;
    const auto column = ui::column(ctx, {.width = CUI_PX(width), .gap = compact ? 6.0f : 10.0f});
    {
        const auto line = ui::row(ctx, {.width = CUI_FILL, .min_height = 18});
        ui::text(ctx, tr("face.title"), {.bold = true, .nowrap = true});
    }
    {
        const auto square = ui::stack(ctx, {.width = CUI_PX(width), .height = CUI_PX(width), .align = CUI_ALIGN_CENTER,
                                            .justify = CUI_JUSTIFY_CENTER, .bg = theme::colors(ctx).surface, .radius = 8});
        if (!picture_.empty()) {
            const float fit = width / static_cast<float>(std::max(picture_.cols, picture_.rows));
            ui::image(ctx, "picture", picture_, version_, {.width = static_cast<float>(picture_.cols) * fit,
                                                           .height = static_cast<float>(picture_.rows) * fit, .radius = 8});
        } else if (!usable_face_source(camera.capture_source, *config)) {
            ui::icon(ctx, CUI_ICON_CAMERA, 24, CUI_COLOR_TEXT_MUTED);
        } else {
            const auto pad = ui::column(ctx, {.width = CUI_FILL, .pad_x = 14});
            ui::muted(ctx, tr(face_.status() == CameraState::Disconnected ? "camera.status_reconnecting" : "camera.status_connecting"),
                      {.size = 13, .align = CUI_TEXT_CENTER, .width = CUI_FILL});
        }
    }
    if (!face_.has_model()) ui::muted(ctx, tr("face.no_model"), {.size = 13, .align = CUI_TEXT_CENTER, .width = CUI_FILL});
}

void FacePanel::cropping_view(cui_ctx* ctx) {
    const auto scope = ui::id_scope(ctx, "face");
    const auto column = ui::column(ctx, {.width = CUI_FILL, .gap = cui_viewport_size(ctx).y < 680 ? 4.0f : 10.0f});
    ui::text(ctx, tr("face.title"), {.bold = true});
    editor_.frame(ctx, *config_.get(), [this] { return face_.picture(); });
}

}  // namespace etvr
