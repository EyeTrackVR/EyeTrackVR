// Image helpers (utils/img_utils.py) and the part of utils/next_view.py they need
#pragma once
#include <array>
#include <optional>
#include <string_view>

#include <opencv2/core.hpp>

namespace etvr {

// The part of img from (x, y) to (x2, y2), clipped to the image. Always a copy. keep_size stretches a clipped part back to
// the requested size. Empty when nothing of it is inside the image
cv::Mat safe_crop(const cv::Mat& img, int x, int y, int x2, int y2, bool keep_size = false);

// What NEXT's picture gets besides the rotation. Which one applies is decided by next/next_view
struct NextView {
    std::optional<std::array<double, 4>> crop;  // x, y, w, h as fractions of the picture, already cleaned
    bool flip_h = false;                        // after the rotation
    bool flip_v = false;

    bool operator==(const NextView&) const = default;
};

// The part of frame in crop, at least one pixel each way. A view into frame's pixels, not a copy
cv::Mat crop_frame(const cv::Mat& frame, const std::optional<std::array<double, 4>>& crop);

// A camera's rotation_angle (degrees counter-clockwise, any value) as the nearest of 0, 90, 180 and 270; 0 when not finite
int quarter_turn(double angle);

// This eye's camera picture as NEXT sees it: its half of the frame when setup_mode (Settings::gui_setup_mode) is "bigscreen",
// then the view's crop, the quarter turn and the view's flips. frame is never changed, but the result can share its pixels:
// don't draw on it
cv::Mat eye_frame(const cv::Mat& frame, std::string_view setup_mode, bool left, double angle,
                  const std::optional<NextView>& view = std::nullopt);

}  // namespace etvr
