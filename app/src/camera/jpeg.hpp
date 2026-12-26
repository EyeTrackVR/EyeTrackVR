// Decoding the pictures of a stream
#pragma once
#include <string_view>

#include <opencv2/core/version.hpp>
#include <opencv2/imgcodecs.hpp>

namespace etvr {

constexpr std::string_view kJpegStart = "\xff\xd8\xff", kJpegEnd = "\xff\xd9";

// Empty when it is no whole picture. The memory of reuse is used when it fits; nobody else may hold it
inline cv::Mat decode_jpeg(std::string_view jpeg, int flags, [[maybe_unused]] cv::Mat& reuse) {
    if (jpeg.empty()) return {};
    const cv::Mat bytes(1, static_cast<int>(jpeg.size()), CV_8UC1, const_cast<char*>(jpeg.data()));
#if CV_VERSION_MAJOR > 4 || CV_VERSION_MINOR >= 13
    return cv::imdecode(bytes, flags, &reuse);
#else
    return cv::imdecode(bytes, flags);  // older ones give back what was in reuse when the picture is broken
#endif
}

}  // namespace etvr
