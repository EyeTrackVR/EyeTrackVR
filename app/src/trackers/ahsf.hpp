// Adaptive Haar Surround Feature: finds a dark pupil on a brighter eye (ahsf.py)
// Only the app's settings are ported; it never used the start rectangle or the square kernel
#pragma once
#include <opencv2/core.hpp>

namespace etvr {

struct HaarCoarse {
    cv::Rect pupil;         // empty when the image is too small to search
    cv::Rect outer;         // the pupil's surround
    double mu_inner = 0.0;  // mean brightness inside the pupil
};
struct HaarFine {
    cv::Rect pupil;
    cv::Point2d center;
};

// The two passes, on an 8-bit image no larger than 320x240, in its pixels
HaarCoarse haar_coarse_search(const cv::Mat& image);
// Keeps the coarse result when no dark blob is found in it
HaarFine haar_fine_search(const cv::Mat& image, const HaarCoarse& coarse);

struct HaarDetection {
    cv::Mat preview;  // a copy of the picture with the rectangles and the centre drawn on it
    double x = 0;     // pupil centre and mean radius, in pixels of the picture
    double y = 0;
    double radius = 0;
};
// gray: 8-bit, one channel, any size, not changed. Throws std::invalid_argument for any other type. Keeps no state: any thread
HaarDetection detect_pupil_haar(const cv::Mat& gray);

}  // namespace etvr
