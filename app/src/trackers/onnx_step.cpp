#include "trackers/onnx_step.hpp"

#include <algorithm>
#include <functional>
#include <mutex>
#include <numeric>
#include <unordered_map>
#include <utility>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

#if defined(__linux__)
#include <dlfcn.h>
#endif

#include "core/paths.hpp"
#include "trackers/core_ml_session.hpp"
#include "trackers/fast_operators.hpp"
#include "trackers/tracking_device.hpp"

namespace etvr {
namespace {

const log::Logger logger("onnx_runtime");

Ort::Env& ort_env() {
    // Never destroyed: sessions can still be alive while static objects are torn down
    static Ort::Env* env = [] {
        auto* made = new Ort::Env(ORT_LOGGING_LEVEL_WARNING, "EyeTrackVR");
        made->DisableTelemetryEvents();
        return made;
    }();
    return *env;
}

#if defined(__linux__)
// Loads the CUDA libraries from their usual place, so the CUDA provider finds them already loaded without LD_LIBRARY_PATH
void preload_cuda() {
    namespace fs = std::filesystem;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::string folder = "/usr/local/cuda/lib64";
        if (paths::env("LD_LIBRARY_PATH").find(folder) != std::string::npos) return;
        std::vector<std::string> files;
        std::error_code error;
        for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
            files.push_back(it->path().filename().string());
        }
        // Each one needs only those before it
        for (const char* library : {"libcudart", "libnvrtc", "libcublasLt", "libcublas", "libcurand", "libcufft", "libcudnn"}) {
            const std::string prefix = std::string(library) + ".so.";
            for (const std::string& file : files) {
                // The name a program asks for: only the major version follows
                if (file.size() <= prefix.size() || file.compare(0, prefix.size(), prefix) != 0) continue;
                if (file.find_first_not_of("0123456789", prefix.size()) != std::string::npos) continue;
                dlopen((folder + "/" + file).c_str(), RTLD_NOW | RTLD_GLOBAL);
            }
        }
    });
}
#endif

// A device of a plugin library, which ort_env() has to know first. Its name is the provider's, a slash and the kind of device
struct PluginDevice {
    std::string name;
    Ort::ConstEpDevice device{nullptr};
};

// GPUs through Vulkan, or what OpenVINO finds. The library is loaded at the first call, for the device wanted then
const std::vector<PluginDevice>& plugin_devices() {
    static const std::vector<PluginDevice> all = [] {
        std::vector<PluginDevice> found;
        const bool openvino = tracking_device() == TrackingDevice::OpenVino;
        const std::filesystem::path library = openvino ? openvino::installed() : gpu_plugin();
        if (library.empty()) return found;
        const std::string wanted = openvino ? kOpenVino : kWebGpu;
        try {
            with_errors([&] {
                ort_env().RegisterExecutionProviderLibrary(wanted.c_str(), library.native());
                for (const auto& [type, name] : {std::pair{OrtHardwareDeviceType_GPU, "GPU"}, {OrtHardwareDeviceType_NPU, "NPU"},
                                                 {OrtHardwareDeviceType_CPU, "CPU"}}) {
                    // The first of a kind. A GPU that is none is a driver that draws on the CPU
                    if (!openvino && type != OrtHardwareDeviceType_GPU) continue;
                    for (const Ort::ConstEpDevice& device : ort_env().GetEpDevices()) {
                        if (device.EpName() != wanted || device.Device().Type() != type) continue;
                        found.push_back({wanted + "/" + name, device});
                        break;
                    }
                }
            });
        } catch (const std::exception& e) {
            logger.warning("{} can't be used: {}", wanted, e.what());
        }
        if (found.empty()) logger.info("{} finds no device here", wanted);
        return found;
    }();
    return all;
}

void append_plugin(Ort::SessionOptions& options, const std::string& provider) {
    const auto& devices = plugin_devices();
    const auto found = std::find_if(devices.begin(), devices.end(), [&](const PluginDevice& device) { return device.name == provider; });
    if (found == devices.end()) throw std::runtime_error("Unknown execution provider " + provider);
    std::unordered_map<std::string, std::string> all;
    if (provider.starts_with(kOpenVino)) {
        // Compiled models are kept for the next start. On the CPU one thread, as ours: it would take all cores
        const std::string kind = provider.substr(provider.find('/') + 1);
        nlohmann::json config{{"CACHE_DIR", paths::to_utf8(openvino::installed().parent_path() / "cache")}};
        if (kind == "CPU") config["INFERENCE_NUM_THREADS"] = "1";
        all["load_config"] = nlohmann::json{{kind, config}}.dump();
    }
    options.AppendExecutionProvider_V2(ort_env(), {found->device}, all);
}

