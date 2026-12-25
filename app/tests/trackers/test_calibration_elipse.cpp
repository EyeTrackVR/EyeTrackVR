#include <limits>
#include <vector>

#include "doctest.h"
#include "trackers/calibration_elipse.hpp"

using namespace etvr;

namespace {

// Pupil positions around (100, 100), wider than high
CalibrationEllipse fitted() {
    CalibrationEllipse e;
    for (int x = 90; x <= 110; x += 5) {
        for (int y = 95; y <= 105; y += 5) e.add_sample(x, y);
    }
    REQUIRE(e.fit_ellipse());
    return e;
}

void check_gaze(cv::Point2d gaze, double x, double y) {
    CHECK(gaze.x == doctest::Approx(x));
    CHECK(gaze.y == doctest::Approx(y));
}

}  // namespace

TEST_CASE("a fit is 2.5 standard deviations around the mean") {
    const CalibrationEllipse e = fitted();
    CHECK(*e.center() == cv::Point2d(100, 100));
    CHECK((*e.axes())[0] == doctest::Approx(17.6776695));
    CHECK((*e.axes())[1] == doctest::Approx(10.2062073));

    CalibrationEllipse one;
    CHECK_FALSE(one.fit_ellipse());
    one.add_sample(5, 5);
    CHECK_FALSE(one.fit_ellipse());
    check_gaze(one.normalize({5, 5}), 0, 0);
    one.add_sample(5, 5);  // an eye that held still: no division by zero
    CHECK(one.fit_ellipse());
    check_gaze(one.normalize({5, 5}), 0, 0);
}

TEST_CASE("gaze is x to the left and y up, full at 80% of the radii, and clipped unless asked") {
    const CalibrationEllipse e = fitted();
    const double rx = (*e.axes())[0] * 0.8;
    const double ry = (*e.axes())[1] * 0.8;
    check_gaze(e.normalize({100 + rx / 2, 100 - ry / 4}), -0.5, 0.25);
    check_gaze(e.normalize({100 - 3 * rx, 100}), 1, 0);
    check_gaze(e.normalize({100 - 3 * rx, 100}, std::nullopt, false), 3, 0);
    check_gaze(e.normalize({120, 100 + ry}, cv::Point2d(120, 100)), 0, -1);  // from the recentred point
}

TEST_CASE("a new sample or cleared samples undo the fit") {
    CalibrationEllipse e = fitted();
    e.add_sample(120, 120);
    CHECK_FALSE(e.fitted());
    check_gaze(e.normalize({90, 100}), 0, 0);
    e.clear_samples();
    CHECK_FALSE(e.fit_ellipse());
}

TEST_CASE("only usable saved radii are taken") {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    CalibrationEllipse e;
    for (const std::vector<double>& axes : {std::vector<double>{0, 0}, {10, nan}, {10}, {}, {1, 2, 3}}) {
        CHECK_FALSE(e.init_from_save(axes));
        CHECK_FALSE(e.fitted());
    }
    CHECK(e.init_from_save(std::vector<double>{10, 8}));
    check_gaze(e.normalize({96, 100}, cv::Point2d(100, 100)), 0.5, 0);
    check_gaze(e.normalize({96, 100}), 0, 0);  // no centre was fitted
    CHECK(e.init_from_save(std::vector<double>{10, 0}));  // half a fit loads but gives no gaze
    check_gaze(e.normalize({96, 100}, cv::Point2d(100, 100)), 0, 0);
}
