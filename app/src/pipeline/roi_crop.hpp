// The classic trackers' region of interest (ROI): cutting it out of a frame, and drawing it in Cropping mode
// NEXT never uses it: it gets the whole picture
#pragma once
#include <optional>

#include <opencv2/core.hpp>

#include "core/config.hpp"
#include "core/eye.hpp"

namespace etvr {

// ROI fields of a camera, in pixels of its unrotated picture. The rotation turns the picture around the ROI's centre
inline cv::Rect roi_of(const CameraConfig& camera) {
    return {camera.roi_window_x, camera.roi_window_y, camera.roi_window_w, camera.roi_window_h};
}
void set_roi(CameraConfig& camera, const cv::Rect& roi);

// This eye's half of a Bigscreen frame: the ROI used until the user draws one
cv::Rect bigscreen_default_roi(cv::Size frame, bool left);

// EyeProcessor.capture_crop_rotate_image. One per tracking thread: keeps the last warp matrix
class RoiCropper {
public:
    // The turned ROI of bgr (CV_8UC3, not changed). What lies outside the frame gets the average colour of the rest.
    // Shares bgr's pixels when nothing had to be turned: don't draw on it. Empty when the crop failed (logged at debug)
    cv::Mat crop(const cv::Mat& bgr, const CameraConfig& camera);

private:
    struct Key {
        cv::Rect roi;
        int angle = 0;
        cv::Size frame;
        bool operator==(const Key&) const = default;
    };
    std::optional<Key> key_;
    cv::Matx23d matrix_;  // frame to ROI
    bool fits_ = false;
    cv::Mat with_alpha_, warped_;  // reused between frames
};

// Drawing the ROI on the rotated picture, as in Cropping mode. UI thread only, no config access of its own.
// All points and sizes are in pixels of the picture that set_frame returns, before the UI scales it to its canvas
class RoiEditor {
public:
    enum class Handle { None, TopLeft, TopRight, BottomLeft, BottomRight, Top, Bottom, Left, Right };

    // The picture to show for a camera frame: turned by rotation_angle, on gray. With gui_rotation_ui_padding it is a
    // square that fits every angle. The box follows a changed angle or padding, and starts as the camera's stored ROI
    cv::Mat set_frame(const cv::Mat& bgr, const CameraConfig& camera);

    std::optional<cv::Rect2d> box() const;  // to draw; no value before the first frame
    // The resize handle within tolerance of p, corners first. An edge counts along its whole length
    Handle handle_at(cv::Point2d p, double tolerance) const;
    bool pressed() const { return pressed_; }
    std::optional<cv::Point2d> hover() const { return hover_; }  // where to draw the cross hair

    // Mouse button down: grabs a handle, or starts a new box at p
    void press(cv::Point2d p, double tolerance);
    void drag(cv::Point2d p);
    // Mouse button up: the ROI to store (set_roi), clipped to the picture. nullopt: nothing to store (an empty box)
    std::optional<cv::Rect> release(cv::Point2d p);
    void move(cv::Point2d p);  // the pointer, with no button down
    // Forgets the box. The caller stores an all-zero ROI
    void clear();

private:
    void to_polar();
    void from_polar(double angle_rad);

    std::optional<cv::Point2d> a_, b_;  // opposite corners, in any order
    // The box centre around the picture's centre, for angle 0: it stays put when the picture turns
    struct Polar {
        double radius = 0.0;
        double angle = 0.0;
        cv::Size2d size;
    };
    std::optional<Polar> polar_;
    std::optional<cv::Point2d> center_;  // of the picture
    cv::Size padded_, clip_size_;
    cv::Point clip_pos_, image_pos_;
    double rotation_deg_ = 0.0;
    bool pressed_ = false;
    Handle grabbed_ = Handle::None;
    cv::Rect2d grabbed_box_;
    std::optional<cv::Point2d> hover_;
};

}  // namespace etvr
