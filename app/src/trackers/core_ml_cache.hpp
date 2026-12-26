// What Core ML made of a model, kept in the user's caches for the next start. macOS only
#pragma once
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "trackers/onnx_runtime.hpp"

namespace etvr {

// A model that ran in ONNX Runtime, faster on Core ML than on the CPU. It can do without ONNX Runtime from then on
struct CoreMlProof {
    std::vector<TensorInfo> inputs, outputs;  // of the compiled model
    // Of the whole model, which may run in several steps
    std::vector<TensorInfo> model_inputs, model_outputs;
    std::map<std::string, std::string> metadata;
    uint64_t answer = 0;  // a checksum of what the whole model gave for a fixed picture
};

class CoreMlCache {
public:
    // The folder for the content of an .onnx file, emptied when the last try did not get to its end. Deletes those of models that
    // were not used for a while, e.g. of an older version. runtime: the version of ONNX Runtime. Throws when there can't be one
    CoreMlCache(const std::string& model_file, const std::string& runtime);

    const std::filesystem::path& folder() const { return folder_; }
    bool ready() const;
    void set_ready() const;  // the compiled model is complete. Forgets the proof
    void remove() const;     // never throws

    void prove(const CoreMlProof& proof) const;
    // Empty without one, and when the app or macOS changed since: Core ML then compiles the model again, which takes a second
    std::optional<CoreMlProof> proof() const;
    // The compiled model. Throws unless there is exactly one
    std::filesystem::path compiled() const;

private:
    std::filesystem::path folder_;
};

}  // namespace etvr