// core_ml_cache: a folder for what Core ML makes of the model; empty: made again every time
void append_provider(Ort::SessionOptions& options, const std::string& provider, const std::string& core_ml_cache) {
    if (provider == kCuda) {
#if defined(__linux__)
        preload_cuda();
#endif
        options.AppendExecutionProvider_CUDA(OrtCUDAProviderOptions{});
    } else if (provider == kDirectMl) {
        options.AppendExecutionProvider("DML");
    } else if (provider == kCoreMl) {
        // On the Neural Engine. The GPU is slower for these models, costs over 200 MB, and the headset's games want it. The
        // newer model format is slower too
        std::unordered_map<std::string, std::string> all{{"ModelFormat", "NeuralNetwork"}, {"MLComputeUnits", "CPUAndNeuralEngine"}};
        if (!core_ml_cache.empty()) all["ModelCacheDirectory"] = core_ml_cache;
        options.AppendExecutionProvider("CoreML", all);
    } else if (provider != kCpu) {  // the CPU is always there
        append_plugin(options, provider);
    }
}

TensorType tensor_type(ONNXTensorElementDataType type) {
    if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) return TensorType::Float32;
    if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) return TensorType::Float16;
    return TensorType::Other;
}

// False for an empty shape: that also stands for an unknown one
bool is_static(const std::vector<int64_t>& shape) {
    return !shape.empty() && std::none_of(shape.begin(), shape.end(), [](int64_t size) { return size < 0; });
}

// Between float32 and IEEE half, by OpenCV's vector code
void convert(const void* from, int from_type, void* to, int to_type, size_t count) {
    const cv::Mat source(1, static_cast<int>(count), from_type, const_cast<void*>(from));
    cv::Mat target(1, static_cast<int>(count), to_type, to);
    source.convertTo(target, to_type);
}

ONNXTensorElementDataType element_type(TensorType type) {
    return type == TensorType::Float16 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 : ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
}

TensorInfo describe(const char* name, const Ort::TypeInfo& type) {
    const auto tensor = type.GetTensorTypeAndShapeInfo();
    return {name, tensor_type(tensor.GetElementType()), tensor.GetShape()};
}

void copy_output(const Ort::Value& value, Tensor& output) {
    const auto info = value.GetTensorTypeAndShapeInfo();
    const TensorType type = tensor_type(info.GetElementType());
    if (type == TensorType::Float32 && !output.data.empty() && value.GetTensorData<float>() == output.data.data()) return;
    output.shape = info.GetShape();
    output.data.resize(type == TensorType::Other ? 0 : info.GetElementCount());
    if (output.data.empty()) return;
    if (type == TensorType::Float16) {
        convert(value.GetTensorRawData(), CV_16F, output.data.data(), CV_32F, output.data.size());
    } else {
        const float* data = value.GetTensorData<float>();
        std::copy(data, data + output.data.size(), output.data.begin());
    }
}

}  // namespace

std::vector<std::string> plugin_providers() {
    std::vector<std::string> names;
    for (const PluginDevice& device : plugin_devices()) names.push_back(device.name);
    return names;
}

size_t element_count(const std::vector<int64_t>& shape) {
    return static_cast<size_t>(std::accumulate(shape.begin(), shape.end(), int64_t{1}, std::multiplies<>()));
}

// ---- One step

namespace {
// DirectML can crash when several sessions run at once, and a GPU does one after the other anyway
std::mutex& gpu_mutex() {
    static std::mutex mutex;
    return mutex;
}
}  // namespace

