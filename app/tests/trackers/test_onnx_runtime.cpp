// Provider choice: the CPU unless the GPU is asked for, accelerators in their order of preference
#include <limits>
#include <stdexcept>

#include "core/paths.hpp"
#include "doctest.h"
#include "real_models.hpp"
#include "trackers/core_ml_model.hpp"
#include "trackers/onnx_model.hpp"
#include "trackers/onnx_runtime.hpp"

using namespace etvr;
using Providers = std::vector<std::string>;

namespace {

const log::Logger logger("test");

class NamedSession final : public OnnxSession {
public:
    explicit NamedSession(Providers providers) : providers_(std::move(providers)) {}
    const std::vector<TensorInfo>& inputs() const override { return info_; }
    const std::vector<TensorInfo>& outputs() const override { return info_; }
    const std::map<std::string, std::string>& metadata() const override { return metadata_; }
    const Providers& providers() const override { return providers_; }
    void run(const TensorView&, std::vector<Tensor>&) override {}

private:
    Providers providers_;
    std::vector<TensorInfo> info_;
    std::map<std::string, std::string> metadata_;
};

struct FakeOrt {
    Providers available;
    std::string broken;
    std::vector<Providers> tried;

    std::unique_ptr<OnnxSession> create(bool use_gpu) {
        const OnnxBackend backend{[this] { return available; },
                                  [this](const std::filesystem::path&, const OnnxOptions&, const Providers& providers) {
                                      tried.push_back(providers);
                                      if (providers.front() == broken) throw std::runtime_error("provider unavailable");
                                      return std::unique_ptr<OnnxSession>(new NamedSession(providers));
                                  }};
        return create_inference_session_with(backend, "model.onnx", {}, use_gpu, "test", logger);
    }
};

}  // namespace

TEST_CASE("providers: accelerators in order of preference, only when asked for") {
    FakeOrt ort{{"CoreMLExecutionProvider", "CPUExecutionProvider", "CUDAExecutionProvider", "AzureProvider"}, "", {}};
    CHECK(ort.create(false)->providers() == Providers{"CPUExecutionProvider"});
    ort.create(true);
    CHECK(ort.tried.back() == Providers{"CUDAExecutionProvider", "CoreMLExecutionProvider", "CPUExecutionProvider"});
    ort.available = {"DmlExecutionProvider", "CPUExecutionProvider"};
    CHECK(ort.create(true)->providers() == Providers{"DmlExecutionProvider", "CPUExecutionProvider"});
}

TEST_CASE("a broken accelerator falls back to the CPU, a broken CPU session is an error") {
    FakeOrt ort{{"DmlExecutionProvider", "CPUExecutionProvider"}, "DmlExecutionProvider", {}};
    std::string warning;
    log::set_sink([&](log::Level level, std::string_view, std::string_view message) {
        if (level == log::Level::Warning) warning = message;
    });
    CHECK(ort.create(true)->providers() == Providers{"CPUExecutionProvider"});
    log::set_sink(nullptr);
    CHECK(warning == "test GPU ONNX session unavailable (provider unavailable); falling back to CPU.");
    ort.broken = "CPUExecutionProvider";
    CHECK_THROWS_AS(ort.create(false), std::runtime_error);
    CHECK_THROWS_AS(create_inference_session("no such model.onnx", {}, false, "test", logger), std::runtime_error);
}

TEST_CASE("a half precision model takes float32 and half pixels, and answers in float32") {
    auto session = create_inference_session(ETVR_FIXTURES "/trackers/half.onnx", {}, false, "test", logger);
    CHECK(session->inputs()[0].type == TensorType::Float16);
    CHECK(session->inputs()[0].shape == std::vector<int64_t>{-1, 3});
    CHECK(session->metadata().at("gaze_space") == "norm");

    const std::vector<float> pixels = {0.1f, 255.0f, -2.5f, 0.0f, 1.0f, 70000.0f};
    const std::vector<uint16_t> halves = {0x2E66, 0x5BF8, 0xC100, 0x0000, 0x3C00, 0x7C00};
    const std::vector<float> answer = {0.0999755859375f, 255.0f, -2.5f, 0.0f, 1.0f, std::numeric_limits<float>::infinity()};
    std::vector<Tensor> outputs;
    session->run({TensorType::Float32, pixels.data(), {2, 3}}, outputs);
    CHECK(outputs[0].data == answer);
    CHECK(outputs[0].shape == std::vector<int64_t>{2, 3});
    session->run({TensorType::Float16, halves.data(), {2, 3}}, outputs);
    CHECK(outputs[0].data == answer);
}

#ifndef __APPLE__  // test_core_ml_mac.cpp has it with the cache
TEST_CASE("the accelerated session agrees with the CPU one") {
    // Without an accelerator this compares two CPU sessions
    check_like_the_cpu(*pfld(true), *daddy(true));
}
#endif

TEST_CASE("a model for Core ML gives the same on the CPU") {
    const auto prepared = [](const std::string& name) {
        const auto make = [=] {
            onnx::Model model = onnx::Model::read(paths::resource("assets/models/" + name));
            prepare_for_core_ml(model, OnnxOptions{}.exact_from);
            return std::vector<OnnxStep>{{model.file()}};
        };
        return open_onnx_parts({"prepared for Core ML: " + name, make, {}}, {}, wanted_providers(false));
    };
    check_near(landmarks(*prepared("pfld-sim.onnx")), landmarks(*pfld(false)), 1e-5);
    check_near(heatmaps(*prepared("daddy230210.onnx"), "eye_open.png"), heatmaps(*daddy(false), "eye_open.png"), 1e-4);
}

TEST_CASE("the steps of a model run one after the other") {
    const auto file = paths::resource("assets/models/pfld-sim.onnx");
    const OnnxParts parts{"in steps",
                          [=] {
                              const onnx::Model model = onnx::Model::read(file);
                              // Up to the last tensor that all of the rest hangs on, then the rest
                              const std::string& middle = model.nodes[model.nodes.size() / 4].outputs[0];
                              const onnx::Value between{middle, onnx::kFloat, {}};
                              const onnx::Model second = model.cut({model.inputs[0], between}, model.outputs);
                              return std::vector<OnnxStep>{{model.cut(model.inputs, {between}).file()}, {second.file()}};
                          },
                          {}};
    check_near(landmarks(*open_onnx_parts(parts, {}, wanted_providers(false))), landmarks(*pfld(false)), 1e-5);
}
