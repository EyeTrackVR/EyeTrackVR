#include "trackers/core_ml_model.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <opencv2/core.hpp>

namespace etvr {
namespace {

// Rounding weights of this size to half precision can visibly shift the gaze.
constexpr double kExactFrom = 4.0;

std::string scalar(onnx::Model& model, float value) {
    const std::string name = "core_ml_" + std::to_string(value);
    if (!model.is_constant(name)) {
        std::string data(sizeof(value), '\0');
        std::memcpy(data.data(), &value, sizeof(value));
        model.set_constant(name, {onnx::kFloat, {}, std::move(data)});
    }
    return name;
}

// ONNX Runtime has no Core ML version of HardSwish and HardSigmoid, and each one left out would take the picture back to the
// CPU: clip(x + 3, 0, 6) / 6, and times x for HardSwish
void add_hard_activation(onnx::Model& model, std::vector<onnx::Node>& nodes, const onnx::Node& node) {
    const std::string &x = node.inputs[0], &y = node.outputs[0];
    const bool swish = node.op == "HardSwish";
    const std::string gate = swish ? y + "_gate" : y;
    nodes.push_back({"Add", {x, scalar(model, 3.0f)}, {y + "_moved"}, {}});
    nodes.push_back({"Clip", {y + "_moved", scalar(model, 0.0f), scalar(model, 6.0f)}, {y + "_clipped"}, {}});
    nodes.push_back({"Mul", {y + "_clipped", scalar(model, 1.0f / 6.0f)}, {gate}, {}});
    if (swish) nodes.push_back({"Mul", {x, gate}, {y}, {}});
}

bool is_usual_hard_sigmoid(const onnx::Node& node) {
    return std::abs(node.number("alpha").value_or(0.2f) - 1.0f / 6.0f) < 1e-6f && node.number("beta").value_or(0.5f) == 0.5f;
}

// The Neural Engine counts in half precision. What that loses of a filter with large weights goes into a second filter
void add_exact_filter(onnx::Model& model, std::vector<onnx::Node>& nodes, const onnx::Node& node, onnx::Constant weights) {
    const std::string &filter = node.inputs[1], &y = node.outputs[0];
    const int count = static_cast<int>(weights.data.size() / sizeof(float));
    onnx::Constant lost = weights;
    cv::Mat main_part(1, count, CV_32F, weights.data.data()), lost_part(1, count, CV_32F, lost.data.data()), half;
    main_part.convertTo(half, CV_16F);
    half.convertTo(main_part, CV_32F);
    lost_part -= main_part;
    model.set_constant(filter + "_main", weights);
    model.set_constant(filter + "_lost", lost);

    onnx::Node main = node, second = node;
    main.inputs[1] = filter + "_main";
    main.outputs[0] = y + "_main";
    second.inputs = {node.inputs[0], filter + "_lost"};  // the bias is in the main one
    second.outputs[0] = y + "_second";
    nodes.push_back(std::move(main));
    nodes.push_back(std::move(second));
    nodes.push_back({"Add", {y + "_main", y + "_second"}, {y}, {}});
}

// The Neural Engine takes fully connected layers only as filters over pictures. Left as they are, Core ML runs them and all
// between them on the CPU, and moving large pictures there and back takes longer than all the rest
class LayersToFilters {
public:
    explicit LayersToFilters(onnx::Model& model) : model_(model) {}

    void run() {
        for (onnx::Node node : model_.nodes) {
            for (std::string& input : node.inputs) {
                if (const auto found = renamed_.find(input); found != renamed_.end()) input = found->second;
            }
            if (!use_filter(node) && !keep_picture(node)) nodes_.push_back(std::move(node));
        }
        model_.nodes = std::move(nodes_);
        model_ = model_.cut(model_.inputs, model_.outputs);
    }

private:
    // Of a tensor of pictures; 0 when that is not clear
    int64_t channels(const std::string& tensor) const {
        static const std::set<std::string_view> kSame = {"GlobalAveragePool", "AveragePool", "MaxPool", "Relu", "HardSwish", "HardSigmoid",
                                                         "Sigmoid", "Tanh", "Clip", "Add", "Sub", "Mul", "Div"};
        const onnx::Node* node = model_.maker(tensor);
        if (!node) return 0;
        if (node->op == "Conv") return model_.is_constant(node->inputs.at(1)) ? model_.constant(node->inputs[1]).shape.at(0) : 0;
        if (!kSame.contains(node->op)) return 0;
        int64_t most = 0;
        for (const std::string& input : node->inputs) {
            if (input.empty() || model_.is_constant(input)) continue;
            const int64_t count = channels(input);
            if (count == 0) return 0;
            most = std::max(most, count);
        }
        return most;
    }

    // The pictures whose values a tensor of rows shows one after the other; empty when it is made another way
    std::string flattened(const std::string& rows) const {
        const onnx::Node* node = model_.maker(rows);
        if (!node) return {};
        const bool flat = (node->op == "Flatten" && node->integer("axis").value_or(1) == 1) ||
                          (node->op == "Reshape" && is_row(node->inputs[1]));
        return flat ? node->inputs[0] : std::string();
    }
    bool is_row(const std::string& shape) const {
        const std::vector<int64_t> sizes = model_.integers(shape);
        return sizes.size() == 2 && sizes[0] == 1;
    }