template <class Open>
OrtModel::OrtModel(const OnnxOptions& options, const Providers& providers, const std::string& core_ml_cache, Open&& open)
    : one_at_a_time_(providers.front() != kCpu && providers.front() != kCoreMl) {
    Ort::SessionOptions session_options;
    session_options.SetIntraOpNumThreads(options.intra_threads);
    session_options.SetInterOpNumThreads(options.inter_threads);
    // Helper threads spin between pictures, for more CPU time than the models take. This long is enough to have them ready
    // within a picture: stopped sooner, two threads per eye are no faster than one
    session_options.AddConfigEntry("session.intra_op.spin_duration_us", "500");
    session_options.SetExecutionMode(ORT_SEQUENTIAL);
    session_options.SetGraphOptimizationLevel(ORT_ENABLE_ALL);
    if (!options.mem_pattern || one_at_a_time_) session_options.DisableMemPattern();
    add_fast_operators(session_options);
    for (const std::string& provider : providers) append_provider(session_options, provider, core_ml_cache);
    session_ = open(session_options);

    Ort::AllocatorWithDefaultOptions allocator;
    for (size_t i = 0; i < session_.GetInputCount(); ++i) {
        inputs_.push_back(describe(session_.GetInputNameAllocated(i, allocator).get(), session_.GetInputTypeInfo(i)));
    }
    for (size_t i = 0; i < session_.GetOutputCount(); ++i) {
        outputs_.push_back(describe(session_.GetOutputNameAllocated(i, allocator).get(), session_.GetOutputTypeInfo(i)));
    }
    for (const TensorInfo& input : inputs_) input_names_.push_back(input.name.c_str());
    for (const TensorInfo& output : outputs_) output_names_.push_back(output.name.c_str());
}

OrtModel::OrtModel(const std::filesystem::path& file, const OnnxOptions& options, const Providers& providers)
    : OrtModel(options, providers, {}, [&](const Ort::SessionOptions& all) { return Ort::Session(ort_env(), file.c_str(), all); }) {}

OrtModel::OrtModel(const std::string& bytes, const OnnxOptions& options, const Providers& providers, const std::string& core_ml_cache)
    : OrtModel(options, providers, core_ml_cache,
               [&](const Ort::SessionOptions& all) { return Ort::Session(ort_env(), bytes.data(), bytes.size(), all); }) {}

std::map<std::string, std::string> OrtModel::metadata() const {
    std::map<std::string, std::string> found;
    Ort::AllocatorWithDefaultOptions allocator;
    const Ort::ModelMetadata metadata = session_.GetModelMetadata();
    for (const Ort::AllocatedStringPtr& key : metadata.GetCustomMetadataMapKeysAllocated(allocator)) {
        found[key.get()] = metadata.LookupCustomMetadataMapAllocated(key.get(), allocator).get();
    }
    return found;
}

void OrtModel::run(const std::vector<const OrtValue*>& inputs, std::vector<Ort::Value>& outputs) {
    static_assert(sizeof(Ort::Value) == sizeof(OrtValue*));  // as in the C++ header's own Run
    std::unique_lock<std::mutex> lock;
    if (one_at_a_time_) lock = std::unique_lock(gpu_mutex());
    Ort::ThrowOnError(Ort::GetApi().Run(session_, nullptr, input_names_.data(), inputs.data(), inputs.size(), output_names_.data(),
                                        output_names_.size(), reinterpret_cast<OrtValue**>(outputs.data())));
}

#if defined(__APPLE__)
namespace {

class DirectModel final : public ModelStep {
public:
    DirectModel(CoreMlCache where, const CoreMlProof& proof)
        : inputs_(proof.inputs), outputs_(proof.outputs), session_(where.compiled(), inputs_, outputs_) {
        cache = std::move(where);
    }
    const std::vector<TensorInfo>& inputs() const override { return inputs_; }
    const std::vector<TensorInfo>& outputs() const override { return outputs_; }
    void run(const std::vector<const OrtValue*>& inputs, std::vector<Ort::Value>& outputs) override {
        std::vector<const float*> from;
        std::vector<float*> to;
        for (size_t i = 0; i < inputs.size(); ++i) {
            const Ort::ConstValue input{inputs[i]};
            if (input.GetTensorTypeAndShapeInfo().GetShape() != inputs_[i].shape) throw std::runtime_error("The model takes another size");
            from.push_back(input.GetTensorData<float>());
        }
        Ort::AllocatorWithDefaultOptions allocator;
        for (size_t i = 0; i < outputs.size(); ++i) {
            const std::vector<int64_t>& shape = outputs_[i].shape;
            if (!outputs[i]) outputs[i] = Ort::Value::CreateTensor<float>(allocator, shape.data(), shape.size());
            to.push_back(outputs[i].GetTensorMutableData<float>());
        }
        session_.run(from, to);
    }

private:
    const std::vector<TensorInfo> inputs_, outputs_;
    const CoreMlSession session_;
};

}  // namespace

