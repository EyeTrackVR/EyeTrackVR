#include "trackers/onnx_runtime.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <deque>
#include <functional>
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

namespace etvr {
namespace {

const log::Logger runtime_logger("onnx_runtime");

constexpr std::array<const char*, 5> kGpuProviderOrder = {"CUDAExecutionProvider", "OpenVINOExecutionProvider", "ROCMExecutionProvider",
                                                          kDirectMl, kCoreMl};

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
class SharedModel : public std::enable_shared_from_this<SharedModel> {
public:
    struct Source {
        std::string name;
        std::function<ModelSteps(std::map<std::string, std::string>& metadata)> cpu;
        std::function<ModelSteps()> core_ml;  // empty: not wanted
        // From the cache and without ONNX Runtime. No steps unless there is a proof for all
        std::function<ModelSteps(CoreMlProof&)> direct;
    };

    static std::shared_ptr<SharedModel> open(Source source, bool background) {
        auto model = std::make_shared<SharedModel>();
        model->source_ = std::move(source);
        CoreMlProof proof;
        if (ModelStepsPtr direct = model->load_direct(proof)) {
            model->steps_ = std::move(direct);
            model->on_core_ml_ = model->direct_ = true;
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
        if (!model->source_.core_ml) return model;
        if (background) model->load_core_ml_later();
        else model->load_core_ml();
        return model;
    }

    ModelStepsPtr steps() const {
        std::lock_guard lock(mutex_);
        return steps_;
    }
    // Core ML can stop working, e.g. when the Mac wakes up. True: the CPU has the model now, or already had it
    bool fall_back(const ModelStepsPtr& failed, const char* why) {
        std::lock_guard loading(load_mutex_);
        if (steps() != failed) return true;
        if (!on_core_ml_) return false;
        runtime_logger.warning("{} stopped working on Core ML ({}); running on the CPU.", source_.name, why);
        std::map<std::string, std::string> metadata;  // known already
        auto cpu = std::make_shared<const ModelSteps>(with_errors([&] { return source_.cpu(metadata); }));
        on_core_ml_ = false;
        {
            std::lock_guard lock(mutex_);
            steps_ = std::move(cpu);
        }
        if (direct_) {
            direct_ = false;
            remove_caches(*failed);
            load_core_ml_later();  // ONNX Runtime may still do it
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

    void load_core_ml_later() {
        BackgroundLoader::instance().add([waiting = weak_from_this()] {
            if (const auto wanted = waiting.lock()) wanted->load_core_ml();
        });
    }

    void load_core_ml() {
        std::lock_guard loading(load_mutex_);
        try {
            auto loaded = std::make_shared<const ModelSteps>(with_errors(source_.core_ml));
            // The first runs are slow
            const Trial core_ml = try_out(*loaded, inputs_, outputs_, kTimedRuns);
            const double core_ml_ms = core_ml.best_ms, cpu_ms = try_out(*steps(), inputs_, outputs_, kTimedRuns).best_ms;
            const bool faster = core_ml_ms < cpu_ms;
            runtime_logger.info("{} runs on {}: {:.1f} ms with Core ML, {:.1f} ms on the CPU", source_.name,
                                faster ? "Core ML" : "the CPU", core_ml_ms, cpu_ms);
            if (!faster) return;
            prove(*loaded, core_ml.answer);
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

    struct Trial {
        double best_ms = 1e9;
        uint64_t answer = 14695981039346656037u;  // FNV-1a of all outputs: the same model gives the same bits
    };
    // With a grey picture
    static Trial try_out(const ModelSteps& steps, const std::vector<TensorInfo>& inputs, const std::vector<TensorInfo>& output_infos,
                         int runs) {
        std::vector<std::vector<float>> numbers;
        std::vector<TensorView> views;
        for (const TensorInfo& input : inputs) {
            std::vector<int64_t> shape = input.shape;
            for (int64_t& size : shape) size = std::max<int64_t>(size, 1);
            numbers.emplace_back(element_count(shape), 0.5f);
            views.push_back({TensorType::Float32, numbers.back().data(), std::move(shape)});
        }
        RunBuffers buffers;
        std::vector<Tensor> outputs;
        Trial trial;
        for (int i = 0; i < runs; ++i) {
            const double start = now_s();
            with_errors([&] { buffers.run(steps, inputs, views, output_infos, outputs); });
            trial.best_ms = std::min(trial.best_ms, (now_s() - start) * 1000);
        }
        for (const Tensor& output : outputs) {
            for (const float value : output.data) trial.answer = (trial.answer ^ std::bit_cast<uint32_t>(value)) * 1099511628211u;
        }
        return trial;
    }

    static constexpr int kTimedRuns = 6;

    Source source_;
    std::vector<TensorInfo> inputs_, outputs_;
    std::map<std::string, std::string> metadata_;
    std::mutex load_mutex_;  // the two below; taken before mutex_
    bool on_core_ml_ = false;
    bool direct_ = false;
    mutable std::mutex mutex_;  // steps_
    ModelStepsPtr steps_;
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

// Core ML compiles a model when it is loaded, which takes half a second and leaves 40 MB in use. So that is kept for the next
// start
std::unique_ptr<ModelStep> open_on_core_ml(onnx::Model model, const OnnxOptions& options) {
    prepare_for_core_ml(model, options.exact_from);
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
std::unique_ptr<ModelStep> open_direct_on_core_ml(onnx::Model model, const OnnxOptions& options, CoreMlProof& proof) {
    prepare_for_core_ml(model, options.exact_from);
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

std::unique_ptr<OnnxSession> open_file(const std::filesystem::path& file, const OnnxOptions& options,
                                       const std::vector<std::string>& providers) {
    SharedModel::Source source;
    source.name = paths::to_utf8(file.stem());
    if (!runs_parts(providers)) {
        source.cpu = [=](auto& metadata) {
            auto model = std::make_unique<OrtModel>(file, options, providers);
            metadata = model->metadata();
            return one_step(std::move(model));
        };
        return std::make_unique<OrtSession>(SharedModel::open(std::move(source), false), providers);
    }
    source.cpu = [=](auto& metadata) {
        auto model = open_on_cpu(file, options);
        metadata = model->metadata();
        return one_step(std::move(model));
    };
    if (providers.front() == kCoreMl) {
        source.core_ml = [=] { return one_step(open_on_core_ml(onnx::Model::read(file), options)); };
        source.direct = [=](CoreMlProof& proof) { return one_step(open_direct_on_core_ml(onnx::Model::read(file), options, proof)); };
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
    SharedModel::Source source{parts.name, {}, {}, {}};
    source.cpu = [make = parts.steps, options](auto& metadata) {
        ModelSteps steps;
        for (OnnxStep& step : make()) {
            auto model = open_on_cpu(onnx::Model(std::move(step.file)), options);
            if (steps.empty()) metadata = model->metadata();
            steps.push_back(std::move(model));
        }
        return steps;
    };
    if (core_ml) {
        source.core_ml = [make = parts.core_ml_steps, options] {
            ModelSteps steps;
            for (OnnxStep& step : make()) {
                onnx::Model model(std::move(step.file));
                if (step.on_cpu) steps.push_back(open_on_cpu(std::move(model), options));
                else steps.push_back(open_on_core_ml(std::move(model), options));
            }
            return steps;
        };
        source.direct = [make = parts.core_ml_steps, options](CoreMlProof& proof) {
            ModelSteps steps;
            for (OnnxStep& step : make()) {
                onnx::Model model(std::move(step.file));
                if (step.on_cpu) steps.push_back(open_on_cpu(std::move(model), options));
                else steps.push_back(open_direct_on_core_ml(std::move(model), options, proof));
                if (!steps.back()) return ModelSteps{};
            }
            return steps;
        };
    }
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
