#include "trackers/onnx_runtime.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

#include <fmt/ranges.h>

#include "core/clock.hpp"
#include "core/paths.hpp"
#include "platform/os.hpp"
#include "trackers/core_ml_model.hpp"
#include "trackers/fast_operators.hpp"
#include "trackers/onnx_model.hpp"
#include "trackers/onnx_step.hpp"
#include "trackers/tracking_device.hpp"

namespace etvr {
namespace {

const log::Logger runtime_logger("onnx_runtime");

constexpr std::array<const char*, 3> kGpuProviderOrder = {kCuda, kDirectMl, kCoreMl};

// For the log
std::string readable(const std::string& provider) {
    if (provider == kCuda) return "CUDA";
    if (provider == kDirectMl) return "DirectML";
    if (provider == kCoreMl) return "Core ML";
    const size_t slash = provider.find('/');
    const std::string device = slash == std::string::npos ? "" : provider.substr(slash + 1);
    return provider.starts_with(kWebGpu) ? "WebGPU" : "OpenVINO (" + device + ")";
}

// Loads models for the accelerators one after the other, so that nobody waits for it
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
        log::set_thread_name("Model loader");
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

// A model for any number of sessions: on the CPU at first, then on the accelerator that runs it fastest, if any does
class SharedModel : public std::enable_shared_from_this<SharedModel> {
public:
    struct Source {
        std::string name;
        std::function<ModelSteps(std::map<std::string, std::string>& metadata)> cpu;
        std::function<ModelSteps(const std::string& provider)> accelerated;
        std::vector<std::string> accelerators;  // to try
        bool always = false;                    // use one also when the CPU is faster
        // Core ML from the cache and without ONNX Runtime. No steps unless there is a proof for all
        std::function<ModelSteps(CoreMlProof&)> direct;
    };

    static std::shared_ptr<SharedModel> open(Source source, bool background) {
        auto model = std::make_shared<SharedModel>();
        model->source_ = std::move(source);
        CoreMlProof proof;
        if (ModelStepsPtr direct = model->load_direct(proof)) {
            model->steps_ = std::move(direct);
            model->accelerator_ = kCoreMl;
            model->direct_ = true;
            model->inputs_ = std::move(proof.model_inputs);
            model->outputs_ = std::move(proof.model_outputs);
            model->metadata_ = std::move(proof.metadata);
            runtime_logger.info("{} runs on Core ML", model->source_.name);
            os::trim_heap();
            return model;
        }
        model->steps_ = std::make_shared<const ModelSteps>(with_errors([&] { return model->source_.cpu(model->metadata_); }));
        model->inputs_ = model->steps_->front()->inputs();
        model->outputs_ = model->steps_->back()->outputs();
        if (model->source_.accelerators.empty()) return model;
        if (background) model->accelerate_later();
        else model->accelerate();
        return model;
    }

    ModelStepsPtr steps() const {
        std::lock_guard lock(mutex_);
        return steps_;
    }
    bool on_accelerator(const ModelStepsPtr& steps) const {
        std::lock_guard lock(mutex_);
        return steps_ == steps && !accelerator_.empty();
    }
    // An accelerator can stop working, e.g. when the computer wakes up. True: the CPU has the model now, or already had it
    bool fall_back(const ModelStepsPtr& failed, const char* why) {
        {
            // Not behind load_mutex_: a model that fails on the CPU must not wait until the accelerators are timed
            std::lock_guard lock(mutex_);
            if (steps_ != failed) return true;
            if (accelerator_.empty()) return false;
        }
        std::lock_guard loading(load_mutex_);
        if (steps() != failed) return true;  // another session was first
        runtime_logger.warning("{} stopped working on {} ({}); running on the CPU.", source_.name, readable(accelerator_), why);
        std::map<std::string, std::string> metadata;  // known already
        auto cpu = std::make_shared<const ModelSteps>(with_errors([&] { return source_.cpu(metadata); }));
        {
            std::lock_guard lock(mutex_);
            accelerator_.clear();
            steps_ = std::move(cpu);
        }
        if (direct_) {
            direct_ = false;
            remove_caches(*failed);
            accelerate_later();  // ONNX Runtime may still do it
        }
        return true;
    }

    const std::vector<TensorInfo>& inputs() const { return inputs_; }
    const std::vector<TensorInfo>& outputs() const { return outputs_; }
    const std::map<std::string, std::string>& metadata() const { return metadata_; }

private:
    static void remove_caches(const ModelSteps& steps) {
        for (const auto& step : steps) {
            if (step->cache) step->cache->remove();
        }
    }

