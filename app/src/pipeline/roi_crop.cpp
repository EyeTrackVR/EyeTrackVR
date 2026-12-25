#include "pipeline/roi_crop.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

#include <opencv2/imgproc.hpp>

#include "core/log.hpp"

namespace etvr {
namespace {

const log::Logger logger("roi_crop");

cv::Matx33d with_last_row(const cv::Matx23d& m) { return {m(0, 0), m(0, 1), m(0, 2), m(1, 0), m(1, 1), m(1, 2), 0, 0, 1}; }

// Moves by offset, then turns around center
cv::Matx23d move_and_turn(cv::Point2d offset, cv::Point2d center, double angle_deg) {
    const cv::Matx33d move(1, 0, offset.x, 0, 1, offset.y, 0, 0, 1);
    return cv::getRotationMatrix2D_(center, angle_deg, 1) * move;
}

std::array<cv::Point2d, 4> corners(const cv::Matx33d& m, cv::Size2d size) {
    std::array<cv::Point2d, 4> out;
    size_t i = 0;
    for (const double y : {0.0, size.height}) {
        for (const double x : {0.0, size.width}) {
            const cv::Vec3d p = m * cv::Vec3d(x, y, 1);
            out[i++] = {p[0], p[1]};
        }
    }
    return out;
}

double radians(double degrees) { return degrees * std::numbers::pi / 180.0; }

}  // namespace

void set_roi(CameraConfig& camera, const cv::Rect& roi) {
    camera.roi_window_x = roi.x;
    camera.roi_window_y = roi.y;
    camera.roi_window_w = roi.width;
    camera.roi_window_h = roi.height;
}

cv::Rect bigscreen_default_roi(cv::Size frame, bool left) {
    const int half = frame.width / 2;
    return left ? cv::Rect(0, 0, half, frame.height) : cv::Rect(half, 0, frame.width - half, frame.height);
}

// ---- Cutting it out

cv::Mat RoiCropper::crop(const cv::Mat& bgr, const CameraConfig& camera) try {
    const cv::Rect roi = roi_of(camera);
    if (roi.empty()) return {};
    const bool inside = roi.x >= 0 && roi.y >= 0 && roi.width <= bgr.cols - roi.x && roi.height <= bgr.rows - roi.y;
    if (camera.rotation_angle % 360 == 0 && inside) return bgr(roi);

    const Key key{roi, camera.rotation_angle, bgr.size()};
    if (key_ != key) {
        matrix_ = move_and_turn({-static_cast<double>(roi.x), -static_cast<double>(roi.y)}, {roi.width / 2.0, roi.height / 2.0},
                                camera.rotation_angle);
        const auto in_frame = corners(with_last_row(matrix_).inv(), roi.size());
        fits_ = std::all_of(in_frame.begin(), in_frame.end(), [&](cv::Point2d p) {
            return p.x >= 0 && p.x <= bgr.cols && p.y >= 0 && p.y <= bgr.rows;
        });
        key_ = key;
    }
    cv::Mat out;
    if (fits_) {
        cv::warpAffine(bgr, out, matrix_, roi.size(), cv::INTER_LINEAR, cv::BORDER_CONSTANT, cv::Scalar::all(255));
        return out;
    }

    // Alpha marks how much of a pixel the frame covers
    cv::cvtColor(bgr, with_alpha_, cv::COLOR_BGR2BGRA);
    cv::warpAffine(with_alpha_, warped_, matrix_, roi.size(), cv::INTER_LINEAR, cv::BORDER_CONSTANT, cv::Scalar::all(0));
    const cv::Scalar mean = cv::mean(warped_);
    cv::Matx<uchar, 256, 3> fill;  // by alpha
    for (int c = 0; c < 3; ++c) {
        const double average = mean[3] < 1e-6 ? 0.0 : std::clamp(mean[c] / mean[3], 0.0, 1.0);
        for (int alpha = 0; alpha < 256; ++alpha) fill(alpha, c) = static_cast<uchar>((255 - alpha) * average);
    }
    out.create(roi.size(), CV_8UC3);
    for (int y = 0; y < out.rows; ++y) {
        const auto* from = warped_.ptr<cv::Vec4b>(y);
        auto* to = out.ptr<cv::Vec3b>(y);
        for (int x = 0; x < out.cols; ++x) {
            for (int c = 0; c < 3; ++c) to[x][c] = cv::saturate_cast<uchar>(from[x][c] + fill(from[x][3], c));
        }
    }
    return out;
} catch (const cv::Exception& e) {
    logger.debug("RGBA border blend failed: {}", e.what());
    return {};
}

// ---- Drawing it

cv::Mat RoiEditor::set_frame(const cv::Mat& bgr, const CameraConfig& camera) {
    const cv::Size2d size = bgr.size();
    const double angle = camera.rotation_angle;
    const auto turned = corners(with_last_row(cv::getRotationMatrix2D_(cv::Point2d(size.width / 2, size.height / 2), angle, 1)), size);
    const auto [left, right] = std::minmax_element(turned.begin(), turned.end(), [](auto a, auto b) { return a.x < b.x; });
    const auto [top, bottom] = std::minmax_element(turned.begin(), turned.end(), [](auto a, auto b) { return a.y < b.y; });
    clip_size_ = {static_cast<int>(std::ceil(right->x - left->x)), static_cast<int>(std::ceil(bottom->y - top->y))};
    const int diagonal = static_cast<int>(std::ceil(std::hypot(size.width, size.height)));
    padded_ = camera.gui_rotation_ui_padding ? cv::Size(diagonal, diagonal) : clip_size_;
    image_pos_ = {(padded_.width - bgr.cols) / 2, (padded_.height - bgr.rows) / 2};
    clip_pos_ = {(padded_.width - clip_size_.width) / 2, (padded_.height - clip_size_.height) / 2};

    const cv::Point2d center(padded_.width / 2.0, padded_.height / 2.0);
    const bool moved = center_ != center || rotation_deg_ != angle;
    center_ = center;
    rotation_deg_ = angle;
    if (moved) from_polar(radians(angle));
    if (!a_ || !b_) {
        // The stored ROI turns around its own centre, the picture around the picture's
        const cv::Rect2d roi = roi_of(camera) + image_pos_;
        a_ = roi.tl();
        b_ = roi.br();
        rotation_deg_ = 0;
        to_polar();
        rotation_deg_ = angle;
        from_polar(radians(angle));
    }

    cv::Mat out;
    cv::warpAffine(bgr, out, move_and_turn(image_pos_, center, angle), padded_, cv::INTER_LINEAR, cv::BORDER_CONSTANT,
                   cv::Scalar::all(128));
    return out;
}

std::optional<cv::Rect2d> RoiEditor::box() const {
    if (!a_ || !b_) return std::nullopt;
    return cv::Rect2d(*a_, *b_);
}

RoiEditor::Handle RoiEditor::handle_at(cv::Point2d p, double tolerance) const {
    const auto shown = box();
    if (!shown) return Handle::None;
    const cv::Point2d tl = shown->tl(), br = shown->br();
    const bool left = std::abs(p.x - tl.x) <= tolerance, right = std::abs(p.x - br.x) <= tolerance;
    const bool top = std::abs(p.y - tl.y) <= tolerance, bottom = std::abs(p.y - br.y) <= tolerance;
    if (top && left) return Handle::TopLeft;
    if (top && right) return Handle::TopRight;
    if (bottom && left) return Handle::BottomLeft;
    if (bottom && right) return Handle::BottomRight;
    const bool across = p.x >= tl.x - tolerance && p.x <= br.x + tolerance;
    const bool along = p.y >= tl.y - tolerance && p.y <= br.y + tolerance;
    if (top && across) return Handle::Top;
    if (bottom && across) return Handle::Bottom;
    if (left && along) return Handle::Left;
    if (right && along) return Handle::Right;
    return Handle::None;
}

void RoiEditor::press(cv::Point2d p, double tolerance) {
    hover_.reset();
    pressed_ = true;
    grabbed_ = handle_at(p, tolerance);
    if (grabbed_ != Handle::None) {
        grabbed_box_ = *box();
        return;
    }
    a_ = b_ = p;
    to_polar();
}

void RoiEditor::drag(cv::Point2d p) {
    if (!pressed_) return;
    if (grabbed_ == Handle::None) {
        b_ = p;
        to_polar();
        return;
    }
    // The sides that stay, and the pointer in place of the grabbed ones
    cv::Point2d tl = grabbed_box_.tl(), br = grabbed_box_.br();
    if (grabbed_ == Handle::TopLeft || grabbed_ == Handle::BottomLeft || grabbed_ == Handle::Left) tl.x = p.x;
    if (grabbed_ == Handle::TopRight || grabbed_ == Handle::BottomRight || grabbed_ == Handle::Right) br.x = p.x;
    if (grabbed_ == Handle::TopLeft || grabbed_ == Handle::TopRight || grabbed_ == Handle::Top) tl.y = p.y;
    if (grabbed_ == Handle::BottomLeft || grabbed_ == Handle::BottomRight || grabbed_ == Handle::Bottom) br.y = p.y;
    a_ = tl;
    b_ = br;
    to_polar();
}

std::optional<cv::Rect> RoiEditor::release(cv::Point2d p) {
    if (!pressed_) return std::nullopt;
    if (grabbed_ == Handle::None) b_ = p;
    pressed_ = false;
    grabbed_ = Handle::None;
    if (!a_ || !b_ || !center_) return std::nullopt;
    for (auto* corner : {&*a_, &*b_}) {
        corner->x = std::clamp<double>(corner->x, clip_pos_.x, clip_pos_.x + clip_size_.width);
        corner->y = std::clamp<double>(corner->y, clip_pos_.y, clip_pos_.y + clip_size_.height);
    }
    to_polar();
    if (a_->x == b_->x || a_->y == b_->y) return std::nullopt;
    const auto shown_a = a_, shown_b = b_;
    from_polar(0);
    const cv::Point2d tl = *a_ - cv::Point2d(image_pos_);
    a_ = shown_a;
    b_ = shown_b;
    return cv::Rect(static_cast<int>(tl.x), static_cast<int>(tl.y), static_cast<int>(polar_->size.width),
                    static_cast<int>(polar_->size.height));
}

void RoiEditor::move(cv::Point2d p) {
    if (pressed_) return;
    hover_ = p;
    if (center_ && (p.x > padded_.width || p.y > padded_.height)) hover_.reset();
}

void RoiEditor::clear() {
    a_.reset();
    b_.reset();
    polar_.reset();
}

void RoiEditor::to_polar() {
    if (!a_ || !b_ || !center_) return;
    const cv::Point2d from_center = (*a_ + *b_) / 2 - *center_;
    polar_ = Polar{std::hypot(from_center.x, from_center.y), std::atan2(from_center.y, from_center.x) + radians(rotation_deg_),
                   {std::abs(b_->x - a_->x), std::abs(b_->y - a_->y)}};
}

void RoiEditor::from_polar(double angle_rad) {
    if (!polar_ || !center_) return;
    const double angle = polar_->angle - angle_rad;
    constexpr double kRounding = 1e-6;  // else a whole pixel that comes out as 99.999... moves the box
    const cv::Point2d middle(std::trunc(std::cos(angle) * polar_->radius + center_->x + kRounding),
                             std::trunc(std::sin(angle) * polar_->radius + center_->y + kRounding));
    a_ = middle - cv::Point2d(std::floor(polar_->size.width / 2), std::floor(polar_->size.height / 2));
    b_ = *a_ + cv::Point2d(polar_->size.width, polar_->size.height);
}

}  // namespace etvr
