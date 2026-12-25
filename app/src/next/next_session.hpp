// One loaded NEXT ONNX model: what its file says about itself, and a run (the session half of next_model.py and
// next_stereo_model.py). Tests put their own OnnxSession behind it
#pragma once
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "core/eye.hpp"
#include "trackers/onnx_runtime.hpp"

namespace etvr {

// Whether each eye had a usable picture in a pass
struct EyesValid {
    bool left = true;
    bool right = true;
    bool operator[](EyeId eye) const { return eye == EyeId::Left ? left : right; }
    bool operator==(const EyesValid&) const = default;
};

struct NextModelInfo {
    std::string path;  // as passed to load_next_session, e.g. "assets/models/NEXT_ETVR_122126.onnx"
    int input_size = 0;      // pixels, square
    int input_channels = 0;  // 3 per picture: 6 * temporal_frames for a model of both eyes
    bool half_input = false;  // the input is float16
    bool raw_input = false;   // RGB 0..255; else normalized with the ImageNet mean and deviation
    bool hybrid = false;      // one model for both eyes, with a gaze per eye
    std::string gaze_space = "norm";  // or "tan": the gaze outputs are tangents
    int temporal_frames = 1;
    int frame_stride = 2;
    int output_size = 0;  // values per pass: 5 (one eye), 8 or 12 (both)
    bool has_pupil = false;
    std::optional<int> feat_dim;                  // features per eye, when the model has a "feat" output of fixed size
    std::optional<std::array<int, 3>> tap_shape;  // channels, height, width per eye of the "tap" output

    int input_type() const { return half_input ? CV_16F : CV_32F; }
};

// The raw outputs of one pass. The matrices are fresh every pass, so a copy (which shares the data) may be kept
struct NextOutputs {
    // 5: brow, lid, squeeze, gaze x, y. 8: brow, lid, squeeze of the left eye, of the right eye, fused gaze x, y.
    // 12: those 8, then gaze x, y of the left eye alone and of the right eye alone
    std::vector<float> values;
    std::optional<std::array<float, 2>> pupil;  // left, right
    cv::Mat feat;  // CV_32F, 2 x feat_dim (left, right); empty without one
    cv::Mat tap;   // CV_32F, 2 x channels x height x width; empty without one
};

// What the large part of a model of both eyes made of one eye's picture
struct NextFeatures {
    bool present = false;       // there is a picture, not only black
    std::vector<Tensor> parts;  // for the head
};
using NextFeaturesPtr = std::shared_ptr<const NextFeatures>;

class NextSession {
public:
    // A model of both eyes in parts (next_parts.hpp)
    struct Parts {
        std::array<std::unique_ptr<OnnxSession>, 2> encoders;  // left, right: the same model
        std::unique_ptr<OnnxSession> head;
    };

    // path: as in NextModelInfo. Reads the info from the session; throws std::runtime_error when that is no NEXT model
    NextSession(std::string path, std::unique_ptr<OnnxSession> session);
    // input: that of the whole model
    NextSession(std::string path, const TensorInfo& input, Parts parts);
    NextSession(NextSession&&) noexcept = default;
    NextSession& operator=(NextSession&&) noexcept = default;

    const NextModelInfo& info() const { return info_; }
    // input: 1 x input_channels x input_size x input_size, continuous, of info().input_type(). Blocks for the inference.
    // One caller at a time. Throws when the inference fails
    NextOutputs run(const cv::Mat& input);

    // The model runs in parts: encode() once for each picture, then the cheap join() for each pair of them gives what run()
    // gives for the two pictures
    bool in_parts() const { return head_in_ != nullptr; }
    // The input's three channels of one picture. eye: 0 left, 1 right. One caller at a time per eye, also next to join()
    NextFeaturesPtr encode(size_t eye, const cv::Mat& picture);
    // One caller at a time
    NextOutputs join(const NextFeatures& left, const NextFeatures& right);

private:
    void read_info(std::string path, const TensorInfo& input, const std::vector<TensorInfo>& outputs,
                   const std::map<std::string, std::string>& metadata);
    NextOutputs read_outputs();

    std::unique_ptr<OnnxSession> session_;  // the whole model, or the head
    std::array<std::unique_ptr<OnnxSession>, 2> encoders_;
    // The head's input: presence of the left and the right eye, then the parts with left over right
    struct HeadInput {
        std::array<float, 2> present{};
        std::vector<std::vector<float>> parts;
        std::vector<TensorView> views;
    };
    std::unique_ptr<HeadInput> head_in_;
    NextModelInfo info_;
    int pupil_index_ = -1;  // outputs, -1 for none
    int feat_index_ = -1;
    int tap_index_ = -1;
    TensorView view_;              // the input's shape
    std::vector<Tensor> outputs_;  // reused
};

// model_path is relative to the resource folder, or absolute. component names the model in the log ("NEXT Stereo").
// Slow (up to seconds with an accelerator). Falls back from the GPU to the CPU by itself; throws when neither can load it
NextSession load_next_session(const std::string& model_path, bool use_gpu, const std::string& component, int intra_threads = 1);

}  // namespace etvr