    // The model without ONNX Runtime around it. Null without a proof, or when it does not answer as it did then
    ModelStepsPtr load_direct(CoreMlProof& proof) const {
        if (!source_.direct) return nullptr;
        try {
            auto steps = std::make_shared<const ModelSteps>(with_errors([&] { return source_.direct(proof); }));
            if (steps->empty()) return nullptr;
            if (try_out(*steps, proof.model_inputs, proof.model_outputs, 1).answer == proof.answer) return steps;
            remove_caches(*steps);
            throw std::runtime_error("it answers differently now");
        } catch (const std::exception& e) {
            runtime_logger.debug("{} needs ONNX Runtime: {}", source_.name, e.what());
            return nullptr;
        }
    }

    // For load_direct()
    void prove(const ModelSteps& steps, uint64_t answer) const {
        // Any other batch than one picture stays with ONNX Runtime
        const auto for_one = [](std::vector<TensorInfo> infos) {
            for (TensorInfo& info : infos) {
                if (info.type != TensorType::Float32 || info.shape.empty()) throw std::runtime_error("other numbers than float32");
                for (int64_t& size : info.shape) size = std::max<int64_t>(size, 1);
            }
            return infos;
        };
        try {
            for (const auto& step : steps) {
                if (!step->cache) continue;
                step->cache->prove({for_one(step->inputs()), for_one(step->outputs()), inputs_, outputs_, metadata_, answer});
            }
        } catch (const std::exception& e) {
            runtime_logger.debug("{} stays without a proof: {}", source_.name, e.what());
        }
    }

    void accelerate_later() {
        BackgroundLoader::instance().add([waiting = weak_from_this()] {
            if (const auto wanted = waiting.lock()) wanted->accelerate();
        });
    }

    void accelerate() {
        std::unique_lock loading(load_mutex_);
        ModelStepsPtr best;
        std::string found;
        double best_ms = 0;
        for (const std::string& provider : source_.accelerators) {
            try {
                // A GPU slows down between pictures, so it has to show its speed at their pace. The first runs are slow
                const double pause_s = provider == kCoreMl ? 0 : kPauseS;
                const int runs = provider == kCoreMl ? kTimedRuns : kPacedRuns;
                auto loaded = std::make_shared<const ModelSteps>(with_errors([&] { return source_.accelerated(provider); }));
                const Trial trial = try_out(*loaded, inputs_, outputs_, runs, pause_s);
                const Trial cpu = try_out(*steps(), inputs_, outputs_, runs, pause_s);
                const double cpu_ms = cpu.ms;
                if (!alike(trial.outputs, cpu.outputs)) throw std::runtime_error("it answers differently than the CPU");
                const bool faster = best ? trial.ms < best_ms : source_.always || trial.ms < cpu_ms;
                runtime_logger.info("{} runs on {}: {:.1f} ms with {}, {:.1f} ms on the CPU", source_.name,
                                    faster ? readable(provider) : best ? readable(found) : "the CPU", trial.ms, readable(provider), cpu_ms);
                if (!faster) continue;
                if (provider == kCoreMl) prove(*loaded, trial.answer);
                best = std::move(loaded);
                best_ms = trial.ms;
                found = provider;
            } catch (const std::exception& e) {
                runtime_logger.warning("{} doesn't run on {}: {}", source_.name, readable(provider), e.what());
            }
        }
        if (!best) return;
        {
            std::lock_guard lock(mutex_);
            accelerator_ = found;
            steps_.swap(best);
        }
        loading.unlock();
        while (best.use_count() > 1) sleep_s(0.001);  // the last run on the CPU
        best.reset();
        os::trim_heap();  // making such a model takes a lot of memory for a moment
    }

