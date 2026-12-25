// The crop area: cutting it out, and drawing it on the turned picture
#include <opencv2/imgproc.hpp>

#include "doctest.h"
#include "pipeline/roi_crop.hpp"

using namespace etvr;

namespace {

// Every place has a colour of its own, and a pixel off changes it a little
cv::Mat gradient(int width, int height) {
    cv::Mat out(height, width, CV_8UC3);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const int colour[] = {x * 255 / width, y * 255 / height, (x + y) / 4};
            for (int c = 0; c < 3; ++c) out.at<cv::Vec3b>(y, x)[c] = static_cast<uchar>(colour[c]);
        }
    }
    return out;
}

CameraConfig camera(cv::Rect roi, int angle, bool padding = false) {
    CameraConfig out;
    set_roi(out, roi);
    out.rotation_angle = angle;
    out.gui_rotation_ui_padding = padding;
    return out;
}

double mean_difference(const cv::Mat& a, const cv::Mat& b) {
    REQUIRE(a.size() == b.size());
    return cv::norm(a, b, cv::NORM_L1) / static_cast<double>(a.total() * 3);
}

cv::Rect whole(cv::Rect2d box) { return {cvRound(box.x), cvRound(box.y), cvRound(box.width), cvRound(box.height)}; }

void draw(RoiEditor& editor, cv::Point2d from, cv::Point2d to) {
    editor.press(from, 5);
    editor.drag((from + to) / 2);
    editor.drag(to);
}

}  // namespace

TEST_CASE("the crop area is cut out, turned around its own centre") {
    const cv::Mat frame = gradient(320, 240);
    const cv::Rect roi(60, 40, 100, 100);
    RoiCropper cropper;
    CHECK(cv::norm(cropper.crop(frame, camera(roi, 0)), frame(roi), cv::NORM_INF) == 0);
    cv::Mat turned;
    cv::rotate(frame(roi), turned, cv::ROTATE_90_COUNTERCLOCKWISE);
    CHECK(mean_difference(cropper.crop(frame, camera(roi, 90)), turned) < 2);
    CHECK(cropper.crop(frame, camera({60, 40, 0, 0}, 90)).empty());
}

TEST_CASE("what lies outside the frame gets the average colour") {
    const cv::Mat frame(100, 100, CV_8UC3, cv::Scalar(40, 90, 140));
    RoiCropper cropper;
    for (const int angle : {0, 30}) {
        CAPTURE(angle);
        const cv::Mat out = cropper.crop(frame, camera({60, 60, 80, 80}, angle));
        REQUIRE(out.size() == cv::Size(80, 80));
        CHECK(cv::norm(out, cv::Mat(80, 80, CV_8UC3, cv::Scalar(40, 90, 140)), cv::NORM_INF) <= 2);
    }
}

TEST_CASE("the trackers get what the user drew around, at every angle") {
    const cv::Mat frame = gradient(320, 240);
    for (const bool padding : {false, true}) {
        for (const int angle : {0, 30, 90, 200, 350}) {
            CAPTURE(padding);
            CAPTURE(angle);
            CameraConfig stored = camera({}, angle, padding);
            RoiEditor editor;
            const cv::Mat shown = editor.set_frame(frame, stored);
            const cv::Point2d middle(shown.cols / 2.0, shown.rows / 2.0);
            // From the lower right to the upper left, off the centre
            draw(editor, middle + cv::Point2d(50, 40), middle - cv::Point2d(30, 60));
            const auto roi = editor.release(middle - cv::Point2d(30, 60));
            REQUIRE(roi);
            CHECK(roi->size() == cv::Size(80, 100));
            const cv::Rect box = whole(*editor.box());
            set_roi(stored, *roi);
            CHECK(mean_difference(RoiCropper().crop(frame, stored), shown(box)) < 3);

            // Shown again later, the box is in the same place
            RoiEditor again;
            again.set_frame(frame, stored);
            const cv::Rect2d back = *again.box();
            CHECK(std::hypot(back.x - box.x, back.y - box.y) < 3);
            CHECK(back.size() == cv::Size2d(80, 100));
        }
    }
}

TEST_CASE("the box stays on its place in the picture while that turns") {
    const cv::Mat frame = gradient(320, 240);
    RoiEditor editor;
    const cv::Mat upright = editor.set_frame(frame, camera({200, 60, 60, 60}, 0, true));
    const cv::Mat inside = upright(whole(*editor.box())).clone();
    const cv::Mat turned = editor.set_frame(frame, camera({200, 60, 60, 60}, 90, true));
    cv::Mat want;
    cv::rotate(inside, want, cv::ROTATE_90_COUNTERCLOCKWISE);
    CHECK(mean_difference(turned(whole(*editor.box())), want) < 3);
    CHECK_FALSE(editor.pressed());
}

TEST_CASE("the box is resized by its corners and edges") {
    using H = RoiEditor::Handle;
    const cv::Mat frame = gradient(320, 240);
    struct Case {
        cv::Point2d grab;
        H handle;
        cv::Rect want;  // after dragging by (10, 20)
    };
    for (const Case& c : {Case{{50, 40}, H::TopLeft, {60, 60, 90, 60}}, {{151, 41}, H::TopRight, {50, 61, 111, 59}},
                          {{50, 120}, H::BottomLeft, {60, 40, 90, 100}}, {{150, 120}, H::BottomRight, {50, 40, 110, 100}},
                          {{100, 40}, H::Top, {50, 60, 100, 60}}, {{100, 120}, H::Bottom, {50, 40, 100, 100}},
                          {{50, 80}, H::Left, {60, 40, 90, 80}}, {{150, 80}, H::Right, {50, 40, 110, 80}}}) {
        RoiEditor editor;
        editor.set_frame(frame, camera({50, 40, 100, 80}, 0));
        CAPTURE(static_cast<int>(c.handle));
        CHECK(editor.handle_at(c.grab, 4) == c.handle);
        const cv::Point2d to = c.grab + cv::Point2d(10, 20);
        draw(editor, c.grab, to);
        const auto roi = editor.release(to);
        REQUIRE(roi);
        CHECK(*roi == c.want);
    }
    RoiEditor editor;
    editor.set_frame(frame, camera({50, 40, 100, 80}, 0));
    CHECK(editor.handle_at({100, 80}, 4) == H::None);
    CHECK(editor.handle_at({170, 40}, 4) == H::None);
    // Past the opposite corner, and out of the picture
    draw(editor, {150, 120}, {-30, 20});
    CHECK(editor.release({-30, 20}) == cv::Rect(0, 20, 50, 20));
}

TEST_CASE("a click without a drag stores nothing, and a cleared box is gone") {
    const cv::Mat frame = gradient(320, 240);
    RoiEditor editor;
    CHECK_FALSE(editor.box());
    CHECK_FALSE(editor.release({5, 5}));
    editor.set_frame(frame, camera({50, 40, 100, 80}, 0));
    editor.press({200, 200}, 4);
    CHECK(editor.pressed());
    CHECK_FALSE(editor.release({200, 200}));
    editor.clear();
    CHECK_FALSE(editor.box());
    editor.move({30, 30});
    CHECK(editor.hover() == cv::Point2d(30, 30));
    editor.move({400, 30});
    CHECK_FALSE(editor.hover());
}
