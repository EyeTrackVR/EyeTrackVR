#include "pipeline/face_runtime.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <thread>
#include <utility>

#include "next/next_view.hpp"
#include "pipeline/eye_runtime.hpp"

namespace etvr {

std::span<const FaceModel> face_models() { return {}; }

bool usable_face_source(const CaptureSource& source, const Config& config) {
    return has_source(source) && source != config.left_eye.capture_source && source != config.right_eye.capture_source &&
           !is_psvr2_source(source) && !is_frame_capture_source(source) && !is_quest_source(source) && !is_quest_stream_source(source);
}

namespace {

// The device and the address of a "uvc:" source
std::pair<std::string, std::string> webcam(const CaptureSource& source) {
    const auto* text = std::get_if<std::string>(&source);
    return text ? parse_uvc_named_source(*text) : std::pair<std::string, std::string>{};
}
bool same_webcam(const CaptureSource& one, const CaptureSource& other) {
    const std::string name = webcam(one).first;
    return !name.empty() && name == webcam(other).first;
}

paths::fs::path model_path(const FaceModel& model) { return paths::resource("assets/models") / paths::from_utf8(model.file); }

// No eye or brow channels. Missing weights go to zero, even if the last frame had them.
bool mouth_weights(FaceShapes& mouth, const FaceShapes& weights) {
    bool valid = false;
    for (auto& [shape, value] : mouth) {
        const auto it = weights.find(shape);
        const bool present = it != weights.end() && std::isfinite(it->second);
        value = present ? std::clamp(it->second, 0.0, 1.0) : 0;
        valid |= present;
    }
    return valid;
}

}  // namespace

struct FaceRuntime::Run {
    FaceRuntime& owner;
    CaptureSource source;
    const bool infer, use_gpu;
    Event stop, ended;
    std::shared_ptr<FrameQueue> frames = std::make_shared<FrameQueue>(1);
    Camera camera;
    std::unique_ptr<FrameTap> tap;
    std::thread capture;

    Run(FaceRuntime& owner, const Config& config, bool infer)
        : owner(owner), source(config.face_camera->capture_source), infer(infer), use_gpu(config.settings.gui_use_gpu),
          camera(owner.store_, std::nullopt, frames, owner.camera_), capture([this] { run(); }) {}

    void request_stop() {
        stop.set();
        frames->wake();
    }

    ~Run() {
        request_stop();
        capture.join();
    }

    void run() {
        log::set_thread_name("CameraFace");
        std::thread worker;
        try {
            if (infer) worker = std::thread([this] { track(); });
            camera.run(stop);
        } catch (const std::exception& e) {
            log::Logger("face").error("Face capture failed: {}", e.what());
        }
        request_stop();
        if (worker.joinable()) worker.join();
        ended.set();
    }

    void track() {
        log::set_thread_name("TrackingFace");
        const log::Logger logger("face");
        bool active = false;
        try {
            const auto& model = *owner.model_;
            auto tracker = model.create(create_inference_session(model_path(model), {}, use_gpu, "face", logger));
            if (!tracker) throw std::runtime_error("Could not create face tracker");
            FaceShapes mouth = babble::neutral_shapes();
            while (!stop.is_set()) {
                const auto frame = frames->pop_for(BabbleTiming{}.silence_s);
                if (stop.is_set()) break;
                bool found = false;
                if (frame) {
                    const ConfigPtr config = owner.store_.get();
                    if (!config->face_camera || !config->settings.gui_pyvrcft || config->settings.gui_babble) continue;
                    const CameraConfig& c = *config->face_camera;
                    const NextView view{clean_crop(c.next_crop), c.next_flip_h, c.next_flip_v};
                    found = mouth_weights(mouth, tracker->track(eye_frame(frame->image, "standard", false, c.rotation_angle, view)));
                }
                if (stop.is_set()) break;
                if (found || active) owner.output_(found ? mouth : babble::neutral_shapes(), found);
                active = found;
            }
        } catch (const std::exception& e) {
            logger.error("Face tracking failed: {}", e.what());
        }
        if (active) owner.output_(babble::neutral_shapes(), false);
    }
};

FaceRuntime::FaceRuntime(ConfigStore& store, CameraDeps camera, BabbleInput::OnFace output, std::span<const FaceModel> models)
    : store_(store), camera_(std::move(camera)), output_(std::move(output)) {
    for (const FaceModel& model : models) {
        std::error_code ec;
        if (!model.create || !paths::fs::is_regular_file(model_path(model), ec)) continue;
        model_ = model;
        break;
    }
}

FaceRuntime::~FaceRuntime() {
    if (camera_.uvc) camera_.uvc->release(this);
}

bool FaceRuntime::stop(double timeout_s) {
    request_stop();
    return !run_ || run_->ended.wait_for(timeout_s);
}

void FaceRuntime::request_stop() {
    if (run_) run_->request_stop();
}

void FaceRuntime::tick(bool paused, bool preview) {
    const ConfigPtr config = store_.get();
    const Settings& settings = config->settings;
    const bool infer = model_ && settings.gui_pyvrcft && !settings.gui_babble;
    const bool wanted = !paused && (preview || infer) && config->face_camera && usable_face_source(config->face_camera->capture_source, *config);
    if (run_) {
        if (config->face_camera && run_->camera.take_uvc_rebind()) {
            run_->source = config->face_camera->capture_source;
            store_.save();
        }
        // The camera itself follows a webcam to another USB port; its address is saved above, with the first picture
        if (wanted && same_webcam(run_->source, config->face_camera->capture_source)) run_->source = config->face_camera->capture_source;
        if (!wanted || run_->source != config->face_camera->capture_source || run_->infer != infer ||
            (infer && run_->use_gpu != settings.gui_use_gpu))
            run_->request_stop();
        if (run_->stop.is_set()) {
            picture_.release();
            if (!run_->ended.is_set()) return;  // a driver may still be inside read()
            run_.reset();
        }
    }
    // Also while it is off, so that an eye camera of the same name that is gone is not replaced by this one
    if (camera_.uvc) {
        const std::string address = config->face_camera ? webcam(config->face_camera->capture_source).second : "";
        if (address.empty()) camera_.uvc->release(this);
        else camera_.uvc->claim(this, address);
    }
    if (!wanted) return;
    if (!run_) run_ = std::make_unique<Run>(*this, *config, infer);
    if (!preview) {
        run_->tap.reset();
        picture_.release();
    } else if (infer && !run_->tap) {
        run_->tap = std::make_unique<FrameTap>(run_->camera);
    }
}

CameraState FaceRuntime::status() const {
    return run_ && !run_->stop.is_set() ? run_->camera.status() : CameraState::Connecting;
}

cv::Mat FaceRuntime::picture() {
    if (status() != CameraState::Connected || (run_->infer && !run_->tap)) return {};
    if (auto frame = run_->tap ? run_->tap->take() : run_->frames->try_pop_newest()) picture_ = std::move(frame->image);
    return picture_;
}

}  // namespace etvr