    // Rows as pictures of one pixel with a channel per value. Empty when they do not come from such
    std::string pixels(const std::string& rows, int64_t count) {
        if (const auto found = pixels_.find(rows); found != pixels_.end()) return found->second.count == count ? found->second.name : "";
        if (const std::string picture = flattened(rows); !picture.empty()) return channels(picture) == count ? picture : "";
        const onnx::Node* stack = model_.maker(rows);
        if (!stack || stack->op != "Concat" || stack->integer("axis") != 1) return {};
        std::vector<std::string> parts;
        int64_t sum = 0;
        for (const std::string& input : stack->inputs) {
            const auto known = pixels_.find(input);
            const int64_t size = known != pixels_.end() ? known->second.count : channels(flattened(input));
            sum += size;
            parts.push_back(size > 0 ? pixels(input, size) : "");
            if (parts.back().empty()) return {};
        }
        // Pictures of more than a pixel would have more values than channels
        if (sum != count) return {};
        onnx::Node joined = *stack;
        joined.inputs = std::move(parts);
        joined.outputs = {rows + "_pixels"};
        nodes_.push_back(std::move(joined));
        return add(rows, count, false);
    }
    // Notes that rows + "_pixels" was made. as_rows: also makes the rows of it, for those that need them
    std::string add(const std::string& rows, int64_t count, bool as_rows = true) {
        const std::string name = rows + "_pixels";
        pixels_[rows] = {name, count};
        if (as_rows) nodes_.push_back({"Flatten", {name}, {rows}, {}});
        return name;
    }

    bool use_filter(const onnx::Node& node) {
        if (node.op != "Gemm" || node.inputs.size() != 3 || node.number("alpha").value_or(1.0f) != 1.0f ||
            node.number("beta").value_or(1.0f) != 1.0f || node.integer("transA").value_or(0) != 0 || node.integer("transB") != 1 ||
            !model_.is_constant(node.inputs[1]) || !model_.is_constant(node.inputs[2])) {
            return false;
        }
        onnx::Constant weights = model_.constant(node.inputs[1]);
        const int64_t values = weights.shape.at(1);
        if (model_.constant(node.inputs[2]).shape != std::vector<int64_t>{weights.shape[0]}) return false;  // the only bias of filters
        std::string picture = pixels(node.inputs[0], values);
        int64_t size = 1, from = values;
        if (picture.empty()) {
            picture = flattened(node.inputs[0]);
            from = picture.empty() ? 0 : channels(picture);
            if (from == 0 || values % from != 0) return false;
            size = std::llround(std::sqrt(values / from));  // ours are square; Core ML would not load another one
            if (size * size * from != values) return false;
        }
        const std::string& output = node.outputs[0];
        weights.shape = {weights.shape[0], from, size, size};
        model_.set_constant(output + "_filter", weights);
        nodes_.push_back({"Conv", {picture, output + "_filter", node.inputs[2]}, {output + "_pixels"}, {}});
        add(output, weights.shape[0]);
        return true;
    }

    // Goes on with pixels where rows are not needed
    bool keep_picture(const onnx::Node& node) {
        if (node.op == "Concat" && node.integer("axis") == 1) {
            int64_t count = 0;
            for (const std::string& input : node.inputs) {
                const auto found = pixels_.find(input);
                if (found == pixels_.end()) return false;
                count += found->second.count;
            }
            if (pixels(node.outputs[0], count).empty()) return false;
            add(node.outputs[0], count);
            return true;
        }
        const auto found = node.inputs.empty() ? pixels_.end() : pixels_.find(node.inputs[0]);
        if (found == pixels_.end()) return false;
        const Pixels from = found->second;
        if (node.op == "Reshape") {
            if (model_.integers(node.inputs[1]) == std::vector<int64_t>{1, from.count, 1, 1}) renamed_[node.outputs[0]] = from.name;
            return false;
        }
        static const std::set<std::string_view> kByValue = {"Relu", "HardSwish", "HardSigmoid", "Sigmoid", "Tanh",
                                                            "Clip", "Add", "Sub", "Mul", "Div"};
        const bool numbers = std::all_of(node.inputs.begin() + 1, node.inputs.end(), [&](const std::string& input) {
            return input.empty() || (model_.is_constant(input) && model_.constant(input).data.size() == sizeof(float));
        });
        if (!kByValue.contains(node.op) || !numbers) return false;
        onnx::Node same = node;
        same.inputs[0] = from.name;
        same.outputs[0] += "_pixels";
        nodes_.push_back(std::move(same));
        add(node.outputs[0], from.count);
        return true;
    }

    struct Pixels {
        std::string name;
        int64_t count = 0;
    };
    onnx::Model& model_;
    std::vector<onnx::Node> nodes_;
    std::map<std::string, Pixels> pixels_;        // by the name of the rows
    std::map<std::string, std::string> renamed_;  // pictures of one pixel made of rows
};

}  // namespace

void prepare_for_core_ml(onnx::Model& model) {
    model.use_float32();
    LayersToFilters(model).run();
    std::vector<onnx::Node> nodes;
    nodes.reserve(model.nodes.size() * 2);
    for (onnx::Node& node : model.nodes) {
        if (node.op == "HardSwish" || (node.op == "HardSigmoid" && is_usual_hard_sigmoid(node))) {
            add_hard_activation(model, nodes, node);
            continue;
        }
        if (node.op == "Conv" && model.is_constant(node.inputs.at(1))) {
            onnx::Constant weights = model.constant(node.inputs[1]);
            const cv::Mat all(1, static_cast<int>(weights.data.size() / sizeof(float)), CV_32F, weights.data.data());
            if (weights.type == onnx::kFloat && cv::norm(all, cv::NORM_INF) >= kExactFrom) {
                add_exact_filter(model, nodes, node, std::move(weights));
                continue;
            }
        }
        nodes.push_back(node);
    }
    model.nodes = std::move(nodes);
}

}  // namespace etvr
