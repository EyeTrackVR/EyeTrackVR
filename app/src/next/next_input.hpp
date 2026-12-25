// The picture input of a NEXT model: every eye picture of a pass, resized and as planar RGB
#pragma once
#include <array>
#include <cstddef>
#include <vector>

#include <opencv2/core.hpp>

#include "next/next_session.hpp"

namespace etvr {

// Slots are the model's pictures in channel order, 3 channels each. Black until set. Not thread-safe, but for resize()
class NextInput {
public:
    explicit NextInput(const NextModelInfo& info);

    // A picture (CV_8UC3, BGR) at the model's size, always a copy. Any thread
    cv::Mat resize(const cv::Mat& bgr) const;
    // small: from resize(), or empty for a black picture. Free when the slot already shows it
    void set(size_t slot, const cv::Mat& small);
    // For NextSession::run
    const cv::Mat& tensor() const { return tensor_; }

private:
    cv::Mat plane(size_t slot, int channel);

    int size_;
    int type_;
    std::vector<cv::Mat> shown_;  // by slot; empty: black
    cv::Mat tensor_;
    // Value by pixel for models that take normalized input, per RGB channel; empty for raw input
    std::array<cv::Mat, 3> normalized_;
    std::array<cv::Mat, 3> planes_;  // scratch
    cv::Mat scratch_;
};

}  // namespace etvr
