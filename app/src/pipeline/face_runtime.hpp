// The optional lower face camera. Its only output is the mouth input of the built-in VRCFT sender.
#pragma once
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "camera/camera.hpp"
#include "osc/babble_input.hpp"
#include "trackers/onnx_runtime.hpp"

namespace etvr {

class FaceTracker {
public:
    virtual ~FaceTracker() = default;
    // Cropped and turned BGR picture in, Unified Expression weights out. Empty means no face.
    virtual FaceShapes track(const cv::Mat& picture) = 0;
};

struct FaceModel {
    std::string file;  // relative to assets/models
    std::unique_ptr<FaceTracker> (*create)(std::unique_ptr<OnnxSession>);
};
std::span<const FaceModel> face_models();

bool usable_face_source(const CaptureSource& source, const Config& config);

class FaceRuntime {
public:
    FaceRuntime(ConfigStore& store, CameraDeps camera, BabbleInput::OnFace output, std::span<const FaceModel> models = face_models());
    ~FaceRuntime();
    FaceRuntime(const FaceRuntime&) = delete;

    // UI thread. Without a model the camera is on only while its preview is visible.
    void tick(bool paused, bool preview);
    void request_stop();
    // False when a driver or a silent stream still holds the camera: then this must not be destroyed
    bool stop(double timeout_s);
    cv::Mat picture();
    bool has_model() const { return model_.has_value(); }
    CameraState status() const;

private:
    struct Run;
    ConfigStore& store_;
    const CameraDeps camera_;
    const BabbleInput::OnFace output_;
    std::optional<FaceModel> model_;
    std::unique_ptr<Run> run_;
    cv::Mat picture_;
};

}  // namespace etvr
