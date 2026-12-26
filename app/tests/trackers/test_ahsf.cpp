#include <cstdlib>
#include <stdexcept>

#include <opencv2/imgproc.hpp>

#include "golden_images.hpp"
#include "support.hpp"
#include "trackers/ahsf.hpp"

using namespace etvr;

TEST_CASE("AHSF finds the pupil Python finds") {
    for (const auto& row : golden_json("trackers/ahsf.json")) {
        const std::string name = row["image"];
        CAPTURE(name);
        const cv::Mat eye = golden_image(name);
        const cv::Mat original = eye.clone();
        const HaarDetection found = detect_pupil_haar(eye);
        CHECK(found.x == doctest::Approx(row["x"].get<double>()));
        CHECK(found.y == doctest::Approx(row["y"].get<double>()));
        CHECK(found.radius == doctest::Approx(row["radius"].get<double>()));
        CHECK(cv::countNonZero(eye != original) == 0);  // the camera's picture is left as it was
        if (name == "eye_large.png") {
            check_same_drawing(found.preview, golden_image("ahsf_drawn.png"), eye);
            continue;  // was scaled down first
        }
        const HaarCoarse coarse = haar_coarse_search(eye);
        const auto same = [&](const cv::Rect& r, int i) {
            const auto& rect = row["rects"][i];
            return r == cv::Rect(rect[0], rect[1], rect[2], rect[3]);
        };
        CHECK(same(coarse.pupil, 0));
        CHECK(same(coarse.outer, 1));
        CHECK(coarse.mu_inner == doctest::Approx(row["mu_inner"].get<double>()));
        CHECK(same(haar_fine_search(eye, coarse).pupil, 2));
    }
}

TEST_CASE("AHSF finds a pupil whose surround reaches the edge of the picture") {
    for (const cv::Point centre : {cv::Point(24, 26), cv::Point(176, 134), cv::Point(24, 134)}) {
        cv::Mat eye(160, 200, CV_8U, cv::Scalar(190));
        cv::circle(eye, centre, 14, cv::Scalar(15), cv::FILLED);
        const HaarDetection found = detect_pupil_haar(eye);
        CHECK(std::abs(found.x - centre.x) <= 1);
        CHECK(std::abs(found.y - centre.y) <= 1);
        CHECK(found.radius >= 12);
        CHECK(found.radius <= 20);
    }
}

TEST_CASE("the fine search takes the largest blob when all are small") {
    cv::Mat eye(60, 60, CV_8U, cv::Scalar(200));
    // Both stay under 4% of the patch and miss its centre
    cv::rectangle(eye, {12, 12}, {16, 16}, cv::Scalar(10), cv::FILLED);
    cv::rectangle(eye, {44, 44}, {46, 46}, cv::Scalar(10), cv::FILLED);
    const HaarFine found = haar_fine_search(eye, {{5, 5, 50, 50}, {}, 50});
    CHECK((found.pupil & cv::Rect(12, 12, 5, 5)) == cv::Rect(12, 12, 5, 5));
    CHECK(found.pupil.width < 20);
    CHECK(found.pupil.height < 20);
}

TEST_CASE("AHSF copes with pictures it can't use") {
    CHECK_THROWS_AS(detect_pupil_haar(cv::Mat(40, 40, CV_32F, cv::Scalar(0))), std::invalid_argument);
    CHECK_THROWS_AS(detect_pupil_haar(cv::Mat()), std::invalid_argument);
    const HaarDetection tiny = detect_pupil_haar(cv::Mat(20, 20, CV_8U, cv::Scalar(90)));  // no room for the smallest pupil
    CHECK(tiny.radius == 0);
    CHECK(tiny.preview.size() == cv::Size(20, 20));
}
