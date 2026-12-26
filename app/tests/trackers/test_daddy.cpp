#include <cmath>

#include "golden_images.hpp"
#include "support.hpp"
#include "trackers/daddy.hpp"

using namespace etvr;

TEST_CASE("an empty heatmap reads as the origin, not a random pixel") {
    const cv::Mat empty = cv::Mat::zeros(kDaddyHeatmapSize, kDaddyHeatmapSize, CV_32F);
    const auto peaks = get_final_preds({empty}, {192, 192});
    REQUIRE(peaks.size() == 1);
    CHECK(peaks[0].x == 0);
    CHECK(peaks[0].y == 0);
    CHECK(peaks[0].score == 0);
}

TEST_CASE("landmarks are found between heatmap pixels, scaled to the image's width and height") {
    cv::Mat heatmap(kDaddyHeatmapSize, kDaddyHeatmapSize, CV_32F);
    for (int y = 0; y < heatmap.rows; ++y) {
        for (int x = 0; x < heatmap.cols; ++x) {
            heatmap.at<float>(y, x) = static_cast<float>(std::exp(-(std::pow(x - 20.3, 2) + std::pow(y - 30.6, 2)) / 8.0));
        }
    }
    const auto peaks = get_final_preds({heatmap}, {480, 96});
    CHECK(std::abs(peaks[0].x / 10 - 20.3) < 0.1);
    CHECK(std::abs(peaks[0].y / 2 - 30.6) < 0.1);
}

TEST_CASE("DADDY follows the eyes like Python") {
    const auto golden = golden_json("trackers/daddy.json");

    // The landmarks before smoothing. This picture has the model's input size
    const log::Logger logger("test");
    auto session = create_inference_session(paths::resource("assets/models/daddy230210.onnx"), {}, false, "DADDY", logger);
    cv::Mat input;
    golden_image("eye_open.png").convertTo(input, CV_32F, 1 / 255.0);
    std::vector<Tensor> outputs;
    session->run({TensorType::Float32, input.data, {1, 1, kDaddyInputSize, kDaddyInputSize}}, outputs);
    REQUIRE(outputs[0].shape == std::vector<int64_t>{1, 11, kDaddyHeatmapSize, kDaddyHeatmapSize});
    std::vector<cv::Mat> heatmaps;
    for (int i = 0; i < 11; ++i) {
        heatmaps.emplace_back(kDaddyHeatmapSize, kDaddyHeatmapSize, CV_32F, outputs[0].data.data() + i * kDaddyHeatmapSize * kDaddyHeatmapSize);
    }
    const auto peaks = get_final_preds(heatmaps, {golden["size"][0].get<double>(), golden["size"][1].get<double>()});
    REQUIRE(peaks.size() == golden["points"].size());
    for (size_t i = 0; i < peaks.size(); ++i) {
        CAPTURE(i);
        CHECK(std::abs(peaks[i].x - golden["points"][i][0].get<double>()) < 0.02);
        CHECK(std::abs(peaks[i].y - golden["points"][i][1].get<double>()) < 0.02);
        CHECK(std::abs(peaks[i].score - golden["scores"][i].get<double>()) < 1e-3);
    }

    // One tracker over a sequence, smoothing included. The user turns the GPU setting on and off meanwhile
    double now = golden["start"];
    bool gpu = false;
    const auto on_cpu = [](const auto& model, const OnnxOptions& options, bool, std::string_view component, const log::Logger& log) {
        return create_inference_session(model, options, false, component, log);
    };
    DaddyTracker tracker(on_cpu, [&] { return now; }, gpu);
    cv::Mat plain, drawn;
    for (const auto& frame : golden["frames"]) {
        plain = golden_image(frame["image"]);
        drawn = plain.clone();
        now = frame["t"];
        tracker.use_gpu(gpu = !gpu);
        const cv::Point pupil = tracker.run(drawn);
        CHECK(std::abs(pupil.x - frame["x"].get<int>()) <= 1);
        CHECK(std::abs(pupil.y - frame["y"].get<int>()) <= 1);
    }
    check_same_drawing(drawn, golden_image("daddy_drawn.png"), plain);
}
