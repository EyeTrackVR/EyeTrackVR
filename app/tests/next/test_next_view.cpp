#include "next/next_view.hpp"

#include <cmath>

#include "next/next_helpers.hpp"

using namespace etvr;
using namespace etvr::next_test;

namespace {

bool same(const cv::Mat& a, const cv::Mat& b) { return a.size() == b.size() && cv::norm(a, b, cv::NORM_INF) == 0; }

}  // namespace

TEST_CASE("the mirror always applies, the crop and the vertical flip only while turned on") {
    Settings settings;
    CameraConfig camera;
    settings.gui_next_crop_enabled = true;
    CHECK_FALSE(next_view(settings, camera));
    settings.gui_next_crop_enabled = false;
    camera.next_crop = CropBox{0.1, 0.1, 0.5, 0.5};
    camera.next_flip_v = true;
    CHECK_FALSE(next_view(settings, camera));
    camera.next_flip_h = true;
    CHECK(next_view(settings, camera) == NextView{std::nullopt, true, false});
    settings.gui_next_crop_enabled = true;
    CHECK(next_view(settings, camera) == NextView{camera.next_crop, true, true});
    camera.capture_source = std::string("hmd://left");
    CHECK_FALSE(next_view(settings, camera));
    camera.capture_source = std::string("hmdcam://left");
    CHECK(next_view(settings, camera));
}

TEST_CASE("a crop is kept in the picture") {
    const auto box = clean_crop(CropBox{0.95, -1.0, 0.5, 0.01});
    REQUIRE(box);
    check_near(*box, {0.5, 0.0, 0.5, 0.1}, 1e-12, "box");
    CHECK_FALSE(clean_crop(std::nullopt));
    CHECK_FALSE(clean_crop(CropBox{0.0, 0.0, 0.0, 1.0}));
    CHECK_FALSE(clean_crop(CropBox{NAN, 0.0, 1.0, 1.0}));
    CHECK_FALSE(clean_crop(CropBox{0.0, 0.0, 0.9995, 1.0}));
}

TEST_CASE("NEXT gets what is in the box, and a turn goes the way it is seen") {
    cv::Mat raw(40, 60, CV_8UC3);
    cv::randu(raw, 0, 256);
    const CropBox box{0.1, 0.2, 0.5, 0.3};
    for (const int angle : {0, 90, 180, 270}) {
        for (const bool flip_h : {false, true}) {
            for (const bool flip_v : {false, true}) {
                CAPTURE(angle);
                CAPTURE(flip_h);
                CAPTURE(flip_v);
                const cv::Mat seen = eye_frame(raw, "standard", true, angle, NextView{std::nullopt, flip_h, flip_v});
                const CropBox stored = crop_from_seen(box, angle, flip_h, flip_v);
                check_near(crop_to_seen(stored, angle, flip_h, flip_v), Json(box), 1e-12, "box");
                const cv::Mat want = crop_frame(seen, box);
                CHECK(same(eye_frame(raw, "standard", true, angle, NextView{clean_crop(stored), flip_h, flip_v}), want));

                for (const bool clockwise : {false, true}) {
                    const int next = next_rotation(angle, clockwise, flip_h, flip_v);
                    cv::Mat turned;
                    cv::rotate(seen, turned, clockwise ? cv::ROTATE_90_CLOCKWISE : cv::ROTATE_90_COUNTERCLOCKWISE);
                    CHECK(same(eye_frame(raw, "standard", true, next, NextView{std::nullopt, flip_h, flip_v}), turned));
                }
            }
        }
    }
    // From a slider's angle to the next quarter turn
    CHECK(next_rotation(10, true, false, false) == 0);
    CHECK(next_rotation(10, false, false, false) == 90);
    CHECK(next_rotation(-10, false, false, false) == 0);
}
