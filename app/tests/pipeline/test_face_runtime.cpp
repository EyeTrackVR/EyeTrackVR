#include <limits>

#include "doctest.h"
#include "fake_cameras.hpp"
#include "pipeline/face_runtime.hpp"
#include "platform/private_files.hpp"
#include "support.hpp"

using namespace etvr;
using vrcft::Shape;

namespace {

// The tiny identity model carries the picture dimensions and one pixel through a real ONNX session.
class TestFace final : public FaceTracker {
public:
    explicit TestFace(std::unique_ptr<OnnxSession> session) : session_(std::move(session)) {}

    FaceShapes track(const cv::Mat& image) override {
        if (image.cols == 240) return {};  // no face
        const float pixels[] = {static_cast<float>(image.cols) / 240, static_cast<float>(image.rows) / 240,
                                image.at<cv::Vec3b>(60, 5)[0] < 40 ? 1.5f : 0.0f};
        std::vector<Tensor> out;
        session_->run({TensorType::Float32, pixels, {1, 3}}, out);
        const auto& values = out.at(0).data;
        return {{Shape::JawOpen, values.at(0)}, {Shape::TongueOut, values.at(1)}, {Shape::MouthClosed, values.at(2)},
                {Shape::MouthFrownLeft, -1}, {Shape::JawLeft, std::numeric_limits<double>::quiet_NaN()}, {Shape::EyeWideLeft, 1}};
    }

private:
    std::unique_ptr<OnnxSession> session_;
};

const FaceModel kModels[] = {{ETVR_FIXTURES "/trackers/half.onnx", [](std::unique_ptr<OnnxSession> session) -> std::unique_ptr<FaceTracker> {
                                  return std::make_unique<TestFace>(std::move(session));
                              }}};

struct Rig {
    private_files::TempDir dir{"etvr-face-"};
    ConfigStore store{dir.path()};
    pipeline_test::FakeCameras cameras;
    BoundedQueue<std::pair<FaceShapes, bool>> output{1};
    BabbleInput::OnFace send = [this](const FaceShapes& shapes, bool active) { output.push_latest({shapes, active}); };

    void enable() {
        store.edit([](Config& c) {
            c = config_from_json({{"settings", {{"gui_face_tracking", true}, {"gui_use_gpu", false}, {"gui_setup_mode", "bigscreen"}}},
                                  {"face_camera", {{"capture_source", 0}, {"rotation_angle", 90}, {"next_flip_h", true},
                                                   {"next_crop", {0, 0, 0.75, 0.5}}}}});
        });
    }
};

}  // namespace

TEST_CASE("the hidden face path opens nothing, even with a tracker registered") {
    Rig rig;
    FaceRuntime face(rig.store, rig.cameras.deps(), rig.send, kModels);
    face.tick(false, true);
    CHECK(face.picture().empty());
    CHECK(rig.cameras.opened().empty());
    CHECK_FALSE(rig.output.try_pop());
}

TEST_CASE("without a face model only an open preview needs the camera") {
    Rig rig;
    rig.enable();
    FaceRuntime face(rig.store, rig.cameras.deps(), rig.send);
    CHECK_FALSE(face.has_model());
    face.tick(false, false);
    face.tick(true, true);
    CHECK(rig.cameras.opened().empty());
    face.tick(false, true);
    REQUIRE(wait_until([&] { return !face.picture().empty(); }));
    CHECK(face.picture().size() == cv::Size(240, 240));
    CHECK(rig.cameras.opened() == std::vector<std::string>{"0"});
    face.tick(false, false);
    CHECK(face.picture().empty());
    CHECK(wait_until([&] { return rig.cameras.open_now == 0; }));
    CHECK_FALSE(rig.output.try_pop());
}

TEST_CASE("face inference uses the crop and orientation, leaves eyes alone and releases the mouth for Babble") {
    Rig rig;
    rig.enable();
    FaceRuntime face(rig.store, rig.cameras.deps(), rig.send, kModels);
    REQUIRE(face.has_model());
    face.tick(false, true);
    const auto sample = rig.output.pop_for(5);
    REQUIRE(sample);
    CHECK(sample->second);
    const FaceShapes& mouth = sample->first;
    CHECK(mouth.at(Shape::JawOpen) == 0.5);
    CHECK(mouth.at(Shape::TongueOut) == 0.75);
    CHECK(mouth.at(Shape::MouthClosed) == 1);
    CHECK(mouth.at(Shape::MouthFrownLeft) == 0);
    CHECK(mouth.at(Shape::JawLeft) == 0);
    CHECK_FALSE(mouth.contains(Shape::EyeWideLeft));
    REQUIRE(wait_until([&] { return !face.picture().empty(); }));
    CHECK(face.picture().size() == cv::Size(240, 240));
    face.tick(false, false);
    const auto crop = rig.store.get()->face_camera->next_crop;
    const auto neutral = [&] {
        const auto frame = rig.output.try_pop();
        return frame && !frame->second && frame->first == babble::neutral_shapes();
    };
    rig.store.edit([](Config& c) { c.edit_camera(std::nullopt, [](CameraConfig& camera) { camera.next_crop.reset(); }); });
    REQUIRE(wait_until(neutral));
    rig.store.edit([&](Config& c) { c.edit_camera(std::nullopt, [&](CameraConfig& camera) { camera.next_crop = crop; }); });
    const auto resumed = rig.output.pop_for(2);
    REQUIRE(resumed);
    CHECK(resumed->second);
    rig.store.update({{"gui_babble", true}});
    face.tick(false, false);
    REQUIRE(wait_until(neutral));
    CHECK(wait_until([&] { return rig.cameras.open_now == 0; }));
    face.tick(false, false);
    CHECK(rig.cameras.opened().size() == 1);
}

TEST_CASE("the face camera leaves both eyes and headset sources alone") {
    Config config;
    config.left_eye.capture_source = 0;
    config.right_eye.capture_source = "COM4";
    CHECK_FALSE(usable_face_source(0, config));
    CHECK_FALSE(usable_face_source("COM4", config));
    CHECK_FALSE(usable_face_source("frame://left", config));
    CHECK_FALSE(usable_face_source("hmd://right", config));
    CHECK_FALSE(usable_face_source("hmdcam://left", config));
    CHECK_FALSE(usable_face_source(psvr2::kSource, config));
    CHECK(usable_face_source(2, config));
}
