#include "next/next_parts.hpp"

#include <algorithm>
#include <vector>

#include "core/paths.hpp"
#include "next/next_helpers.hpp"
#include "next/next_input.hpp"
#include "trackers/core_ml_model.hpp"

using namespace etvr;
using namespace etvr::next_test;

namespace {

double worst(const cv::Mat& a, const cv::Mat& b) {
    REQUIRE(a.total() == b.total());
    return a.empty() ? 0.0 : cv::norm(a.reshape(1, 1), b.reshape(1, 1), cv::NORM_INF);
}

}  // namespace

TEST_CASE("a model in parts gives what the whole model gives") {
    constexpr double kTolerance = 1e-4;
    for (const std::string path : {"assets/models/NEXT_ETVR_122126.onnx", "assets/models/NEXT_LARGE_PSVR_122026.onnx",
                                   "assets/models/NEXT_BSB_121926.fp16.onnx"}) {
        CAPTURE(path);
        // In float32 like the parts: some CPUs would run the halves as such
        const auto whole_model = [&] {
            onnx::Model model = onnx::Model::read(paths::resource(path));
            model.use_float32();
            return std::vector<OnnxStep>{{model.file()}};
        };
        NextSession whole(path, open_onnx_parts({path, whole_model, {}}, {}, wanted_providers(false)));
        NextSession parts = load_next_session(path, false, "test");
        REQUIRE(parts.in_parts());
        CHECK(parts.info().feat_dim == whole.info().feat_dim);
        CHECK(parts.info().tap_shape == whole.info().tap_shape);
        CHECK(parts.info().gaze_space == whole.info().gaze_space);
        NextInput input(parts.info());
        const std::vector<cv::Mat> pictures = {{}, input.resize(picture(240, 100, 120, 40)), input.resize(picture(240, 150, 90, 60))};
        for (const cv::Mat& left : pictures) {
            for (const cv::Mat& right : pictures) {
                input.set(0, left);
                input.set(1, right);
                cv::Mat floats;
                input.tensor().convertTo(floats, CV_32F);
                const NextOutputs want = whole.run(floats), got = parts.run(input.tensor());
                CHECK(worst(cv::Mat(got.values), cv::Mat(want.values)) < kTolerance);
                REQUIRE(got.pupil.has_value() == want.pupil.has_value());
                if (got.pupil) CHECK(worst(cv::Mat(*got.pupil), cv::Mat(*want.pupil)) < kTolerance);
                CHECK(worst(got.feat, want.feat) < kTolerance);
                CHECK(worst(got.tap, want.tap) < kTolerance);
            }
        }
    }
}

TEST_CASE("the part for the Neural Engine gives the same on the CPU") {
    for (const std::string path : {"assets/models/NEXT_ETVR_122126.onnx", "assets/models/NEXT_XL_BSB_121926.onnx"}) {
        CAPTURE(path);
        const auto backbone = [&](bool prepared) {
            onnx::Model model = split_next_model(onnx::Model::read(paths::resource(path))).backbone;
            if (prepared) prepare_for_core_ml(model, OnnxOptions{}.exact_from);
            const auto left = [&](const char* op) {
                return std::count_if(model.nodes.begin(), model.nodes.end(), [&](const onnx::Node& node) { return node.op == op; });
            };
            CHECK((left("Gemm") == 0) == prepared);
            return std::vector<OnnxStep>{{model.file()}};
        };
        std::vector<Tensor> want, got;
        for (const bool prepared : {false, true}) {
            const auto session = open_onnx_parts({path + (prepared ? " prepared" : " plain"), [&] { return backbone(prepared); }, {}}, {},
                                                 wanted_providers(false));
            std::vector<float> pixels(static_cast<size_t>(session->inputs()[0].shape[2] * session->inputs()[0].shape[3]));
            for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = static_cast<float>(i * 7919 % 256) / 128.0f - 1.0f;
            session->run({TensorType::Float32, pixels.data(), session->inputs()[0].shape}, prepared ? got : want);
        }
        REQUIRE(got.size() == want.size());
        for (size_t i = 0; i < got.size(); ++i) {
            CHECK(got[i].shape == want[i].shape);
            CHECK(worst(cv::Mat(got[i].data), cv::Mat(want[i].data)) < 1e-3);
        }
    }
}

TEST_CASE("a model that is built another way runs as a whole") {
    const std::string path = ETVR_REPO "/tests/fixtures/NEXT_TAP_FIXTURE.onnx";
    CHECK_THROWS_AS(split_next_model(onnx::Model::read(path)), std::runtime_error);
    CHECK_FALSE(load_next_session(path, false, "test").in_parts());
}
