#pragma once
#include "pipeline/face_runtime.hpp"
#include "pipeline/tracking_controller.hpp"
#include "ui/next_crop_editor.hpp"
#include "ui/page.hpp"

namespace etvr {

class FacePage final : public Page {
public:
    FacePage(ConfigStore& config, TrackingController& tracking, FaceRuntime& face)
        : config_(config), tracking_(tracking), face_(face) {}

    const std::string& title() const override;
    PageStyle style() const override;
    void frame(cui_ctx* ctx) override;
    void on_hide() override;

private:
    bool source(cui_ctx* ctx, const Config& config);

    ConfigStore& config_;
    TrackingController& tracking_;
    FaceRuntime& face_;
    CameraCropEditor editor_{config_, std::nullopt, 256};
    std::optional<std::string> draft_;
    std::shared_ptr<bool> scanning_ = std::make_shared<bool>(false);
};

}  // namespace etvr