    struct Trial {
        double ms = 1e9;  // of the best run; with pauses the median of the later half
        std::vector<Tensor> outputs;
        uint64_t answer = 14695981039346656037u;  // FNV-1a of all outputs: the same model gives the same bits
    };
    // Accelerators round, and a few drivers calculate nonsense
    static bool alike(const std::vector<Tensor>& given, const std::vector<Tensor>& expected) {
        for (size_t i = 0; i < expected.size(); ++i) {
            if (given[i].data.size() != expected[i].data.size()) return false;
            double error = 0, size = 0;
            for (size_t k = 0; k < expected[i].data.size(); ++k) {
                error += std::pow(given[i].data[k] - expected[i].data[k], 2);
                size += std::pow(expected[i].data[k], 2);
            }
            const double count = static_cast<double>(std::max<size_t>(expected[i].data.size(), 1));
            if (!(std::sqrt(error / count) <= 0.1 * std::sqrt(size / count) + 0.02)) return false;  // also for NaN
        }
        return true;
    }
    // With a grey picture
    static Trial try_out(const ModelSteps& steps, const std::vector<TensorInfo>& inputs, const std::vector<TensorInfo>& output_infos,
                         int runs, double pause_s = 0) {
        std::vector<std::vector<float>> numbers;
        std::vector<TensorView> views;
        for (const TensorInfo& input : inputs) {
            std::vector<int64_t> shape = input.shape;
            for (int64_t& size : shape) size = std::max<int64_t>(size, 1);
            numbers.emplace_back(element_count(shape), 0.5f);
            views.push_back({TensorType::Float32, numbers.back().data(), std::move(shape)});
        }
        RunBuffers buffers;
        Trial trial;
        std::vector<double> times;
        for (int i = 0; i < runs; ++i) {
            const double start = now_s();
            with_errors([&] { buffers.run(steps, inputs, views, output_infos, trial.outputs); });
            times.push_back((now_s() - start) * 1000);
            sleep_s(pause_s);
        }
        const auto from = times.begin() + (pause_s > 0 ? runs / 2 : 0);
        std::sort(from, times.end());
        trial.ms = pause_s > 0 ? from[(times.end() - from) / 2] : *from;
        for (const Tensor& output : trial.outputs) {
            for (const float value : output.data) trial.answer = (trial.answer ^ std::bit_cast<uint32_t>(value)) * 1099511628211u;
        }
        return trial;
    }

    static constexpr int kTimedRuns = 6, kPacedRuns = 40;
    static constexpr double kPauseS = 0.006;

