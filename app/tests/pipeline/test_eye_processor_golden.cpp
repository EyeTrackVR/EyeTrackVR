// Whole frame sequences through the eye processor, against Python's (golden/pipeline_eye_processor.py)
#include <atomic>
#include <chrono>
#include <map>
#include <thread>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "../next/next_helpers.hpp"
#include "../trackers/temp_dir.hpp"
#include "core/calibration_state.hpp"
#include "next/next_stereo_model.hpp"
#include "pipeline/eye_processor.hpp"
#include "platform/sound.hpp"

using namespace etvr;

namespace {

const std::string kModel = "assets/models/NEXT_ETVR_122126.onnx";

// How far each number may be off
struct Tolerance {
    double gaze, pupil, lid, dfr;
};

// Counts the finished runs of LEAP's worker
class CountedSession : public OnnxSession {
public:
    CountedSession(std::unique_ptr<OnnxSession> inner, std::shared_ptr<std::atomic<int>> runs)
        : inner_(std::move(inner)), runs_(std::move(runs)) {}
    const std::vector<TensorInfo>& inputs() const override { return inner_->inputs(); }
    const std::vector<TensorInfo>& outputs() const override { return inner_->outputs(); }
    const std::map<std::string, std::string>& metadata() const override { return inner_->metadata(); }
    const std::vector<std::string>& providers() const override { return inner_->providers(); }
    void run(const TensorView& input, std::vector<Tensor>& outputs) override {
        inner_->run(input, outputs);
        ++*runs_;
    }

private:
    std::unique_ptr<OnnxSession> inner_;
    std::shared_ptr<std::atomic<int>> runs_;
};

cv::Mat draw(const Json& what) {
    if (!what[0].is_string()) return next_test::picture(240, what);
    cv::Mat frame(240, 320, CV_8UC1, cv::Scalar(140));
    const cv::Mat eye = cv::imread(ETVR_FIXTURES "/trackers/" + what[0].get<std::string>(), cv::IMREAD_GRAYSCALE);
    REQUIRE(!eye.empty());
    const cv::Point at(what[1], what[2]);
    const cv::Size size(std::min(eye.cols, frame.cols - at.x), std::min(eye.rows, frame.rows - at.y));
    eye(cv::Rect({0, 0}, size)).copyTo(frame(cv::Rect(at, size)));
    cv::cvtColor(frame, frame, cv::COLOR_GRAY2BGR);
    return frame;
}

void check(const char* what, std::optional<double> got, const Json& want, double tolerance) {
    INFO(what << ": got " << got.value_or(NAN) << ", want " << want.dump());
    REQUIRE(got.has_value() == !want.is_null());
    if (got) CHECK(std::abs(*got - want.get<double>()) <= tolerance);
}

void replay(const char* name, bool shared_model, const Tolerance& tolerance) {
    static const Json golden = [] {
        std::ifstream file(ETVR_FIXTURES "/pipeline/eye_processor.json");
        return Json::parse(file);
    }();
    const Json& data = golden.at(name);
    set_sound_hook([](const auto&) {});
    TempDir dir;
    ConfigStore store(dir.path);
    store.update({{"gui_use_gpu", false}, {"gui_max_tracking_speed", 0}, {"gui_use_overlay_cal", false}});
    store.update(data["settings"]);
    store.edit([&](Config& config) {
        config.eye_display_id = data["display"] == "BOTH" ? EyeId::Both : data["display"] == "LEFT" ? EyeId::Left : EyeId::Right;
    });

    double now = data["frames"][0][0].get<double>() - 1.0;
    const auto clock = [&now] { return now; };
    std::shared_ptr<StereoNextCoordinator> coordinator;
    EyeProcessorDeps deps;
    deps.clock = clock;
    deps.next.coordinator = [&](std::string_view, bool) {
        if (shared_model && !coordinator)
            coordinator = std::make_shared<StereoNextCoordinator>(load_next_session(kModel, false, "NEXT Stereo"),
                                                                  StereoNextCoordinator::Options{clock, 0.0});
        return coordinator;
    };
    deps.next.generation = [] { return std::int64_t{0}; };
    deps.next.runner = [&](const std::string& variant, bool use_gpu, EyeId eye) {
        return std::make_unique<NextRunner>(variant, use_gpu, eye, load_next_session(kModel, use_gpu, "NEXT"), clock);
    };
    const auto runs = std::make_shared<std::atomic<int>>(0);
    deps.onnx = [&](const auto& model, const OnnxOptions& options, bool use_gpu, std::string_view component, const log::Logger& logger) {
        return std::make_unique<CountedSession>(create_inference_session(model, options, use_gpu, component, logger), runs);
    };

    OscQueue osc(kOscQueueSize);
    std::map<EyeId, std::unique_ptr<EyeProcessor>> eyes;
    for (const auto& [side, fields] : data["cameras"].items()) {
        const EyeId eye = side == "left" ? EyeId::Left : EyeId::Right;
        store.update_eye(eye, fields, false, false);
        eyes[eye] = std::make_unique<EyeProcessor>(eye, store, std::make_shared<FrameQueue>(2), osc, deps);
    }

    int number = 0;
    for (const Json& frame : data["frames"]) {
        INFO(name << " frame " << number);
        Json changes = frame[3];
        if (changes.erase("recenter")) calibration_state::request_recenter(store, [](double, auto) {});
        if (!changes.empty()) store.update(changes);
        now = frame[0];
        const EyeId eye = frame[1] == "left" ? EyeId::Left : EyeId::Right;
        const int runs_before = *runs;
        eyes[eye]->process({draw(frame[2]), number, 90.0, now - 0.004});
        if (data["settings"].value("gui_LEAP", false)) {  // its result is for the next frame
            for (int waited = 0; *runs == runs_before && waited < 5000; ++waited) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        std::vector<double> brows;
        std::optional<EyeInfo> info;
        while (const auto message = osc.try_pop()) {
            if (const auto* brow = std::get_if<EyebrowMessage>(&*message)) brows.push_back(brow->brow);
            if (const auto* sent = std::get_if<EyeInfoMessage>(&*message)) {
                CHECK(sent->eye == eye);
                info = sent->info;
            }
        }
        REQUIRE(info);
        const Json& want = frame[4];
        CHECK(static_cast<int>(info->info_type) == want[0]);
        check("x", info->x, want[1], tolerance.gaze);
        check("y", info->y, want[2], tolerance.gaze);
        check("dilation", info->pupil_dilation, want[3], tolerance.pupil);
        check("openness", info->blink, want[4], tolerance.lid);
        check("velocity", info->avg_velocity, want[5], 2 * tolerance.gaze);
        check("brow", std::isnan(info->eyebrow) ? std::nullopt : std::optional(info->eyebrow), want[6], tolerance.lid);
        check("squeeze", info->squeeze, want[7], tolerance.lid);
        check("dfr x", info->dfr_x, want[8], tolerance.dfr);
        check("dfr y", info->dfr_y, want[9], tolerance.dfr);
        REQUIRE(brows.size() == want[10].size());
        for (std::size_t i = 0; i < brows.size(); ++i) check("brow message", brows[i], want[10][i], tolerance.lid);
        ++number;
    }
    set_sound_hook({});
}

}  // namespace

TEST_CASE("NEXT on one eye gives Python's output") { replay("mono", false, {1e-3, 1e-3, 1e-3, 1e-3}); }
TEST_CASE("NEXT on both eyes gives Python's output") { replay("stereo", true, {1e-3, 1e-3, 1e-3, 1e-3}); }
TEST_CASE("LEAP gives Python's output") { replay("leap", false, {0.005, 1e-3, 1e-3, 0.01}); }
// Whole pixels: one of them is 1/45 to 1/28 of the gaze
TEST_CASE("DADDY with NEXT's eyelids gives Python's output") { replay("daddy", true, {0.03, 1e-3, 1e-3, 0.04}); }
// Its ellipse is fitted to random samples
TEST_CASE("AHRAC gives Python's output") { replay("ahrac", false, {0.07, 1e-3, 1e-3, 0.075}); }
TEST_CASE("RANSAC 3D gives Python's output") { replay("ransac", false, {0.04, 1e-3, 1e-3, 0.075}); }
TEST_CASE("a change of tracker leaves the next one what Python leaves it") { replay("switch", true, {0.03, 1e-3, 1e-3, 0.04}); }
