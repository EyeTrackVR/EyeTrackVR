// Simulated video and two independent model sessions for tests with running eyes.
#pragma once

#include "fake_cameras.hpp"
#include "pipeline/tracking_controller.hpp"

namespace etvr::pipeline_test {

inline TrackingControllerDeps simulated_tracking(FakeCameras& cameras) {
    TrackingControllerDeps deps;
    deps.steam_frame = deps.psvr2_supported = false;
    deps.timer_resolution = [](bool) {};
    deps.eye.camera = cameras.deps();
    auto& processor = deps.eye.processor;
    processor.onnx = fake_leap;
    processor.next.coordinator = [](auto, bool) { return nullptr; };
    processor.next.generation = [] { return std::int64_t{0}; };
    processor.next.runner = [](const std::string&, bool, EyeId eye) {
        auto model = next_test::fake_model(3, 8, {0.52f, eye == EyeId::Left ? 0.79f : 0.76f, 0, 0.06f, -0.04f});
        return std::make_unique<NextRunner>(eye, NextSession("NEXT_TEST.onnx", std::make_unique<next_test::FakeSession>(model)), now_s);
    };
    return deps;
}

}  // namespace etvr::pipeline_test
