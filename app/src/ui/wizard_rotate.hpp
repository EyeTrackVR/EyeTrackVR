// The setup wizard's rotation step: each eye's live picture as NEXT gets it, with buttons to turn and mirror it
#pragma once
#include <cui/cui.h>

#include <array>
#include <cstdint>
#include <memory>
#include <opencv2/core/mat.hpp>
#include <optional>
#include <string>
#include <string_view>

#include "core/config.hpp"
#include "core/eye.hpp"
#include "pipeline/eye_runtime.hpp"
#include "pipeline/tracking_controller.hpp"
#include "trackers/img_utils.hpp"

namespace etvr {

// This eye's part of a camera picture, turned and mirrored, scaled to fit a square of box pixels. mode: the setup mode
cv::Mat wizard_preview(const cv::Mat& picture, std::string_view mode, EyeId eye, double degrees, int box, const std::optional<NextView>& view);

class WizardRotate {
public:
    static constexpr float kLargest = 260, kSmallest = 100;  // side of a picture
    static constexpr double kFrameWaitS = 5;                 // without a picture for this long: it says that it waits

    // Both must outlive this
    WizardRotate(ConfigStore& config, TrackingController& tracking) : config_(config), tracking_(tracking) {}
    WizardRotate(const WizardRotate&) = delete;

    bool any_camera() const;
    // mode: the setup mode. room: the step's height less that of its content in the last frame. The pictures get smaller when
    // the window is too short, so that the buttons stay in view
    void frame(cui_ctx* ctx, std::string_view mode, float room);
    // Takes no more pictures until the next frame()
    void leave();

private:
    struct Eye {
        EyeId id;
        std::unique_ptr<FrameTap> tap;
        const Camera* camera = nullptr;  // of the tap
        double tapped = 0, seen = 0;     // when the tap was made, and when the last picture came
        cv::Mat raw;                     // the camera's newest picture
        // What the picture on screen was made from
        struct Pose {
            std::string mode;
            int degrees = 0, box = 0;
            std::optional<NextView> view;
            bool operator==(const Pose&) const = default;
        };
        Pose pose;
        cv::Mat shown;
        uint64_t version = 0;
    };

    void refresh(Eye& eye, const Config& config, std::string_view mode, int pixels);
    void eye_column(cui_ctx* ctx, Eye& eye, const Config& config);
    void turn(EyeId eye, bool clockwise);
    void mirror(EyeId eye, bool on);

    ConfigStore& config_;
    TrackingController& tracking_;
    std::array<Eye, 2> eyes_{Eye{.id = EyeId::Left}, Eye{.id = EyeId::Right}};
    float box_ = kLargest;
};

}  // namespace etvr
