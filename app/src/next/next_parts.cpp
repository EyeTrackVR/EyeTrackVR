#include "next/next_parts.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace etvr {
namespace {

using onnx::Model;
using onnx::Node;
using onnx::Value;
using Names = std::set<std::string, std::less<>>;

[[noreturn]] void fail(const std::string& why) { throw std::runtime_error("The NEXT model can't be split: " + why); }

// These treat every picture of a batch by itself
const Names kPerPicture = {"HardSwish", "Relu", "HardSigmoid", "Sigmoid", "Tanh", "Clip", "Sqrt", "Add", "Sub", "Mul",
                           "Div", "Cast", "GlobalAveragePool", "AveragePool", "MaxPool", "Conv", "Flatten", "Gemm"};

const Node* user_of(const Model& model, const std::string& tensor, std::string_view op) {
    for (const Node& node : model.nodes) {
        if (node.op == op && std::find(node.inputs.begin(), node.inputs.end(), tensor) != node.inputs.end()) return &node;
    }
    return nullptr;
}

// Where the model puts the two pictures one after the other, each replaced by the other one when it is missing
struct Stack {
    std::string output;
    std::string left, right;  // the pictures
};
Stack find_stack(const Model& model) {
    for (const Node& node : model.nodes) {
        if (node.op != "Concat" || node.integer("axis") != 0 || node.inputs.size() != 2) continue;
        const Node *first = model.maker(node.inputs[0]), *second = model.maker(node.inputs[1]);
        if (!first || !second || first->op != "Where" || second->op != "Where") continue;
        const std::string &left = first->inputs.at(1), &right = first->inputs.at(2);
        if (second->inputs.at(1) == right && second->inputs.at(2) == left) return {node.outputs[0], left, right};
    }
    fail("it does not stack two pictures");
}

// Whether there is a picture: its largest value is above a limit
std::string presence_of(const Model& model, std::string tensor) {
    for (const char* op : {"Flatten", "ReduceMax", "Greater", "Cast"}) {
        const Node* node = user_of(model, tensor, op);
        if (!node) fail("it does not look for missing pictures");
        tensor = node->outputs[0];
    }
    return tensor;
}

// The picture as it is cut from the model's input
std::string slice_of(const Model& model, std::string tensor) {
    while (const Node* node = model.maker(tensor)) {
        if (node->op == "Slice") return tensor;
        tensor = node->inputs[0];
    }
    fail("it does not cut its input into pictures");
}

// Whether a node that joins values along some axes leaves the pictures apart
bool keeps_pictures(const Model& model, const Node& node) {
    std::vector<int64_t> axes = node.integers("axes");
    if (node.inputs.size() > 1 && model.is_constant(node.inputs[1])) {
        const std::string data = model.constant(node.inputs[1]).data;
        axes.resize(data.size() / sizeof(int64_t));
        std::memcpy(axes.data(), data.data(), axes.size() * sizeof(int64_t));
    }
    return !axes.empty() && std::all_of(axes.begin(), axes.end(), [](int64_t axis) { return axis > 0 || (axis < 0 && axis >= -3); });
}

// What is made of the stack picture by picture
Names per_picture_tensors(const Model& model, const std::string& stack) {
    Names made{stack}, sizes, fixed;
    for (const Node& node : model.nodes) {
        const std::string& output = node.outputs[0];
        std::vector<std::string_view> inputs;
        for (const std::string& input : node.inputs) {
            if (!input.empty() && !model.is_constant(input) && !fixed.contains(input)) inputs.push_back(input);
        }
        if (inputs.empty()) {
            fixed.insert(output);
            continue;
        }
        const auto all_in = [&](const Names& names, size_t from = 0) {
            return std::all_of(inputs.begin() + static_cast<std::ptrdiff_t>(from), inputs.end(),
                               [&](std::string_view input) { return names.contains(input); });
        };
        if ((node.op == "Shape" && all_in(made)) || all_in(sizes)) {
            sizes.insert(output);
        } else if (node.op == "Resize") {
            if (made.contains(inputs[0]) && all_in(sizes, 1)) made.insert(output);
        } else if (all_in(made)) {
            const bool by_picture = node.op == "Concat"                                  ? node.integer("axis") == 1
                                    : node.op == "ReduceMean" || node.op == "ReduceMax" ? keeps_pictures(model, node)
                                                                                         : kPerPicture.contains(node.op);
            if (by_picture) made.insert(output);
        }
    }
    return made;
}

std::vector<std::string> names_of(const std::vector<Value>& values) {
    std::vector<std::string> names;
    for (const Value& value : values) names.push_back(value.name);
    return names;
}

// The head keeps asking for the size of the pictures, which it no longer sees
void fix_picture_sizes(Model& model, const std::string& stack, int64_t size) {
    std::map<std::string, int64_t> channels{{model.inputs[0].name, model.inputs[0].shape[1]}};
    std::vector<Node> nodes;
    for (const Node& node : model.nodes) {
        const auto picture = node.inputs.empty() ? channels.end() : channels.find(node.inputs[0]);
        if (picture != channels.end() && node.op == "Shape") {
            const int64_t shape[] = {1, picture->second, size, size};
            std::string data(sizeof(shape), '\0');
            std::memcpy(data.data(), shape, sizeof(shape));
            model.set_constant(node.outputs[0], {onnx::kInt64, {4}, std::move(data)});
            continue;
        }
        if (picture != channels.end() && node.outputs[0] != stack) {
            if (node.op == "Cast" || node.op == "Div") channels[node.outputs[0]] = picture->second;
            if (node.op == "Slice") channels[node.outputs[0]] = 3;
            if (node.op == "ReduceMean") channels[node.outputs[0]] = 1;
        }
        nodes.push_back(node);
    }
    model.nodes = std::move(nodes);
}

}  // namespace

