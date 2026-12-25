#include "trackers/onnx_runtime.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <numeric>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

#include <fmt/ranges.h>
#include <opencv2/core.hpp>

#if defined(__linux__)
#include <dlfcn.h>
#endif
#if defined(__MINGW32__) && !defined(_stdcall)
#define _stdcall __stdcall  // ONNX Runtime's header uses MSVC's spelling
#endif
#include <onnxruntime_cxx_api.h>

#include "core/clock.hpp"
#include "core/paths.hpp"
#include "platform/os.hpp"
#include "trackers/core_ml_model.hpp"
#include "trackers/fast_operators.hpp"
#include "trackers/onnx_model.hpp"

namespace etvr {
namespace {

const log::Logger runtime_logger("onnx_runtime");

constexpr const char* kCpu = "CPUExecutionProvider";
constexpr const char* kDirectMl = "DmlExecutionProvider";
constexpr const char* kCoreMl = "CoreMLExecutionProvider";
constexpr std::array<const char*, 5> kGpuProviderOrder = {"CUDAExecutionProvider", "OpenVINOExecutionProvider", "ROCMExecutionProvider",
                                                          kDirectMl, kCoreMl};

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

// core_ml_cache: a folder for what Core ML makes of the model; empty: made again every time
void append_provider(Ort::SessionOptions& options, const std::string& provider, const std::string& core_ml_cache) {
    if (provider == "CUDAExecutionProvider") {
#if defined(__linux__)
        preload_cuda();
#endif
        options.AppendExecutionProvider_CUDA(OrtCUDAProviderOptions{});
    } else if (provider == "OpenVINOExecutionProvider") {
        options.AppendExecutionProvider_OpenVINO_V2();
    } else if (provider == "ROCMExecutionProvider") {
        options.AppendExecutionProvider_ROCM(OrtROCMProviderOptions{});
    } else if (provider == kDirectMl) {
        options.AppendExecutionProvider("DML");
    } else if (provider == kCoreMl) {
        // On the Neural Engine. The GPU is slower for these models, costs over 200 MB, and the headset's games want it. The
        // newer model format is slower too
        std::unordered_map<std::string, std::string> all{{"ModelFormat", "NeuralNetwork"}, {"MLComputeUnits", "CPUAndNeuralEngine"}};
        if (!core_ml_cache.empty()) all["ModelCacheDirectory"] = core_ml_cache;
        options.AppendExecutionProvider("CoreML", all);
    } else if (provider != kCpu) {  // the CPU is always there
        throw std::runtime_error("Unknown execution provider " + provider);
    }
}

TensorType tensor_type(ONNXTensorElementDataType type) {
    if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) return TensorType::Float32;
    if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) return TensorType::Float16;
    return TensorType::Other;
}

