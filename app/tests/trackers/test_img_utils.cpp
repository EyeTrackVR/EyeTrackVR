#include <array>
#include <limits>
#include <utility>
#include <vector>

#include <opencv2/imgproc.hpp>

#include "doctest.h"
#include "trackers/img_utils.hpp"
#include "trackers/shrink.hpp"

using namespace etvr;

namespace {

// 6 x 4 pixels, each with its own number
cv::Mat numbered() {
    cv::Mat m(4, 6, CV_8U);
    for (int i = 0; i < 24; ++i) m.at<uchar>(i / 6, i % 6) = static_cast<uchar>(i);
    return m;
}

bool same(const cv::Mat& a, const cv::Mat& b) { return a.size() == b.size() && cv::norm(a, b, cv::NORM_INF) == 0; }

}  // namespace

TEST_CASE("a crop past the frame is clipped, a copy, and stretched on request") {
    const cv::Mat img = numbered();
    cv::Mat out = safe_crop(img, 4, -2, 9, 2);
    CHECK(same(out, img(cv::Rect(4, 0, 2, 2))));
    out.setTo(255);
    CHECK(img.at<uchar>(0, 4) == 4);
    CHECK(safe_crop(img, 4, -2, 9, 2, true).size() == cv::Size(5, 4));
    CHECK(safe_crop(img, 7, 0, 9, 2, true).empty());
}

TEST_CASE("any rotation is rounded to a quarter turn") {
    const std::vector<std::pair<double, int>> cases{{0, 0},     {45, 0},  {90, 90},    {-90, 270}, {135, 180},
                                                    {269, 270}, {359, 0}, {-450, 270}, {std::numeric_limits<double>::infinity(), 0}};
    for (const auto& [angle, turn] : cases) {
        CAPTURE(angle);
        CHECK(quarter_turn(angle) == turn);
    }
}

TEST_CASE("NEXT's picture: half of a Bigscreen frame, cropped, turned counter-clockwise, then mirrored") {
    const cv::Mat frame = numbered();
    CHECK(same(eye_frame(frame, "bigscreen", true, 0), frame.colRange(0, 3)));
    CHECK(same(eye_frame(frame, "bigscreen", false, 0), frame.colRange(3, 6)));
    CHECK(same(eye_frame(frame, "etvr", true, 0), frame));

    for (const int angle : {0, 90, 180, 270}) {
        for (const auto& [h, v] : {std::pair(false, false), {true, false}, {false, true}, {true, true}}) {
            CAPTURE(angle);
            cv::Mat expected = frame(cv::Rect(3, 1, 3, 2)).clone();
            if (angle == 90) cv::rotate(expected, expected, cv::ROTATE_90_COUNTERCLOCKWISE);
            if (angle == 180) cv::rotate(expected, expected, cv::ROTATE_180);
            if (angle == 270) cv::rotate(expected, expected, cv::ROTATE_90_CLOCKWISE);
            if (h) cv::flip(expected, expected, 1);
            if (v) cv::flip(expected, expected, 0);
            CHECK(same(eye_frame(frame, "etvr", true, angle, NextView{std::array{0.5, 0.25, 0.5, 0.5}, h, v}), expected));
        }
    }
    CHECK(same(frame, numbered()));  // the camera's frame is shared
}

TEST_CASE("a crop keeps at least one pixel") {
    const cv::Mat frame = numbered();
    CHECK(same(crop_frame(frame, std::array{0.99, 0.99, 0.01, 0.01}), frame(cv::Rect(5, 3, 1, 1))));
    CHECK(same(crop_frame(frame, std::nullopt), frame));
}

TEST_CASE("pictures of any size are shrunk like OpenCV does it") {
    for (const int type : {CV_8UC1, CV_8UC3}) {
        cv::Mat big(400, 401, type);
        cv::randu(big, 0, 256);
        for (const cv::Size size :
             {cv::Size(400, 400), cv::Size(97, 240), cv::Size(401, 133), cv::Size(192, 192), cv::Size(320, 60), cv::Size(96, 96)}) {
            CAPTURE(size.width);
            const cv::Mat from = big(cv::Rect({0, 0}, size));
            cv::Mat want, got, difference;
            cv::resize(from, want, {96, 96}, 0, 0, cv::INTER_AREA);
            resize_area(from, got, {96, 96});
            cv::absdiff(got, want, difference);
            CHECK(cv::norm(difference, cv::NORM_INF) <= 1.0);
            CHECK(cv::norm(difference, cv::NORM_L1) <= 100.0);  // of 9216 values or 27648
        }
    }
}
