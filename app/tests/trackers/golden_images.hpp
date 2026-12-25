// The synthetic eyes and pictures of golden/trackers_dnn.py
#pragma once
#include <string>

#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>

#include "core/paths.hpp"
#include "doctest.h"

inline cv::Mat golden_image(const std::string& name) {
    const cv::Mat image = cv::imread(ETVR_FIXTURES "/trackers/" + name, cv::IMREAD_GRAYSCALE);
    REQUIRE(!image.empty());
    return image;
}

inline nlohmann::json golden_json(const std::string& name) {
    return nlohmann::json::parse(etvr::paths::read_file(ETVR_FIXTURES "/trackers/" + name));
}

// Two pictures with the same landmarks drawn: a landmark may land one pixel aside, everything else is equal
inline void check_same_drawing(const cv::Mat& drawn, const cv::Mat& expected, const cv::Mat& plain) {
    REQUIRE(drawn.size() == expected.size());
    CHECK(cv::countNonZero(plain != expected) > 50);
    CHECK(cv::countNonZero(drawn != expected) <= 12);
}
