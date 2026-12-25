#include "trackers/onnx_model.hpp"

#include <algorithm>
#include <stdexcept>

#include "core/paths.hpp"
#include "doctest.h"

using namespace etvr;

TEST_CASE("a model file is read and written") {
    onnx::Model model = onnx::Model::read(paths::resource("assets/models/pfld-sim.onnx"));
    REQUIRE(model.inputs.size() == 1);
    CHECK(model.inputs[0].type == onnx::kFloat);
    const auto conv = std::find_if(model.nodes.begin(), model.nodes.end(), [](const onnx::Node& node) { return node.op == "Conv"; });
    REQUIRE(conv != model.nodes.end());
    CHECK(model.maker(conv->outputs[0]) == &*conv);
    CHECK(conv->integers("kernel_shape").size() == 2);
    CHECK_FALSE(conv->integer("no such attribute"));

    model.set_constant("unused", {onnx::kFloat, {1}, "four"});
    onnx::Constant weights = model.constant(conv->inputs[1]);
    CHECK(weights.shape.size() == 4);
    std::fill(weights.data.begin(), weights.data.end(), '\0');
    model.set_constant(conv->inputs[1], weights);
    model.set_integer(*conv, "group", 7);
    const onnx::Model again(model.file());
    REQUIRE(again.nodes.size() == model.nodes.size());
    CHECK(again.constant(conv->inputs[1]).data == weights.data);
    CHECK(again.maker(conv->outputs[0])->integer("group") == 7);
    CHECK_FALSE(again.is_constant("unused"));
}

TEST_CASE("halves become float32") {
    onnx::Model model = onnx::Model::read(ETVR_FIXTURES "/trackers/half.onnx");
    CHECK(model.has_halves());
    model.use_float32();
    CHECK_FALSE(onnx::Model(model.file()).has_halves());
    CHECK(model.inputs[0].type == onnx::kFloat);
}

TEST_CASE("what is no model is an error") {
    const std::string file = paths::read_file(ETVR_FIXTURES "/trackers/half.onnx");
    CHECK_THROWS_AS(onnx::Model(""), std::runtime_error);
    CHECK_THROWS_AS(onnx::Model("no model"), std::runtime_error);
    // Cut off anywhere, it is an error or a shorter model, never a crash
    for (size_t size = 0; size < file.size(); ++size) {
        try {
            onnx::Model(file.substr(0, size)).file();
        } catch (const std::runtime_error&) {
        }
    }
}
