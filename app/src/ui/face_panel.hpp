// The optional face camera, beside the eyes on Tracking and in the camera view of Advanced
#pragma once
#include "pipeline/face_runtime.hpp"
#include "pipeline/tracking_controller.hpp"
#include "ui/next_crop_editor.hpp"

namespace etvr {

class FacePanel {
public:
    // All must outlive this
    FacePanel(ConfigStore& config, TrackingController& tracking, FaceRuntime& face)
        : config_(config), tracking_(tracking), face_(face) {}

    // True when Enter was pressed or a camera was chosen: call apply()
    bool source_field(cui_ctx* ctx);
    // Stores the field as the face camera, unless an eye uses it. After TrackingController::apply_sources()
    void apply();

    void tracking_view(cui_ctx* ctx, float width, bool live);
    void cropping_view(cui_ctx* ctx);
    void end_cropping() { editor_.clear(); }
    bool live() const { return face_.status() == CameraState::Connected; }

private:
    CaptureSource chosen(const Config& config) const;

    ConfigStore& config_;
    TrackingController& tracking_;
    FaceRuntime& face_;
    CameraCropEditor editor_{config_, std::nullopt};
    std::optional<std::string> draft_;
    cv::Mat picture_;
    uint64_t version_ = 0;
};

}  // namespace etvr
