#pragma once
#include <opencv2/core.hpp>

namespace etvr {

// cv::resize with INTER_AREA, several times as fast for CV_8UC1 and CV_8UC3 pictures that shrink by no whole factor, where
// OpenCV's own uses no vector instructions. The results differ by 1 where one falls right between two values
void resize_area(const cv::Mat& from, cv::Mat& to, cv::Size size);

}  // namespace etvr
