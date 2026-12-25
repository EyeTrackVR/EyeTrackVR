#include <opencv2/imgproc.hpp>

#include "core/clock.hpp"
#include "doctest.h"
#include "ui/next_crop_editor.hpp"
#include "ui/page_test.hpp"
#include "ui/shot.hpp"

using namespace etvr;
using test::Shot;
using test::widget_rect;

namespace {

void check_box(const CropBox& box, const CropBox& expected) {
    for (size_t i = 0; i < box.size(); i++) CHECK(box[i] == doctest::Approx(expected[i]));
}

// The editor in a window, with a 4:3 picture from both cameras
struct Editor {
    test::TempConfig temp{"crop"};
    cv::Mat raw{40, 60, CV_8UC3, cv::Scalar(120, 120, 120)};
    NextCropEditor editor{temp.config, [this](EyeId) { return raw; }};
    Shot shot{{.width = 700, .height = 400}};
    Shot::Build build = [this](cui_ctx* ctx) {
        const auto column = ui::column(ctx, {.width = CUI_FILL, .pad = 20, .gap = 8});
        editor.frame(ctx);
    };

    Editor() {
        temp.config.edit([](Config& c) { c.settings.gui_next_crop_enabled = true; });
        settle();
    }
    // Long enough for the next picture
    void settle() {
        sleep_s(0.08);
        shot.frames(build, 3);
    }
    const CameraConfig& left() {
        shown = temp.config.get();
        return shown->left_eye;
    }
    cui_rect rect(const char* id) { return widget_rect(shot.ctx(), {static_cast<int>(EyeId::Left)}, id); }
    // A point of the picture: 160 wide in the middle of the square
    void move(double x, double y) {
        const cui_rect area = rect("crop");
        const bool turned = left().rotation_angle % 180 != 0;
        const double width = turned ? 160 * 40 / 60.0 : 160, height = turned ? 160 : 160 * 40 / 60.0;
        shot.move(area.x + static_cast<float>((160 - width) / 2 + x * width), area.y + static_cast<float>((160 - height) / 2 + y * height));
        shot.frames(build);
    }
    void press() {
        shot.press();
        shot.frames(build);
    }
    void release() {
        shot.release();
        shot.frames(build);
    }
    ConfigPtr shown;
};

}  // namespace

TEST_CASE("dragging a crop box") {
    // No crop yet: inside draws a new box, an edge pulls that edge in
    check_box(drag_box(kWholePicture, {0.2, 0.2}, {0.6, 0.7}, 0.05, 0.05), {0.2, 0.2, 0.4, 0.5});
    check_box(drag_box(kWholePicture, {0.0, 0.5}, {0.3, 0.5}, 0.05, 0.05), {0.3, 0, 0.7, 1});
    const CropBox box{0.2, 0.2, 0.4, 0.4};
    check_box(drag_box(box, {0.4, 0.4}, {0.5, 0.9}, 0.05, 0.05), {0.3, 0.6, 0.4, 0.4});  // move
    check_box(drag_box(box, {0.6, 0.6}, {0.9, 0.8}, 0.05, 0.05), {0.2, 0.2, 0.7, 0.6});  // corner
    check_box(drag_box(box, {0.6, 0.4}, {0.0, 0.4}, 0.05, 0.05), {0.2, 0.2, 0.1, 0.4});  // smallest
    check_box(drag_box(box, {0.8, 0.8}, {1.5, 1.5}, 0.05, 0.05), {0.8, 0.8, 0.2, 0.2});  // outside
    // A small box on a wide picture has room to move and to resize
    const CropBox small{0.1, 0.1, 0.1, 0.1};
    check_box(drag_box(small, {0.15, 0.15}, {1, 1}, 7.0 / 132, 7.0 / 66), {0.9, 0.9, 0.1, 0.1});
    check_box(drag_box(small, {0.2, 0.2}, {0.5, 0.4}, 7.0 / 132, 7.0 / 66), {0.1, 0.1, 0.4, 0.3});
}

TEST_CASE("a drag is stored once, at its end") {
    Editor e;
    e.move(0.25, 0.25);
    e.press();
    e.move(0.75, 0.75);
    e.shot.keep("crop drag");
    CHECK_FALSE(e.left().next_crop);
    e.release();
    REQUIRE(e.left().next_crop);
    for (size_t i = 0; i < 4; i++) CHECK((*e.left().next_crop)[i] == doctest::Approx(CropBox{0.25, 0.25, 0.5, 0.5}[i]).epsilon(0.01));
    // Out to the corner of the picture: no crop
    e.settle();
    e.move(0.25, 0.25);
    e.press();
    e.move(0, 0);
    e.release();
    e.settle();
    e.move(0.75, 0.75);
    e.press();
    e.move(1.4, 1.4);
    e.release();
    CHECK_FALSE(e.left().next_crop);
}

TEST_CASE("a press without a move stores nothing, and a turned picture ends a drag") {
    Editor e;
    e.move(0.4, 0.4);
    e.press();
    e.release();
    CHECK_FALSE(e.left().next_crop);
    e.press();
    e.move(0.8, 0.8);
    e.temp.config.edit([](Config& c) { c.left_eye.rotation_angle = 90; });
    e.settle();
    e.release();
    CHECK_FALSE(e.left().next_crop);
}

TEST_CASE("a drag ends when the page is left") {
    Editor e;
    e.move(0.3, 0.3);
    e.press();
    e.move(0.7, 0.7);
    e.editor.cancel_drag();
    e.release();
    CHECK_FALSE(e.left().next_crop);
}

TEST_CASE("turning goes the way it is seen, and Reset keeps the turn") {
    Editor e;
    const auto click = [&](const char* id) {
        e.shot.click(e.rect(id), e.build);
        e.settle();
    };
    click("turn right");
    CHECK(e.left().rotation_angle == 270);
    click("flip h");
    CHECK(e.left().next_flip_h);
    click("turn right");
    CHECK(e.left().rotation_angle == 0);
    click("flip v");
    CHECK(e.left().next_flip_v);
    e.temp.config.edit([](Config& c) {
        c.left_eye.next_crop = CropBox{0.2, 0.2, 0.3, 0.3};
        c.left_eye.rotation_angle = 90;
    });
    click("###reset");
    CHECK_FALSE(e.left().next_crop);
    CHECK_FALSE(e.left().next_flip_h);
    CHECK_FALSE(e.left().next_flip_v);
    CHECK(e.left().rotation_angle == 90);
}

TEST_CASE("a Quest that tracks has no picture to change") {
    Editor e;
    e.temp.config.edit([](Config& c) { c.left_eye.capture_source = std::string("hmd://left"); });
    e.settle();
    e.shot.click(e.rect("flip h"), e.build);
    CHECK_FALSE(e.left().next_flip_h);
    e.move(0.2, 0.2);
    e.press();
    e.move(0.7, 0.7);
    e.release();
    CHECK_FALSE(e.left().next_crop);
}

TEST_CASE("the box is only there while the crop is on, which saves at once") {
    Editor e;
    CHECK(e.rect("crop").w == doctest::Approx(160));
    e.shot.click(widget_rect(e.shot.ctx(), {}, "###crop", test::kCheckboxId), e.build);
    CHECK_FALSE(e.temp.config.get()->settings.gui_next_crop_enabled);
    CHECK_FALSE(e.temp.saved().gui_next_crop_enabled);
    CHECK_FALSE(NextCropEditor::live(e.temp.config.get()->settings));
}
