#include <cmath>
#include <limits>
#include <opencv2/imgproc.hpp>

#include "doctest.h"
#include "ui/output_visualizer.hpp"
#include "ui/shot.hpp"

using namespace etvr;
using test::Shot;

namespace {

constexpr float kWidth = 200;

EyeInfo info(EyeInfoOrigin origin, double x, double y, double blink = 0.6, double eyebrow = 0.5) {
    EyeInfo out;
    out.info_type = origin;
    out.x = x;
    out.y = y;
    out.pupil_dilation = 0.4;
    out.blink = blink;
    out.eyebrow = eyebrow;
    return out;
}

struct Drawn {
    cv::Mat pixels;

    explicit Drawn(const EyeInfo* info) {
        Shot shot({.width = 200, .height = 160});
        shot.frames(
            [&](cui_ctx* ctx) {
                const auto column = ui::column(ctx);
                ui::output_visualizer(ctx, "output", info, kWidth);
            },
            2);
        pixels = shot.pixels();
    }
    cv::Mat mask(cui_color color) const {
        cv::Mat out;
        cv::inRange(pixels, cv::Scalar(color.r, color.g, color.b, 255), cv::Scalar(color.r, color.g, color.b, 255), out);
        return out;
    }
    // The middle of what has this colour
    cv::Point2d centre(cui_color color) const {
        const cv::Moments m = cv::moments(mask(color), true);
        REQUIRE(m.m00 > 0);
        return {m.m10 / m.m00, m.m01 / m.m00};
    }
};

const theme::Palette& kColors = theme::palette(false);
cv::Point2d dot(const EyeInfo& info) { return Drawn(&info).centre(kColors.gaze_dot); }
int bar(const EyeInfo& info, cui_color color, cv::Rect at) { return cv::boundingRect(Drawn(&info).mask(color)(at)).height; }

}  // namespace

TEST_CASE("NEXT gaze fills the panel at the gaze limit, other trackers go further") {
    const cv::Point2d middle = dot(info(EyeInfoOrigin::Next, 0, 0));
    const double half = middle.x - dot(info(EyeInfoOrigin::Next, 0.5, 0)).x, full = middle.x - dot(info(EyeInfoOrigin::Next, 1, 0)).x;
    CHECK(half > 0.4 * full);
    CHECK(half < 0.6 * full);
    CHECK(middle.x - dot(info(EyeInfoOrigin::Hsrac, 0.5, 0)).x > 1.5 * half);
    CHECK(dot(info(EyeInfoOrigin::Next, 0, 0.5)).y < middle.y);  // up is up
    // Far outside it stays at the edge, and an unknown gaze is in the middle
    CHECK(dot(info(EyeInfoOrigin::Next, 50, 0)).x > 0);
    const double nan = std::numeric_limits<double>::quiet_NaN();
    CHECK(cv::norm(dot(info(EyeInfoOrigin::Next, nan, nan)) - middle) < 1);
}

TEST_CASE("the bars follow the eyelid and the eyebrow") {
    const cv::Rect lid(138, 0, 28, 148), brow(172, 0, 28, 148);
    const auto open = info(EyeInfoOrigin::Next, 0, 0, 1.0, 0.25), half = info(EyeInfoOrigin::Next, 0, 0, 0.5, 1.7);
    CHECK(bar(half, kColors.accent, lid) == doctest::Approx(bar(open, kColors.accent, lid) / 2.0).epsilon(0.05));
    CHECK(bar(open, kColors.brow, brow) == doctest::Approx(bar(half, kColors.brow, brow) / 4.0).epsilon(0.08));
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const auto unknown = info(EyeInfoOrigin::Next, 0, 0, nan, nan);
    CHECK(bar(unknown, kColors.accent, lid) == 0);
    CHECK(bar(unknown, kColors.brow, brow) == doctest::Approx(bar(half, kColors.brow, brow) / 2.0).epsilon(0.05));
}

TEST_CASE("a lost eye says so, and nothing moves before the first frame") {
    const auto failed = info(EyeInfoOrigin::Failure, 0, 0);
    const Drawn lost(&failed), idle(nullptr);
    CHECK(cv::countNonZero(lost.mask(kColors.fail_bg)) > 10000);
    CHECK(cv::countNonZero(lost.mask(kColors.gaze_dot)) == 0);
    CHECK(cv::countNonZero(idle.mask(kColors.fail_bg)) == 0);
    CHECK(cv::countNonZero(idle.mask(kColors.gaze_dot)) == 0);
    CHECK(cv::countNonZero(idle.mask(kColors.surface)) > 10000);
}
