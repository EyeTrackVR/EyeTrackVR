// The models behind an OnnxSession: parts that run one after the other, in ONNX Runtime or on Core ML alone
#pragma once
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(__MINGW32__) && !defined(_stdcall)
#define _stdcall __stdcall  // ONNX Runtime's header uses MSVC's spelling
#endif
#include <onnxruntime_cxx_api.h>

#include "trackers/core_ml_cache.hpp"
#include "trackers/onnx_runtime.hpp"

namespace etvr {

inline constexpr const char* kCpu = "CPUExecutionProvider";
inline constexpr const char* kCuda = "CUDAExecutionProvider";
inline constexpr const char* kDirectMl = "DmlExecutionProvider";
inline constexpr const char* kCoreMl = "CoreMLExecutionProvider";
// Of plugin libraries
inline constexpr const char* kWebGpu = "WebGpuExecutionProvider";
inline constexpr const char* kOpenVino = "OpenVINOExecutionProvider";
// What the library for the tracking_device() finds, first choice first, such as "OpenVINOExecutionProvider/NPU"
std::vector<std::string> plugin_providers();

size_t element_count(const std::vector<int64_t>& shape);

// Runs f, and turns ONNX Runtime's errors into those the callers know
template <class F>
auto with_errors(F&& f) {
    try {
        return f();
    } catch (const Ort::Exception& e) {
        throw std::runtime_error(e.what());
    }
}

// One model, or a part of one. Any number of threads may run it at once
class ModelStep {
public:
    virtual ~ModelStep() = default;
    virtual const std::vector<TensorInfo>& inputs() const = 0;
    virtual const std::vector<TensorInfo>& outputs() const = 0;
    // One value per input and output. Outputs that are empty are made here
    virtual void run(const std::vector<const OrtValue*>& inputs, std::vector<Ort::Value>& outputs) = 0;

    std::optional<CoreMlCache> cache;  // where its Core ML model is
};

class OrtModel final : public ModelStep {
public:
    using Providers = std::vector<std::string>;

    OrtModel(const std::filesystem::path& file, const OnnxOptions& options, const Providers& providers);
    // bytes: the content of a file, not needed afterwards. core_ml_cache: a folder for what Core ML makes of the model; empty: made
    // again every time
    OrtModel(const std::string& bytes, const OnnxOptions& options, const Providers& providers, const std::string& core_ml_cache = {});

    const std::vector<TensorInfo>& inputs() const override { return inputs_; }
    const std::vector<TensorInfo>& outputs() const override { return outputs_; }
    std::map<std::string, std::string> metadata() const;
    void run(const std::vector<const OrtValue*>& inputs, std::vector<Ort::Value>& outputs) override;

private:
    template <class Open>
    OrtModel(const OnnxOptions& options, const Providers& providers, const std::string& core_ml_cache, Open&& open);

    bool one_at_a_time_;
    Ort::Session session_{nullptr};
    std::vector<TensorInfo> inputs_;
    std::vector<TensorInfo> outputs_;
    std::vector<const char*> input_names_;
    std::vector<const char*> output_names_;
};

// On Core ML, without the memory that ONNX Runtime keeps around it. Throws std::runtime_error when the cache does not have what
// the proof says. macOS only
std::unique_ptr<ModelStep> open_direct_model(CoreMlCache cache, const CoreMlProof& proof);

// Models that run one after the other
using ModelSteps = std::vector<std::unique_ptr<ModelStep>>;
using ModelStepsPtr = std::shared_ptr<const ModelSteps>;

// The memory one caller reuses between its runs
class RunBuffers {
public:
    // Fills outputs, one per info
    void run(const ModelSteps& steps, const std::vector<TensorInfo>& input_infos, std::span<const TensorView> inputs,
             const std::vector<TensorInfo>& output_infos, std::vector<Tensor>& outputs);

private:
    struct Known {
        const std::string* name;
        Ort::Value value;
    };

    const Ort::Value& value(const std::string& name) const;
    const OrtValue* as_type(const Ort::Value& given, TensorType wanted);

    Ort::MemoryInfo memory_ = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<Known> known_;  // the inputs, and what the steps gave
    std::vector<const OrtValue*> inputs_;
    std::vector<Ort::Value> values_;
    // Inputs in another number type. A deque, as the values point into it
    std::deque<std::vector<char>> converted_;
    std::deque<Ort::Value> converted_values_;
    size_t half_count_ = 0;
};

}  // namespace etvr