std::unique_ptr<ModelStep> open_direct_model(CoreMlCache cache, const CoreMlProof& proof) {
    return std::make_unique<DirectModel>(std::move(cache), proof);
}
#else
std::unique_ptr<ModelStep> open_direct_model(CoreMlCache, const CoreMlProof&) { throw std::runtime_error("no Core ML here"); }
#endif

// ---- All steps

void RunBuffers::run(const ModelSteps& steps, const std::vector<TensorInfo>& input_infos, std::span<const TensorView> inputs,
                     const std::vector<TensorInfo>& output_infos, std::vector<Tensor>& outputs) {
    if (inputs.size() != input_infos.size()) throw std::runtime_error("The model takes another number of inputs");
    known_.clear();
    half_count_ = 0;
    for (size_t i = 0; i < inputs.size(); ++i) {
        const TensorView& input = inputs[i];
        if (input.type == TensorType::Other) throw std::runtime_error("The model takes another input type");
        const size_t bytes = element_count(input.shape) * (input.type == TensorType::Float16 ? sizeof(uint16_t) : sizeof(float));
        known_.push_back({&input_infos[i].name, Ort::Value::CreateTensor(memory_, const_cast<void*>(input.data), bytes, input.shape.data(),
                                                                      input.shape.size(), element_type(input.type))});
    }
    outputs.resize(output_infos.size());
    for (const auto& step : steps) {
        const bool last = step == steps.back();
        inputs_.clear();
        for (const TensorInfo& wanted : step->inputs()) inputs_.push_back(as_type(value(wanted.name), wanted.type));
        // Float32 outputs of a known size are written straight into the caller's memory
        values_.clear();
        for (const TensorInfo& info : step->outputs()) {
            const auto found = std::find_if(output_infos.begin(), output_infos.end(),
                                            [&](const TensorInfo& out) { return out.name == info.name; });
            if (last && found != output_infos.end() && info.type == TensorType::Float32 && is_static(info.shape)) {
                Tensor& output = outputs[static_cast<size_t>(found - output_infos.begin())];
                output.shape = info.shape;
                output.data.resize(element_count(info.shape));
                values_.push_back(Ort::Value::CreateTensor<float>(memory_, output.data.data(), output.data.size(), info.shape.data(),
                                                                  info.shape.size()));
            } else {
                values_.emplace_back(nullptr);
            }
        }
        step->run(inputs_, values_);
        for (size_t i = 0; i < values_.size(); ++i) known_.push_back({&step->outputs()[i].name, std::move(values_[i])});
    }
    for (size_t i = 0; i < output_infos.size(); ++i) copy_output(value(output_infos[i].name), outputs[i]);
    known_.clear();
}

const Ort::Value& RunBuffers::value(const std::string& name) const {
    const auto found = std::find_if(known_.rbegin(), known_.rend(), [&](const Known& known) { return *known.name == name; });
    if (found == known_.rend()) throw std::runtime_error("The model has no " + name);
    return found->value;
}

const OrtValue* RunBuffers::as_type(const Ort::Value& given, TensorType wanted) {
    const auto info = given.GetTensorTypeAndShapeInfo();
    const TensorType type = tensor_type(info.GetElementType());
    if (type == wanted) return given;
    if (type == TensorType::Other || wanted == TensorType::Other) throw std::runtime_error("The model takes another input type");
    const bool to_half = wanted == TensorType::Float16;
    const size_t count = info.GetElementCount();
    if (converted_.size() <= half_count_) converted_.emplace_back();
    std::vector<char>& bytes = converted_[half_count_];
    bytes.resize(count * (to_half ? sizeof(uint16_t) : sizeof(float)));
    convert(given.GetTensorRawData(), to_half ? CV_32F : CV_16F, bytes.data(), to_half ? CV_16F : CV_32F, count);
    const std::vector<int64_t> shape = info.GetShape();
    if (converted_values_.size() <= half_count_) converted_values_.emplace_back(nullptr);
    Ort::Value& made = converted_values_[half_count_++];
    made = Ort::Value::CreateTensor(memory_, bytes.data(), bytes.size(), shape.data(), shape.size(), element_type(wanted));
    return made;
}

}  // namespace etvr
