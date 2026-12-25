// Rewrites a model so that Apple's Neural Engine can run all of it, and as exactly as the CPU does
#pragma once
#include "trackers/onnx_model.hpp"

namespace etvr {

// The results stay the same. exact_from: as in OnnxOptions. Throws std::runtime_error for a model it cannot read
void prepare_for_core_ml(onnx::Model& model, double exact_from);

}  // namespace etvr
