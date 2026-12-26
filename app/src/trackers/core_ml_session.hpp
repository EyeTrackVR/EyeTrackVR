// A model that Core ML has compiled, run without ONNX Runtime around it. macOS only
#pragma once
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "trackers/onnx_runtime.hpp"

namespace etvr {

class CoreMlSession {
public:
    // compiled: a .mlmodelc folder. inputs, outputs: what the model has to have, in float32 and of known sizes. Throws
    // std::runtime_error when it can't be loaded or has others
    CoreMlSession(const std::filesystem::path& compiled, const std::vector<TensorInfo>& inputs, const std::vector<TensorInfo>& outputs);
    ~CoreMlSession();
    CoreMlSession(const CoreMlSession&) = delete;
    CoreMlSession& operator=(const CoreMlSession&) = delete;

    // The numbers of each input and output, dense and in row-major order. Any thread; one runs after the other,
    // as Core ML wants it. Throws std::runtime_error
    void run(std::span<const float* const> inputs, std::span<float* const> outputs) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
