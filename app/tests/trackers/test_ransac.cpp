#include <algorithm>
#include <cmath>

#include <opencv2/imgproc.hpp>

#include "golden_images.hpp"
#include "support.hpp"
#include "trackers/ransac.hpp"

using namespace etvr;

TEST_CASE("the own blur equals OpenCV's in every pixel") {
    cv::RNG rng(4);
    PupilBlur blur;
    const auto check = [&](const cv::Mat& picture) {
        CAPTURE(picture.cols);
        CAPTURE(picture.rows);
        cv::Mat expected, found;
        cv::GaussianBlur(picture, expected, {9, 9}, 10, 0, cv::BORDER_DEFAULT | cv::BORDER_ISOLATED);
        blur.run(picture, found);
        CHECK(cv::norm(found, expected, cv::NORM_INF) == 0);
    };
    cv::Mat large(240, 320, CV_8U);
    rng.fill(large, cv::RNG::UNIFORM, 0, 256);
    check(large);
    check(large({37, 21, 101, 90}));
    check(cv::Mat(64, 64, CV_8U, cv::Scalar(255)));
    for (int height = 1; height <= 20; ++height)
        for (int width = 1; width <= 20; ++width) check(large({height, width, width, height}));
}

TEST_CASE("the ellipse fit equals Python's for the same draws") {
    const auto golden = golden_json("trackers/ransac.json");
    for (const auto& c : golden["fits"]) {
        std::vector<cv::Point> points;
        for (const auto& p : c["points"]) points.emplace_back(p[0].get<int>(), p[1].get<int>());
        const auto draws = c["draws"].get<std::vector<std::array<int, kRansacSamples>>>();
        const auto fit = fit_rotated_ellipse_samples(points, draws);
        REQUIRE(fit);
        const double found[] = {fit->cx, fit->cy, fit->w, fit->h, fit->theta};
        for (int i = 0; i < 5; ++i) CHECK(std::abs(found[i] - c["fit"][i].get<double>()) < 1e-5);
    }
}

TEST_CASE("points that are no ellipse give no fit") {
    std::mt19937 rng(1);
    std::vector<cv::Point> line, few;
    for (int i = 0; i < 30; ++i) line.emplace_back(i, 0);
    for (int i = 0; i < kRansacSamples - 1; ++i) few.emplace_back(i * i, i * 7 % 5);
    CHECK_FALSE(fit_rotated_ellipse_ransac(line, rng));
    CHECK_FALSE(fit_rotated_ellipse_ransac(few, rng));
    CHECK_FALSE(fit_rotated_ellipse({0, -1, 0, 0, -100}));  // a hyperbola
    CHECK_FALSE(fit_rotated_ellipse({0, 1, 0, 0, 100}));    // no real points
    CHECK_FALSE(fit_rotated_ellipse({0, 1, 0, 0, std::nan("")}));
}

TEST_CASE("RANSAC finds the pupils Python finds") {
    const auto golden = golden_json("trackers/ransac.json");
    for (const auto& row : golden["frames"]) {
        const std::string name = row["image"];
        CAPTURE(name);
        const cv::Mat eye = golden_image(name);
        const cv::Mat shown(eye.rows, eye.cols, CV_8U);
        const auto& around = row["around"];
        // The draws are random: the middle of many fits is compared, and that none strays much further than Python's did
        std::vector<std::array<double, 4>> fits;
        RansacTracker tracker(7);
        for (int i = 0; i < 41; ++i) {
            const RansacResult r = around.is_null() ? tracker.track(eye, shown, {1, 1}, 20)
                                                    : tracker.track_around(eye, shown, {around[0], around[1]}, around[2], 20);
            REQUIRE(r.ok);
            fits.push_back({r.x, r.y, r.width, r.height});
            if (i > 0) continue;
            CHECK(r.threshold.size() == eye.size());
            const int dark = row["dark"];
            const int bright = row["bright"];
            CHECK(std::abs(cv::countNonZero(r.threshold == 0) - dark) <= dark / 100);
            CHECK(std::abs(cv::countNonZero(r.threshold == 255) - bright) <= bright / 100);
        }
        for (size_t k = 0; k < 4; ++k) {
            CAPTURE(k);
            std::sort(fits.begin(), fits.end(), [k](const auto& a, const auto& b) { return a[k] < b[k]; });
            const double median = row["median"][k];
            const double reach = 2 * row["spread"][k].get<double>() + 1;
            CHECK(std::abs(fits[20][k] - median) <= (around.is_null() ? 0.3 : 1.0));  // whole pixels around an estimate
            CHECK(fits.front()[k] > median - reach);
            CHECK(fits.back()[k] < median + reach);
        }
    }
}

TEST_CASE("without a pupil RANSAC keeps the previous centre and AHRAC its estimate") {
    const cv::Mat flat(80, 80, CV_8U, cv::Scalar(120));
    RansacTracker tracker(1);
    const RansacResult whole = tracker.track(flat, flat, {33, 21}, -5);  // nothing is below the threshold
    CHECK_FALSE(whole.ok);  // the next tracker gets the frame
    CHECK(cv::Point2d(whole.x, whole.y) == cv::Point2d(33, 21));
    CHECK(whole.width == 0);

    const RansacResult near = tracker.track_around(flat, flat, {33.5, 21.5}, 10, -5);
    CHECK(near.ok);
    CHECK(cv::Point2d(near.x, near.y) == cv::Point2d(33.5, 21.5));

    CHECK_FALSE(tracker.track({}, flat, {33, 21}, 20).ok);
    const RansacResult outside = tracker.track_around(flat, flat, {500, 500}, 10, 20);
    CHECK_FALSE(outside.ok);
    CHECK(outside.threshold.size() == flat.size());
}