size_t element_count(const std::vector<int64_t>& shape) {
    return static_cast<size_t>(std::accumulate(shape.begin(), shape.end(), int64_t{1}, std::multiplies<>()));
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

// Runs f, and turns ONNX Runtime's errors into those the callers know
template <class F>
auto with_errors(F&& f) {
    try {
        return f();
    } catch (const Ort::Exception& e) {
        throw std::runtime_error(e.what());
    }
}

TensorInfo describe(const char* name, const Ort::TypeInfo& type) {
    const auto tensor = type.GetTensorTypeAndShapeInfo();
    return {name, tensor_type(tensor.GetElementType()), tensor.GetShape()};
}

// One model in ONNX Runtime. On the CPU and Core ML any number of threads may run it at once
class OrtModel {
public:
    using Providers = std::vector<std::string>;

    OrtModel(const std::filesystem::path& file, const OnnxOptions& options, const Providers& providers)
        : OrtModel(options, providers, [&](const Ort::SessionOptions& all) { return Ort::Session(ort_env(), file.c_str(), all); }) {}
    // bytes: the content of a file, not needed afterwards
    OrtModel(const std::string& bytes, const OnnxOptions& options, const Providers& providers, const std::string& core_ml_cache = {})
        : OrtModel(options, providers, [&](const Ort::SessionOptions& all) { return Ort::Session(ort_env(), bytes.data(), bytes.size(), all); },
                   core_ml_cache) {}

    const std::vector<TensorInfo>& inputs() const { return inputs_; }
    const std::vector<TensorInfo>& outputs() const { return outputs_; }
    std::map<std::string, std::string> metadata() const {
        std::map<std::string, std::string> found;
        Ort::AllocatorWithDefaultOptions allocator;
        const Ort::ModelMetadata metadata = session_.GetModelMetadata();
        for (const Ort::AllocatedStringPtr& key : metadata.GetCustomMetadataMapKeysAllocated(allocator)) {
            found[key.get()] = metadata.LookupCustomMetadataMapAllocated(key.get(), allocator).get();
        }
        return found;
    }

    // One value per input and output. Outputs that are empty are made by ONNX Runtime
    void run(const std::vector<const OrtValue*>& inputs, std::vector<Ort::Value>& outputs) {
        static_assert(sizeof(Ort::Value) == sizeof(OrtValue*));  // as in the C++ header's own Run
        std::unique_lock<std::mutex> lock;
        if (directml_) lock = std::unique_lock(dml_inference_mutex());
        Ort::ThrowOnError(Ort::GetApi().Run(session_, nullptr, input_names_.data(), inputs.data(), inputs.size(), output_names_.data(),
                                            output_names_.size(), reinterpret_cast<OrtValue**>(outputs.data())));
    }

private:
    template <class Open>
    OrtModel(const OnnxOptions& options, const Providers& providers, Open&& open, const std::string& core_ml_cache = {})
        : directml_(std::find(providers.begin(), providers.end(), kDirectMl) != providers.end()) {
        Ort::SessionOptions session_options;
        session_options.SetIntraOpNumThreads(options.intra_threads);
        session_options.SetInterOpNumThreads(options.inter_threads);
        session_options.SetExecutionMode(ORT_SEQUENTIAL);
        session_options.SetGraphOptimizationLevel(ORT_ENABLE_ALL);
        if (!options.mem_pattern) session_options.DisableMemPattern();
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

    bool directml_;
    Ort::Session session_{nullptr};
    std::vector<TensorInfo> inputs_;
    std::vector<TensorInfo> outputs_;
    std::vector<const char*> input_names_;
    std::vector<const char*> output_names_;
};

// Models that run one after the other
using Steps = std::vector<std::unique_ptr<OrtModel>>;
using StepsPtr = std::shared_ptr<const Steps>;

// The memory one caller reuses between its runs
class RunBuffers {
public:
    // Fills outputs, one per info
    void run(const Steps& steps, const std::vector<TensorInfo>& input_infos, std::span<const TensorView> inputs,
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
            // Float32 outputs of a known size are written straight into the caller's memory, the others by ONNX Runtime first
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

private:
    struct Known {
        const std::string* name;
        Ort::Value value;
    };

    static ONNXTensorElementDataType element_type(TensorType type) {
        return type == TensorType::Float16 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 : ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
    }

    const Ort::Value& value(const std::string& name) const {
        const auto found = std::find_if(known_.rbegin(), known_.rend(), [&](const Known& known) { return *known.name == name; });
        if (found == known_.rend()) throw std::runtime_error("The model has no " + name);
        return found->value;
    }

    const OrtValue* as_type(const Ort::Value& given, TensorType wanted) {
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

    static void copy_output(const Ort::Value& value, Tensor& output) {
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

    Ort::MemoryInfo memory_ = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<Known> known_;  // the inputs, and what the steps gave
    std::vector<const OrtValue*> inputs_;
    std::vector<Ort::Value> values_;
    // Inputs in another number type. A deque, as the values point into it
    std::deque<std::vector<char>> converted_;
    std::deque<Ort::Value> converted_values_;
    size_t half_count_ = 0;
};

// Loads models for Core ML one after the other, so that nobody waits for it
class BackgroundLoader {
public:
    static BackgroundLoader& instance() {
        // Never destroyed: it may be in ONNX Runtime when the app ends
        static BackgroundLoader* loader = new BackgroundLoader;
        return *loader;
    }
    void add(std::function<void()> job) {
        {
            std::lock_guard lock(mutex_);
            jobs_.push_back(std::move(job));
        }
        added_.notify_one();
    }

private:
    BackgroundLoader() : thread_([this] { work(); }) {}
    void work() {
        log::set_thread_name("Core ML loader");
        while (true) {
            std::unique_lock lock(mutex_);
            added_.wait(lock, [this] { return !jobs_.empty(); });
            const std::function<void()> job = std::move(jobs_.front());
            jobs_.pop_front();
            lock.unlock();
            job();
        }
    }

    std::mutex mutex_;
    std::condition_variable added_;
    std::deque<std::function<void()>> jobs_;
    std::thread thread_;
};

// A model for any number of sessions, on the CPU or Core ML
class SharedModel {
public:
    struct Source {
        std::string name;
        std::function<Steps()> cpu;
        std::function<Steps()> core_ml;  // empty: not wanted
    };

    static std::shared_ptr<SharedModel> open(Source source, bool background) {
        auto model = std::make_shared<SharedModel>();
        model->source_ = std::move(source);
        model->steps_ = std::make_shared<const Steps>(with_errors(model->source_.cpu));
        const Steps& steps = *model->steps_;
        for (const TensorInfo& input : steps.front()->inputs()) model->inputs_.push_back(input);
        for (const TensorInfo& output : steps.back()->outputs()) model->outputs_.push_back(output);
        model->metadata_ = steps.front()->metadata();
        if (!model->source_.core_ml) return model;
        if (background) {
            BackgroundLoader::instance().add([waiting = std::weak_ptr(model)] {
                if (const auto wanted = waiting.lock()) wanted->load_core_ml();
            });
        } else {
            model->load_core_ml();
        }
        return model;
    }

    StepsPtr steps() const {
        std::lock_guard lock(mutex_);
        return steps_;
    }
    // Core ML can stop working, e.g. when the Mac wakes up. True: the CPU has the model now, or already had it
    bool fall_back(const StepsPtr& failed, const char* why) {
        std::lock_guard loading(load_mutex_);
        if (steps() != failed) return true;
        if (!on_core_ml_) return false;
        runtime_logger.warning("{} stopped working on Core ML ({}); running on the CPU.", source_.name, why);
        auto cpu = std::make_shared<const Steps>(with_errors(source_.cpu));
        on_core_ml_ = false;
        std::lock_guard lock(mutex_);
        steps_ = std::move(cpu);
        return true;
    }

    const std::vector<TensorInfo>& inputs() const { return inputs_; }
    const std::vector<TensorInfo>& outputs() const { return outputs_; }
    const std::map<std::string, std::string>& metadata() const { return metadata_; }

private:
    void load_core_ml() {
        std::lock_guard loading(load_mutex_);
        try {
            auto loaded = std::make_shared<const Steps>(with_errors(source_.core_ml));
            // The first runs are slow
            const double core_ml_ms = best_ms(*loaded), cpu_ms = best_ms(*steps());
            const bool faster = core_ml_ms < cpu_ms;
            runtime_logger.info("{} runs on {}: {:.1f} ms with Core ML, {:.1f} ms on the CPU", source_.name,
                                faster ? "Core ML" : "the CPU", core_ml_ms, cpu_ms);
            if (!faster) return;
            on_core_ml_ = true;
            {
                std::lock_guard lock(mutex_);
                steps_.swap(loaded);
            }
            while (loaded.use_count() > 1) sleep_s(0.001);  // the last run on the CPU
            loaded.reset();
            os::trim_heap();  // making a Core ML model takes a lot of memory for a moment
        } catch (const std::exception& e) {
            runtime_logger.warning("{} doesn't run on Core ML ({}); staying on the CPU.", source_.name, e.what());
        }
    }

    double best_ms(const Steps& steps) const {
        std::vector<std::vector<float>> numbers;
        std::vector<TensorView> views;
        for (const TensorInfo& input : inputs_) {
            std::vector<int64_t> shape = input.shape;
            for (int64_t& size : shape) size = std::max<int64_t>(size, 1);
            numbers.emplace_back(element_count(shape), 0.5f);
            views.push_back({TensorType::Float32, numbers.back().data(), std::move(shape)});
        }
        RunBuffers buffers;
        std::vector<Tensor> outputs;
        double best = 1e9;
        for (int i = 0; i < kTimedRuns; ++i) {
            const double start = now_s();
            with_errors([&] { buffers.run(steps, inputs_, views, outputs_, outputs); });
            best = std::min(best, (now_s() - start) * 1000);
        }
        return best;
    }

    static constexpr int kTimedRuns = 6;

    Source source_;
    std::vector<TensorInfo> inputs_, outputs_;
    std::map<std::string, std::string> metadata_;
    std::mutex load_mutex_;  // on_core_ml_; taken before mutex_
    bool on_core_ml_ = false;
    mutable std::mutex mutex_;  // steps_
    StepsPtr steps_;
};

class OrtSession final : public OnnxSession {
public:
    OrtSession(std::shared_ptr<SharedModel> model, std::vector<std::string> providers)
        : model_(std::move(model)), providers_(std::move(providers)) {}

    const std::vector<TensorInfo>& inputs() const override { return model_->inputs(); }
    const std::vector<TensorInfo>& outputs() const override { return model_->outputs(); }
    const std::map<std::string, std::string>& metadata() const override { return model_->metadata(); }
    const std::vector<std::string>& providers() const override { return providers_; }

    void run(const TensorView& input, std::vector<Tensor>& outputs) override { run_all({&input, 1}, outputs); }
    void run_all(std::span<const TensorView> all, std::vector<Tensor>& outputs) override {
        const StepsPtr steps = model_->steps();
        try {
            with_errors([&] { buffers_.run(*steps, inputs(), all, this->outputs(), outputs); });
        } catch (const std::runtime_error& e) {
            if (!model_->fall_back(steps, e.what())) throw;
            with_errors([&] { buffers_.run(*model_->steps(), inputs(), all, this->outputs(), outputs); });
        }
    }

private:
    const std::shared_ptr<SharedModel> model_;
    const std::vector<std::string> providers_;
    RunBuffers buffers_;
};

// The sessions of one model share it, e.g. those of both eyes. Only where ONNX Runtime may run it for both at once
std::shared_ptr<SharedModel> shared_model(const std::string& key, const std::function<std::shared_ptr<SharedModel>()>& open) {
    static std::mutex mutex;  // also held while a model loads, so the other eye does not load it too
    static std::map<std::string, std::weak_ptr<SharedModel>> models;
    std::lock_guard lock(mutex);
    std::weak_ptr<SharedModel>& known = models[key];
    std::shared_ptr<SharedModel> model = known.lock();
    if (!model) known = model = open();
    return model;
}

std::string model_key(const std::string& name, const OnnxOptions& options, const std::vector<std::string>& providers) {
    return fmt::format("{}|{}|{}|{}|{}|{}|{}", name, options.intra_threads, options.inter_threads, options.mem_pattern, options.background,
                       options.exact_from, providers.front());
}

std::unique_ptr<OrtModel> open_on_cpu(onnx::Model model, const OnnxOptions& options) {
    prepare_for_cpu(model);
    return std::make_unique<OrtModel>(model.file(), options, OrtModel::Providers{kCpu});
}

std::unique_ptr<OrtModel> open_on_cpu(const std::filesystem::path& file, const OnnxOptions& options) {
    try {
        return open_on_cpu(onnx::Model::read(file), options);
    } catch (const std::exception& e) {
        runtime_logger.debug("{} runs as it is: {}", paths::to_utf8(file.filename()), e.what());
        return std::make_unique<OrtModel>(file, options, OrtModel::Providers{kCpu});
    }
}

std::atomic<bool> copies_left{false};  // see leaves_model_copies()

constexpr int kCacheDays = 30;
constexpr const char* kCacheReady = "ready";

// The folder for one model in the user's caches, emptied when the last try did not get to its end. Deletes those of models
// that were not used for a while, e.g. of an older version
std::filesystem::path core_ml_cache(const std::string& model_file) {
    namespace fs = std::filesystem;
    const fs::path home = paths::home_dir();
    if (home.empty()) throw std::runtime_error("no home folder");
    const fs::path all = home / "Library" / "Caches" / "EyeTrackVR" / "Core ML";
    const fs::path folder = all / fmt::format("{:016x}-{}", std::hash<std::string>()(model_file), Ort::GetVersionString());
    fs::create_directories(all);
    const auto now = fs::file_time_type::clock::now();
    for (const fs::directory_entry& entry : fs::directory_iterator(all)) {
        if (now - entry.last_write_time() > std::chrono::hours(24 * kCacheDays)) fs::remove_all(entry.path());
    }
    if (!fs::exists(folder / kCacheReady)) fs::remove_all(folder);
    fs::create_directories(folder);
    fs::last_write_time(folder, now);
    return folder;
}

// Core ML compiles a model when it is loaded, which takes half a second and leaves 40 MB in use. So that is kept for the next
// start
std::unique_ptr<OrtModel> open_on_core_ml(onnx::Model model, const OnnxOptions& options) {
    prepare_for_core_ml(model, options.exact_from);
    const std::string file = model.file();
    const OrtModel::Providers providers{kCoreMl, kCpu};
    std::filesystem::path cache;
    try {
        cache = core_ml_cache(file);
        auto made = std::make_unique<OrtModel>(file, options, providers, paths::to_utf8(cache));
        if (std::filesystem::is_empty(cache)) {
            copies_left = true;  // ONNX Runtime did not use it
        } else {
            paths::atomic_write(cache / kCacheReady, "");
        }
        return made;
    } catch (const std::exception& e) {
        runtime_logger.debug("No cached Core ML model: {}", e.what());
        std::error_code error;
        if (!cache.empty()) std::filesystem::remove_all(cache, error);
    }
    copies_left = true;
    return std::make_unique<OrtModel>(file, options, providers);
}

Steps one_step(std::unique_ptr<OrtModel> model) {
    Steps steps;
    steps.push_back(std::move(model));
    return steps;
}

std::unique_ptr<OnnxSession> open_file(const std::filesystem::path& file, const OnnxOptions& options,
                                       const std::vector<std::string>& providers) {
    SharedModel::Source source;
    source.name = paths::to_utf8(file.stem());
    if (!runs_parts(providers)) {
        source.cpu = [=] { return one_step(std::make_unique<OrtModel>(file, options, providers)); };
        return std::make_unique<OrtSession>(SharedModel::open(std::move(source), false), providers);
    }
    source.cpu = [=] { return one_step(open_on_cpu(file, options)); };
    if (providers.front() == kCoreMl) {
        source.core_ml = [=] { return one_step(open_on_core_ml(onnx::Model::read(file), options)); };
    }
    return std::make_unique<OrtSession>(shared_model(model_key(paths::to_utf8(file), options, providers),
                                                     [&] { return SharedModel::open(std::move(source), options.background); }),
                                        providers);
}

const OnnxBackend& ort_backend() {
    static const OnnxBackend backend = {[] { return Ort::GetAvailableProviders(); }, open_file};
    return backend;
}

}  // namespace

std::mutex& dml_inference_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::vector<std::string> gpu_providers(const std::vector<std::string>& available) {
    std::vector<std::string> found;
    for (const char* provider : kGpuProviderOrder) {
        if (std::find(available.begin(), available.end(), provider) != available.end()) found.emplace_back(provider);
    }
    return found;
}

std::vector<std::string> wanted_providers(bool use_gpu) {
    std::vector<std::string> wanted;
    if (use_gpu) wanted = gpu_providers(Ort::GetAvailableProviders());
    wanted.emplace_back(kCpu);
    return wanted;
}

bool runs_parts(const std::vector<std::string>& providers) { return providers.front() == kCpu || providers.front() == kCoreMl; }

void OnnxSession::run_all(std::span<const TensorView> all, std::vector<Tensor>& outputs) {
    if (all.size() != 1) throw std::runtime_error("The model takes one input");
    run(all[0], outputs);
}

std::unique_ptr<OnnxSession> open_onnx_parts(const OnnxParts& parts, const OnnxOptions& options, const std::vector<std::string>& providers) {
    const bool core_ml = providers.front() == kCoreMl && parts.core_ml_steps;
    const auto open = [options](const std::function<std::vector<OnnxStep>()>& make, bool accelerated) {
        return [=] {
            Steps steps;
            for (OnnxStep& step : make()) {
                onnx::Model model(std::move(step.file));
                steps.push_back(accelerated && !step.on_cpu ? open_on_core_ml(std::move(model), options) : open_on_cpu(std::move(model), options));
            }
            return steps;
        };
    };
    SharedModel::Source source{parts.name, open(parts.steps, false), {}};
    if (core_ml) source.core_ml = open(parts.core_ml_steps, true);
    const OrtModel::Providers used = core_ml ? providers : OrtModel::Providers{kCpu};
    return std::make_unique<OrtSession>(
        shared_model(model_key(parts.name, options, used), [&] { return SharedModel::open(std::move(source), options.background); }), used);
}

std::unique_ptr<OnnxSession> create_inference_session_with(const OnnxBackend& backend, const std::filesystem::path& model,
                                                           const OnnxOptions& options, bool use_gpu, std::string_view component,
                                                           const log::Logger& logger) {
    std::vector<std::string> requested;
    if (use_gpu) requested = gpu_providers(backend.available_providers());
    requested.emplace_back(kCpu);

    std::unique_ptr<OnnxSession> session;
    try {
        session = backend.open(model, options, requested);
    } catch (const std::exception& e) {
        if (requested.size() == 1) throw;
        logger.warning("{} GPU ONNX session unavailable ({}); falling back to CPU.", component, e.what());
        session = backend.open(model, options, {kCpu});
    }
    logger.info("{} ONNX providers: ['{}']", component, fmt::join(session->providers(), "', '"));
    return session;
}

std::unique_ptr<OnnxSession> create_inference_session(const std::filesystem::path& model, const OnnxOptions& options, bool use_gpu,
                                                      std::string_view component, const log::Logger& logger) {
    return create_inference_session_with(ort_backend(), model, options, use_gpu, component, logger);
}

bool leaves_model_copies() { return copies_left; }

}  // namespace etvr
