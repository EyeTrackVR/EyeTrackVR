// Takes a NEXT model of both eyes apart into the large part that looks at one eye's picture and the small one that joins the
// two. Each picture then goes through the large part once, not again with every new picture of the other eye. The results
// are those of the whole model. All numbers are float32, also those of a model of halves
#pragma once
#include <string>
#include <vector>

#include "trackers/onnx_model.hpp"

namespace etvr {

struct NextParts {
    // Input: the picture, 1 x 3 x size x size. Outputs: whether there is one (1 or 0), then what the head needs of it
    onnx::Model encoder;
    // Inputs: the first output of the encoder for the left eye, for the right eye, then the others with left over right (an eye
    // without a picture has those of the other eye). Outputs: those of the whole model
    onnx::Model head;
    // The encoder in two steps for an accelerator: what the CPU does better, then the rest, which takes the outputs of the first
    onnx::Model front;
    onnx::Model backbone;
};

// Throws std::runtime_error when the model is built another way
NextParts split_next_model(onnx::Model model);

}  // namespace etvr
