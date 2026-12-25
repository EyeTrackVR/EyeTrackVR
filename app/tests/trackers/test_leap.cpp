#include <atomic>
#include <cmath>
#include <limits>
#include <random>

#include "golden_images.hpp"
#include "trackers/leap.hpp"

using namespace etvr;
namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path = fs::temp_directory_path() / ("etvr-leap-" + std::to_string(std::random_device{}()));
    TempDir() { fs::create_directories(path); }
    ~TempDir() { fs::remove_all(path); }
};

// Answers every frame with the same landmarks, but fails on the first and gives no numbers on the second
class FakeSession final : public OnnxSession {
public:
    explicit FakeSession(std::atomic<int>& runs, float value) : runs_(runs), value_(value) {}
    const std::vector<TensorInfo>& inputs() const override { return info_; }
    const std::vector<TensorInfo>& outputs() const override { return info_; }
    const std::map<std::string, std::string>& metadata() const override { return metadata_; }
    const std::vector<std::string>& providers() const override { return providers_; }
    void run(const TensorView&, std::vector<Tensor>& outputs) override {
        if (++runs_ == 1) throw std::runtime_error("first frame is bad");
        const float value = runs_ == 2 ? std::numeric_limits<float>::quiet_NaN() : value_;
        outputs.assign(1, Tensor{{1, 14}, std::vector<float>(14, value)});
    }

private:
    std::atomic<int>& runs_;
    float value_;
    std::vector<TensorInfo> info_;
    std::map<std::string, std::string> metadata_;
    std::vector<std::string> providers_;
};

// Shows the image until its result is there. The frames before it can still be in flight, so a few results are skipped
LeapFrame track(LeapTracker& tracker, const ConfigStore& store, const cv::Mat& image) {
    int fresh = 0;
    for (const double end = now_s() + 10; now_s() < end; sleep_s(0.001)) {
        LeapFrame frame = tracker.run(*store.get(), image, image);
        if (frame.preview.data != image.data && ++fresh == 4) return frame;
    }
    FAIL("no LEAP result");
    return {};
}

}  // namespace

TEST_CASE("LEAP finds the pupil and the lids like Python") {
    const auto golden = golden_json("leap.json");
    TempDir dir;
    ConfigStore store(dir.path);
    store.edit([&](Config& c) {
        c.left_eye.leap_calibrated = true;
        c.left_eye.leap_calibration_percentile_90 = golden["percentile_90"];
        c.left_eye.leap_calibration_percentile_2 = golden["percentile_2"];
        c.settings.gui_use_gpu = false;
    });
    std::atomic<double> now = 0;
    // An hour between two frames: the lid filter lets everything through
    LeapTracker tracker(store, EyeId::Left, create_inference_session, [&] { return now = now + 3600; });
    // E.g. held by the other eye's NEXT session: the CPU must not wait for it
    std::lock_guard directml(dml_inference_mutex());
    cv::Mat plain;
    LeapFrame frame;
    for (const auto& eye : golden["frames"]) {
        CAPTURE(eye["image"].get<std::string>());
        plain = golden_image(eye["image"]);
        frame = track(tracker, store, plain);
        REQUIRE(frame.result);
        // Builds of OpenCV round differently when they resize, and the lid is that error times three
        CHECK(std::abs(frame.result->x - eye["x"].get<double>()) < 0.1);
        CHECK(std::abs(frame.result->y - eye["y"].get<double>()) < 0.1);
        CHECK(std::abs(frame.result->lid - eye["lid"].get<double>()) < 5e-3);
    }
    check_same_drawing(frame.preview, golden_image("leap_drawn.png"), plain);
}

TEST_CASE("the lid calibration takes the same steps as Python") {
    const auto golden = golden_json("leap_lid.json");
    TempDir dir;
    ConfigStore store(dir.path);
    store.edit([&](Config& c) {
        c.settings.leap_calibration_duration = golden["duration"];
        c.right_eye.leap_lid_metric_version = 0;
    });
    LeapLid lid(store, EyeId::Right);
    bool was_calibrated = false;
    for (const auto& row : golden["rows"]) {
        CAPTURE(row[0].get<double>());
        if (const int request = row[2]; request != store.get()->right_eye.leap_calib_request_seq) {
            store.edit([&](Config& c) { c.right_eye.leap_calib_request_seq = request; });
        }
        const double openness = lid.openness(*store.get(), row[1], row[0]);
        const CameraConfig camera = store.get()->right_eye;
        CHECK(openness == doctest::Approx(row[3].get<double>()).epsilon(1e-9));
        CHECK(camera.leap_lid_metric_version == 1);
        CHECK(camera.leap_calibrated == row[4].get<bool>());
        CHECK(camera.leap_calibration_percentile_90 == doctest::Approx(row[5].get<double>()).epsilon(1e-9));
        CHECK(camera.leap_calibration_percentile_2 == doctest::Approx(row[6].get<double>()).epsilon(1e-9));
        if (camera.leap_calibrated && !was_calibrated) {
            ConfigStore restarted(dir.path);
            restarted.load();
            CHECK(restarted.get()->right_eye.leap_calibrated);
        }
        was_calibrated = camera.leap_calibrated;
    }
}

TEST_CASE("LEAP: the GPU setting applies while running, and bad frames do not end it") {
    TempDir dir;
    ConfigStore store(dir.path);
    store.edit([](Config& c) {
        c.left_eye.leap_calibrated = true;
        c.left_eye.leap_calibration_percentile_90 = 0.3;
        c.left_eye.leap_calibration_percentile_2 = -0.2;
        c.settings.gui_use_gpu = false;
    });
    std::atomic<int> cpu_runs = 0, gpu_runs = 0, gpu_built = 0;
    LeapTracker tracker(store, EyeId::Left, [&](const fs::path&, const OnnxOptions&, bool use_gpu, std::string_view, const log::Logger&) {
        gpu_built += use_gpu;
        return std::make_unique<FakeSession>(use_gpu ? gpu_runs : cpu_runs, use_gpu ? 0.75f : 0.5f);
    });
    const cv::Mat image(40, 80, CV_8U, cv::Scalar(90));

    // Nothing is known yet: no gaze in the corner, no closed eye
    const LeapFrame first = tracker.run(*store.get(), image, image);
    CHECK_FALSE(first.result);
    CHECK(first.preview.data == image.data);

    const LeapFrame tracked = track(tracker, store, image);
    CHECK(tracked.result->x == 40);
    CHECK(std::isfinite(tracked.result->lid));  // the filter never saw the bad frame
    CHECK(gpu_built == 0);
    store.edit([](Config& c) { c.settings.gui_use_gpu = true; });
    CHECK(track(tracker, store, image).result->x == 60);
    store.edit([](Config& c) { c.settings.gui_use_gpu = false; });
    CHECK(track(tracker, store, image).result->x == 40);
    CHECK(gpu_built == 1);

    // Stopped: the last result stays
    tracker.stop();
    const int runs = cpu_runs;
    CHECK(tracker.run(*store.get(), image, image).result->x == 40);
    CHECK(tracker.run(*store.get(), image, image).preview.data == image.data);
    CHECK(cpu_runs == runs);
}
