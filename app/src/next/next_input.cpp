#include "next/next_input.hpp"

#include <opencv2/core.hpp>
#include <opencv2/core/hal/intrin.hpp>

#include "trackers/shrink.hpp"

namespace etvr {
namespace {

constexpr std::array<float, 3> kMean = {0.485f, 0.456f, 0.406f};
constexpr std::array<float, 3> kStd = {0.229f, 0.224f, 0.225f};

// 16 pixels as float32
void put_floats(const cv::v_uint8x16& values, float* to) {
    cv::v_uint16x8 low, high;
    cv::v_uint32x4 parts[4];
    cv::v_expand(values, low, high);
    cv::v_expand(low, parts[0], parts[1]);
    cv::v_expand(high, parts[2], parts[3]);
    for (int i = 0; i < 4; ++i) cv::v_store(to + 4 * i, cv::v_cvt_f32(cv::v_reinterpret_as_s32(parts[i])));
}

// BGR to planes of float32
void split_floats(const cv::Mat& bgr, float* red, float* green, float* blue) {
    for (int y = 0; y < bgr.rows; ++y) {
        const uchar* from = bgr.ptr(y);
        int x = 0;
        for (; x <= bgr.cols - 16; x += 16) {
            cv::v_uint8x16 b, g, r;
            cv::v_load_deinterleave(from + 3 * x, b, g, r);
            put_floats(b, blue + x);
            put_floats(g, green + x);
            put_floats(r, red + x);
        }
        for (; x < bgr.cols; ++x) {
            blue[x] = from[3 * x];
            green[x] = from[3 * x + 1];
            red[x] = from[3 * x + 2];
        }
        red += bgr.cols;
        green += bgr.cols;
        blue += bgr.cols;
    }
}

}  // namespace

NextInput::NextInput(const NextModelInfo& info)
    : size_(info.input_size), type_(info.input_type()), shown_(static_cast<size_t>(info.input_channels / 3)) {
    const int shape[] = {1, info.input_channels, size_, size_};
    tensor_ = cv::Mat::zeros(4, shape, type_);
    if (info.raw_input) return;
    for (size_t channel = 0; channel < 3; ++channel) {
        normalized_[channel].create(1, 256, CV_32F);
        for (int value = 0; value < 256; ++value) {
            normalized_[channel].at<float>(value) = (static_cast<float>(value) / 255.0f - kMean[channel]) / kStd[channel];
        }
    }
    for (size_t slot = 0; slot < shown_.size(); ++slot) {
        for (int channel = 0; channel < 3; ++channel) plane(slot, channel).setTo(normalized_[channel].at<float>(0));
    }
}

cv::Mat NextInput::resize(const cv::Mat& bgr) const {
    cv::Mat small;
    resize_area(bgr, small, {size_, size_});
    return small;
}

void NextInput::set(size_t slot, const cv::Mat& small) {
    cv::Mat& shown = shown_[slot];
    if (shown.data == small.data) return;
    shown = small;  // holding it keeps its address from being used again
    if (!small.empty() && type_ == CV_32F && normalized_[0].empty()) {
        return split_floats(small, plane(slot, 0).ptr<float>(), plane(slot, 1).ptr<float>(), plane(slot, 2).ptr<float>());
    }
    if (!small.empty()) cv::split(small, planes_.data());
    for (int channel = 0; channel < 3; ++channel) {
        cv::Mat target = plane(slot, channel);
        const cv::Mat& source = planes_[2 - channel];
        const cv::Mat& table = normalized_[channel];
        if (small.empty()) {
            target.setTo(table.empty() ? 0.0f : table.at<float>(0));
        } else if (table.empty()) {
            source.convertTo(target, type_);
        } else if (type_ == CV_32F) {
            cv::LUT(source, table, target);
        } else {
            cv::LUT(source, table, scratch_);
            scratch_.convertTo(target, type_);
        }
    }
}

cv::Mat NextInput::plane(size_t slot, int channel) {
    return {size_, size_, type_, tensor_.ptr(0, static_cast<int>(3 * slot) + channel)};
}

}  // namespace etvr
