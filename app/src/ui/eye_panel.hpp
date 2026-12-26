// One eye on the Tracking page: its picture, status and output, or its crop box in Cropping mode (camera_widget.py's widgets)
#pragma once
#include <cui/cui.h>

#include <cstdint>
#include <functional>
#include <opencv2/core/mat.hpp>
#include <optional>
#include <string>

#include "core/config.hpp"
#include "core/eye.hpp"
#include "pipeline/eye_runtime.hpp"
#include "pipeline/roi_crop.hpp"
#include "pipeline/tracking_controller.hpp"

namespace etvr {

class EyePanel {
public:
    // store and tracking must outlive this
    EyePanel(EyeId eye, ConfigStore& store, TrackingController& tracking);

    EyeId eye() const { return eye_; }
    const std::string& name() const;  // translated

    // Stacked on Tracking, side by side on Algorithms. Keep the last picture when the window loses focus.
    void tracking_view(cui_ctx* ctx, float width, bool live, bool side_by_side = false);
    static float tracking_view_height(float size, bool small);

    // Rotation, and the camera picture to draw the crop box on, in the given space
    void cropping_view(cui_ctx* ctx, const CameraConfig& camera, float width, float height, bool live);
    // Not in Cropping mode: forgets the camera picture and a drag that did not end, so the next time begins anew
    void end_cropping();

private:
    void picture(cui_ctx* ctx, float size, const std::string& status, bool no_camera);
    void rotation_controls(cui_ctx* ctx, const CameraConfig& camera);
    void crop_box(cui_ctx* ctx, float width, float height);
    void no_picture(cui_ctx* ctx, const EyeReadout& readout, float side);
    void change(const std::function<void(CameraConfig&)>& change);

    const EyeId eye_;
    ConfigStore& store_;
    TrackingController& tracking_;

    std::optional<EyePreview> preview_;
    uint64_t preview_version_ = 0;

    RoiEditor editor_;
    cv::Mat frame_;       // the camera's last one
    cv::Mat turned_;      // frame_ as the editor shows it
    uint64_t turned_version_ = 0;
    int turned_angle_ = 0;
    bool turned_padding_ = false;
    cv::Rect roi_;        // the stored crop box that the editor's belongs to
    double frame_at_ = 0;  // when the last one came, or was asked for again
    std::optional<cv::Point2d> pointer_;  // where the drag was last
};

}  // namespace etvr