    Source source_;
    std::vector<TensorInfo> inputs_, outputs_;
    std::map<std::string, std::string> metadata_;
    std::mutex load_mutex_;  // direct_, and who may change steps_; taken before mutex_
    bool direct_ = false;
    mutable std::mutex mutex_;  // the two below
    ModelStepsPtr steps_;
    std::string accelerator_;  // of steps_; empty: the CPU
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
        const ModelStepsPtr steps = model_->steps();
        try {
            with_errors([&] { buffers_.run(*steps, inputs(), all, this->outputs(), outputs); });
            // A GPU that lost its memory may go on without an error
            for (const Tensor& output : outputs) {
                if (!std::all_of(output.data.begin(), output.data.end(), [](float value) { return std::isfinite(value); }) &&
                    model_->on_accelerator(steps))
                    throw std::runtime_error("it gives no numbers");
            }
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

// The sessions of one model share it, e.g. those of both eyes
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
    return fmt::format("{}|{}|{}|{}|{}|{}", name, options.intra_threads, options.inter_threads, options.mem_pattern, options.background,
                       fmt::join(providers, ","));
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

// Core ML compiles a model when it is loaded, which takes half a second and leaves 40 MB in use. So that is kept for the next
// start
std::unique_ptr<ModelStep> open_on_core_ml(onnx::Model model, const OnnxOptions& options) {
    prepare_for_core_ml(model);
    const std::string file = model.file();
    const OrtModel::Providers providers{kCoreMl, kCpu};
    std::optional<CoreMlCache> cache;
    try {
        cache.emplace(file, Ort::GetVersionString());
        auto made = std::make_unique<OrtModel>(file, options, providers, paths::to_utf8(cache->folder()));
        if (std::filesystem::is_empty(cache->folder())) {
            copies_left = true;  // ONNX Runtime did not use it
        } else {
            cache->set_ready();
            made->cache = std::move(cache);
        }
        return made;
    } catch (const std::exception& e) {
        runtime_logger.debug("No cached Core ML model: {}", e.what());
        if (cache) cache->remove();
    }
    copies_left = true;
    return std::make_unique<OrtModel>(file, options, providers);
}

// Null without a proof. The proof is the same for every part of a model but for the part's own inputs and outputs
std::unique_ptr<ModelStep> open_direct_on_core_ml(onnx::Model model, CoreMlProof& proof) {
    prepare_for_core_ml(model);
    CoreMlCache cache(model.file(), Ort::GetVersionString());
    std::optional<CoreMlProof> found = cache.proof();
    if (!found) return nullptr;
    proof = std::move(*found);
    try {
        return open_direct_model(cache, proof);
    } catch (const std::exception&) {
        cache.remove();
        throw;
    }
}

// None for null
ModelSteps one_step(std::unique_ptr<ModelStep> model) {
    ModelSteps steps;
    if (model) steps.push_back(std::move(model));
    return steps;
}

std::unique_ptr<ModelStep> open_accelerated(onnx::Model model, const OnnxOptions& options, const std::string& provider) {
    if (provider == kCoreMl) return open_on_core_ml(std::move(model), options);
    return std::make_unique<OrtModel>(model.file(), options, OrtModel::Providers{provider, kCpu});
}

// The user chose the device: not when its library fails and others take its place
bool always(const std::vector<std::string>& providers) {
    const TrackingDevice device = tracking_device();
    return device == TrackingDevice::Gpu || (device == TrackingDevice::OpenVino && providers.front().starts_with(kOpenVino));
}

std::vector<std::string> accelerators_of(std::vector<std::string> providers) {
    std::erase(providers, kCpu);
    return providers;
}

std::unique_ptr<OnnxSession> open_file(const std::filesystem::path& file, const OnnxOptions& options,
                                       const std::vector<std::string>& providers) {
    SharedModel::Source source;
    source.name = paths::to_utf8(file.stem());
    source.cpu = [=](auto& metadata) {
        auto model = open_on_cpu(file, options);
        metadata = model->metadata();
        return one_step(std::move(model));
    };
    source.accelerated = [=](const std::string& provider) { return one_step(open_accelerated(onnx::Model::read(file), options, provider)); };
    source.accelerators = accelerators_of(providers);
    source.always = always(providers);
    if (providers.front() == kCoreMl)
        source.direct = [=](CoreMlProof& proof) { return one_step(open_direct_on_core_ml(onnx::Model::read(file), proof)); };
    return std::make_unique<OrtSession>(shared_model(model_key(paths::to_utf8(file), options, providers),
                                                     [&] { return SharedModel::open(std::move(source), options.background); }),
                                        providers);
}

std::vector<std::string> available_providers() {
    std::vector<std::string> all = plugin_providers();
    if (tracking_device() != TrackingDevice::Automatic && !all.empty()) return all;
    for (std::string& provider : Ort::GetAvailableProviders()) all.push_back(std::move(provider));
    return all;
}

const OnnxBackend& ort_backend() {
    static const OnnxBackend backend = {available_providers, open_file};
    return backend;
}

}  // namespace

std::vector<std::string> gpu_providers(const std::vector<std::string>& available) {
    std::vector<std::string> found;
    // Plugins are only there when they are wanted
    std::copy_if(available.begin(), available.end(), std::back_inserter(found),
                 [](const std::string& provider) { return provider.find('/') != std::string::npos; });
    for (const char* provider : kGpuProviderOrder) {
        if (std::find(available.begin(), available.end(), provider) != available.end()) found.emplace_back(provider);
    }
    return found;
}

std::vector<std::string> wanted_providers(bool use_gpu) {
    std::vector<std::string> wanted;
    if (use_gpu) wanted = gpu_providers(available_providers());
    wanted.emplace_back(kCpu);
    return wanted;
}

void OnnxSession::run_all(std::span<const TensorView> all, std::vector<Tensor>& outputs) {
    if (all.size() != 1) throw std::runtime_error("The model takes one input");
    run(all[0], outputs);
}

std::unique_ptr<OnnxSession> open_onnx_parts(const OnnxParts& parts, const OnnxOptions& options, const std::vector<std::string>& providers) {
    const OrtModel::Providers used = parts.accelerated_steps ? providers : OrtModel::Providers{kCpu};
    SharedModel::Source source;
    source.name = parts.name;
    source.accelerators = accelerators_of(used);
    source.always = always(used);
    source.cpu = [make = parts.steps, options](auto& metadata) {
        ModelSteps steps;
        for (OnnxStep& step : make()) {
            auto model = open_on_cpu(onnx::Model(std::move(step.file)), options);
            if (steps.empty()) metadata = model->metadata();
            steps.push_back(std::move(model));
        }
        return steps;
    };
    source.accelerated = [make = parts.accelerated_steps, options](const std::string& provider) {
        ModelSteps steps;
        for (OnnxStep& step : make()) {
            onnx::Model model(std::move(step.file));
            if (step.on_cpu) steps.push_back(open_on_cpu(std::move(model), options));
            else steps.push_back(open_accelerated(std::move(model), options, provider));
        }
        return steps;
    };
    if (used.front() == kCoreMl) {
        source.direct = [make = parts.accelerated_steps, options](CoreMlProof& proof) {
            ModelSteps steps;
            for (OnnxStep& step : make()) {
                onnx::Model model(std::move(step.file));
                if (step.on_cpu) steps.push_back(open_on_cpu(std::move(model), options));
                else steps.push_back(open_direct_on_core_ml(std::move(model), proof));
                if (!steps.back()) return ModelSteps{};
            }
            return steps;
        };
    }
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
