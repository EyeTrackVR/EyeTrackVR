#include "ui/face_page.hpp"

#include "core/i18n.hpp"
#include "ui/widgets.hpp"

namespace etvr {

const std::string& FacePage::title() const { return tr("nav.face"); }

PageStyle FacePage::style() const {
    const bool live = face_.status() == CameraState::Connected;
    return {.icon = CUI_ICON_CAMERA, .refresh_hz = live ? CameraCropEditor::kRefreshHz : 0};
}

void FacePage::on_hide() {
    editor_.clear();
    draft_.reset();
}

bool FacePage::source(cui_ctx* ctx, const Config& config) {
    const SourceMap& labels = tracking_.source_labels();
    const std::string& none = tr("camera.status_no_camera");
    const CaptureSource& saved = config.face_camera->capture_source;
    std::string value = source_text(saved);
    if (draft_) value = *draft_;
    else if (const auto* label = labels.label_of(value)) value = *label;
    std::vector<std::string> choices{none};
    for (const auto& [label, address] : labels.entries())
        if (usable_face_source(normalize_camera_input(address, {}), config)) choices.push_back(label);

    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 8});
    const ui::Edit edit = ui::combo(ctx, "source", value, choices, {.placeholder = none});
    if (edit.changed) draft_ = value == none ? std::string() : value;
    if (ui::button(ctx, tr("tracking.scan_btn"), {.busy = *scanning_, .id = "scan", .tooltip = tr("tracking.scan_btn_tip")})) {
        *scanning_ = true;
        tracking_.scan([scanning = scanning_](const SourceMap&, bool done) { *scanning = !done; });
    }
    const CaptureSource next = draft_ ? normalize_camera_input(*draft_, labels) : saved;
    const bool valid = !has_source(next) || usable_face_source(next, config);
    const bool connect = ui::button(ctx, tr("tracking.connect_btn"), {.look = ui::Look::Accent, .enabled = valid, .id = "connect"});
    if ((edit.submitted || connect) && valid) {
        draft_.reset();
        if (next == saved) return true;
        face_.request_stop();
        editor_.clear();
        config_.edit([&](Config& c) { c.edit_camera(std::nullopt, [&](CameraConfig& camera) { camera.capture_source = next; }); }, true);
    }
    return valid;
}

void FacePage::frame(cui_ctx* ctx) {
    const auto page = ui::page(ctx, "face", {.side = 10, .max_width = 720});
    const auto box = ui::section(ctx, tr("face.camera"), {.gap = 14});
    const ConfigPtr config = config_.get();
    const bool valid = source(ctx, *config);
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 20});
    editor_.frame(ctx, *config, [this] { return face_.picture(); });
    const auto status = ui::column(ctx, {.width = CUI_FILL, .gap = 8});
    const auto& saved = config->face_camera->capture_source;
    if (!valid)
        ui::text(ctx, tr("face.separate_camera"), {.color = CUI_COLOR_DANGER, .width = CUI_FILL});
    else if (!draft_ && has_source(saved) && face_.status() != CameraState::Connected)
        ui::text(ctx, tr(face_.status() == CameraState::Disconnected ? "camera.status_reconnecting" : "camera.status_connecting"),
                 {.width = CUI_FILL});
    if (!face_.has_model()) ui::muted(ctx, tr("face.no_model"), {.width = CUI_FILL});
}

}  // namespace etvr