NextParts split_next_model(Model model) {
    model.use_float32();  // ONNX Runtime counts in float32 on most CPUs anyway, with a conversion around every step
    if (model.inputs.size() != 1 || model.inputs[0].shape.size() != 4 || model.inputs[0].shape[1] != 6) fail("it takes no two pictures");
    const int64_t size = model.inputs[0].shape[3];
    const Stack stack = find_stack(model);
    const std::string left = presence_of(model, stack.left), right = presence_of(model, stack.right);
    const std::string picture = slice_of(model, stack.left);

    // The head takes over at the last tensors that are made picture by picture
    const Names made = per_picture_tensors(model, stack.output);
    Names last;
    for (const Node& node : model.nodes) {
        if (made.contains(node.outputs[0]) || node.op == "Shape") continue;
        for (const std::string& input : node.inputs) {
            if (made.contains(input)) last.insert(input);
        }
    }
    for (const Value& output : model.outputs) {
        if (made.contains(output.name)) last.insert(output.name);
    }
    if (last.empty() || last.contains(stack.output)) fail("it has no part per picture");

    Model one_eye = model;
    one_eye.replace_input(stack.output, stack.left);
    std::vector<Value> encoder_outputs{{left, onnx::kFloat, {}}};
    for (const std::string& tensor : last) encoder_outputs.push_back({tensor, onnx::kFloat, {}});
    NextParts parts{one_eye.cut({{picture, onnx::kFloat, {1, 3, size, size}}}, encoder_outputs), model, model, model};

    Model both = model;
    fix_picture_sizes(both, stack.output, size);
    std::vector<Value> head_inputs{{left, onnx::kFloat, {1}}, {right, onnx::kFloat, {1}}};
    head_inputs.insert(head_inputs.end(), encoder_outputs.begin() + 1, encoder_outputs.end());
    parts.head = both.cut(std::move(head_inputs), model.outputs);

    // The Neural Engine does the backbone. The smaller parts that resize the picture need the CPU's precision
    const Model& encoder = parts.encoder;
    std::vector<Value> backbone_outputs, front_outputs{encoder_outputs[0]};
    for (size_t i = 1; i < encoder_outputs.size(); ++i) {
        const std::vector<size_t> path = encoder.needed({encoder_outputs[i].name});
        const bool resizes = std::any_of(path.begin(), path.end(), [&](size_t node) { return encoder.nodes[node].op == "Resize"; });
        (resizes ? front_outputs : backbone_outputs).push_back(encoder_outputs[i]);
    }
    const std::vector<size_t> path = encoder.needed(names_of(backbone_outputs));
    const auto conv = std::find_if(path.begin(), path.end(), [&](size_t i) { return encoder.nodes[i].op == "Conv"; });
    if (conv == path.end()) fail("it has no backbone");
    const Node& first = encoder.nodes[*conv];
    const onnx::Constant filter = encoder.constant(first.inputs.at(1));
    const Value normal{first.inputs[0], onnx::kFloat, {1, filter.shape.at(1) * first.integer("group").value_or(1), size, size}};
    front_outputs.push_back(normal);
    parts.front = encoder.cut(encoder.inputs, front_outputs);
    parts.backbone = encoder.cut({normal}, backbone_outputs);
    return parts;
}

}  // namespace etvr
