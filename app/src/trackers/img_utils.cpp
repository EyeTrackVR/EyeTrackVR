#include "trackers/img_utils.hpp"

#include <algorithm>
#include <cmath>

#include <opencv2/imgproc.hpp>

namespace etvr {

cv::Mat crop_frame(const cv::Mat& frame, const std::optional<std::array<double, 4>>& crop) {
    if (!crop || frame.empty()) return frame;
    const auto [x, y, w, h] = *crop;
    const auto pixel = [](double fraction, int size) { return static_cast<int>(std::nearbyint(std::clamp(fraction, 0.0, 1.0) * size)); };
    const int left = std::min(frame.cols - 1, pixel(x, frame.cols));
    const int top = std::min(frame.rows - 1, pixel(y, frame.rows));
    const int right = std::max(left + 1, pixel(x + w, frame.cols));
    const int bottom = std::max(top + 1, pixel(y + h, frame.rows));
    return frame(cv::Rect(left, top, right - left, bottom - top));
}

int quarter_turn(double angle) {
    if (!std::isfinite(angle)) return 0;
    const int turns = static_cast<int>(std::fmod(std::nearbyint(angle / 90.0), 4.0));
    return (turns + 4) % 4 * 90;
}

cv::Mat eye_frame(const cv::Mat& frame, std::string_view setup_mode, bool left, double angle, const std::optional<NextView>& view) {
    cv::Mat picture = frame;
    if (setup_mode == "bigscreen") {
        const int middle = frame.cols / 2;
        picture = left ? frame.colRange(0, middle) : frame.colRange(middle, frame.cols);
    }
    if (view) picture = crop_frame(picture, view->crop);

    // A quarter turn is a transpose and then a flip. The view's flips join that flip, so mirroring costs no pass of its own
    const int turn = quarter_turn(angle);
    const bool transpose = turn == 90 || turn == 270;
    bool flip_h = turn == 180 || turn == 270;
    bool flip_v = turn == 90 || turn == 180;
    if (view) {
        flip_h = flip_h != view->flip_h;
        flip_v = flip_v != view->flip_v;
    }
    if (transpose) {
        cv::Mat turned;
        cv::transpose(picture, turned);
        picture = turned;
    }
    if (flip_h || flip_v) {
        // In place only on the transposed copy: the camera's frame is shared
        cv::Mat flipped = transpose ? picture : cv::Mat();
        cv::flip(picture, flipped, flip_h && flip_v ? -1 : flip_h ? 1 : 0);
        picture = flipped;
    }
    return picture;
}

}  // namespace etvr
