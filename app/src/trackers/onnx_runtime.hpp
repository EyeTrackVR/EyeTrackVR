// ONNX models with GPU choice and CPU fallback (utils/onnx_runtime.py). ONNX Runtime itself stays inside the .cpp
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/log.hpp"

namespace etvr {

enum class TensorType { Float32, Float16, Other };

struct TensorInfo {
    std::string name;
    TensorType type = TensorType::Float32;
    std::vector<int64_t> shape;  // -1 for a dynamic dimension
};

// Input pixels owned by the caller, dense, in row-major order. Float16 is the raw IEEE half (cv::Mat CV_16F)
struct TensorView {
    TensorType type = TensorType::Float32;
    const void* data = nullptr;
    std::vector<int64_t> shape;
};

// An output, always as float32. Outputs of other number types than float32 and float16 have no data
struct Tensor {
    std::vector<int64_t> shape;
    std::vector<float> data;
};

struct OnnxOptions {
    int intra_threads = 1;
    int inter_threads = 1;
    bool mem_pattern = true;  // off for models that may run on DirectML
    // Core ML takes up to half a second to start: the model runs on the CPU until then, and stays there if that is faster
    bool background = true;
    // Core ML rounds weights to half precision, those from 4 on by more than 0.002, which shows in the gaze of some models.
    // Filters with a weight from here on become two, which keeps them exact but takes memory
    double exact_from = 4.0;
};

// A loaded model. Tests replace it with their own
class OnnxSession {
public:
    virtual ~OnnxSession() = default;

    virtual const std::vector<TensorInfo>& inputs() const = 0;
    virtual const std::vector<TensorInfo>& outputs() const = 0;
    // The model's custom metadata
    virtual const std::map<std::string, std::string>& metadata() const = 0;
    // Execution providers it was made with, first choice first, e.g. "CoreMLExecutionProvider", "CPUExecutionProvider"
    virtual const std::vector<std::string>& providers() const = 0;

    // Blocks for one inference. Fills outputs in the order of outputs(), reusing their memory. A Float32 input is converted
    // when the model takes Float16. One caller at a time per session; takes dml_inference_mutex() itself on DirectML.
    // Throws std::runtime_error when the inference fails
    virtual void run(const TensorView& input, std::vector<Tensor>& outputs) = 0;
    // The same with all inputs of a model that has several, in the order of inputs()
    virtual void run_all(std::span<const TensorView> all, std::vector<Tensor>& outputs);
};

// DirectML can crash when several sessions run at once. Only sessions on DirectML take it, inside OnnxSession::run()
std::mutex& dml_inference_mutex();

// The accelerators among available, best first: CUDA, OpenVINO, ROCm, DirectML, CoreML
std::vector<std::string> gpu_providers(const std::vector<std::string>& available);

// What a session asks for here, first choice first; the CPU is always the last one
std::vector<std::string> wanted_providers(bool use_gpu);
// The CPU, or Core ML: these can take a model in parts
bool runs_parts(const std::vector<std::string>& providers);

// Loads a model on the accelerators this ONNX Runtime has (use_gpu) or on the CPU, and falls back to the CPU with a warning.
// component names the model in the log. Slow (up to seconds): not on the UI thread. Throws std::runtime_error when the CPU
// session fails too. Sessions of one model on the CPU or Core ML share it, so a second one takes next to no time or memory.
// On Linux it also finds CUDA in /usr/local/cuda/lib64, for which leap.py restarted the app
std::unique_ptr<OnnxSession> create_inference_session(const std::filesystem::path& model, const OnnxOptions& options, bool use_gpu,
                                                      std::string_view component, const log::Logger& logger);

// A model that is made while it is opened, as steps that run one after the other. A step takes the model's inputs and what the
// steps before it gave, by name
struct OnnxStep {
    std::string file;       // the content of an .onnx file
    bool on_cpu = false;  // also when the others run on Core ML
};
struct OnnxParts {
    std::string name;  // the same name means the same model
    std::function<std::vector<OnnxStep>()> steps;
    std::function<std::vector<OnnxStep>()> core_ml_steps;  // with the same inputs and outputs; empty: always on the CPU
};
// For providers from wanted_providers() that runs_parts(). Throws std::runtime_error like create_inference_session
std::unique_ptr<OnnxSession> open_onnx_parts(const OnnxParts& parts, const OnnxOptions& options, const std::vector<std::string>& providers);

// What trackers take to load their models, so tests can pass fakes. Never returns null
using OnnxSessionFactory = std::function<std::unique_ptr<OnnxSession>(
    const std::filesystem::path& model, const OnnxOptions& options, bool use_gpu, std::string_view component, const log::Logger& logger)>;

// macOS: a model for Core ML that could not go into our cache has a copy in the user's temporary folder, which ONNX Runtime deletes
// with the session. True once there was one: the app ends without closing its sessions, so it has to delete them. Any thread
bool leaves_model_copies();

// The two ONNX Runtime calls behind create_inference_session, replaceable to test the provider choice
struct OnnxBackend {
    std::function<std::vector<std::string>()> available_providers;
    // Throws when the session can't be made with these providers, first choice first
    std::function<std::unique_ptr<OnnxSession>(const std::filesystem::path& model, const OnnxOptions& options,
                                               const std::vector<std::string>& providers)>
        open;
};
std::unique_ptr<OnnxSession> create_inference_session_with(const OnnxBackend& backend, const std::filesystem::path& model,
                                                           const OnnxOptions& options, bool use_gpu, std::string_view component,
                                                           const log::Logger& logger);

}  // namespace etvr
