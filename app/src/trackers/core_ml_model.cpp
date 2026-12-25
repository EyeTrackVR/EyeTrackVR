#include "trackers/core_ml_model.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <opencv2/core.hpp>

#include "trackers/fast_operators.hpp"

namespace etvr {
namespace {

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
        std::vector<std::string> outputs;
        for (const onnx::Value& output : model_.outputs) outputs.push_back(output.name);
        std::vector<onnx::Node> used;
        for (const size_t i : model_.needed(outputs)) used.push_back(std::move(model_.nodes[i]));
        model_.nodes = std::move(used);
    }

private:
    std::vector<int64_t> integers(const std::string& tensor) const {
        if (!model_.is_constant(tensor)) return {};
        const onnx::Constant value = model_.constant(tensor);
        std::vector<int64_t> numbers(value.type == onnx::kInt64 ? value.data.size() / sizeof(int64_t) : 0);
        std::memcpy(numbers.data(), value.data.data(), numbers.size() * sizeof(int64_t));
        return numbers;
    }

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
        const std::vector<int64_t> sizes = integers(shape);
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
            if (integers(node.inputs[1]) == std::vector<int64_t>{1, from.count, 1, 1}) renamed_[node.outputs[0]] = from.name;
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

// The places a filter stops at along one side of a picture. ceil: also where only a part of it is in the picture
int64_t filter_stops(const onnx::Node& node, int64_t size, int64_t kernel, size_t side, bool ceil) {
    const std::vector<int64_t> strides = node.integers("strides"), pads = node.integers("pads");
    const int64_t stride = strides.empty() ? 1 : strides.at(side), pad = pads.empty() ? 0 : pads.at(side) + pads.at(side + 2);
    return (size + pad - kernel + (ceil ? stride - 1 : 0)) / stride + 1;
}

// Operators whose result has the size of their first input, Concat when it joins channels
constexpr std::array<std::string_view, 7> kSameSize = {"Relu", "Clip", "Mul", "Div", "Add", "Sum", "Concat"};

struct PictureSize {
    int64_t height = 0, width = 0;
};

// The sizes of the pictures in a model, as far as they are easy to tell
std::map<std::string, PictureSize> picture_sizes(const onnx::Model& model) {
    std::map<std::string, PictureSize> sizes;
    for (const onnx::Value& input : model.inputs) {
        if (input.shape.size() == 4 && input.shape[2] > 0 && input.shape[3] > 0) sizes[input.name] = {input.shape[2], input.shape[3]};
    }
    for (const onnx::Node& node : model.nodes) {
        if (node.inputs.empty()) continue;
        const auto found = sizes.find(node.inputs[0]);
        if (found == sizes.end()) continue;
        PictureSize size = found->second;
        if (node.op == "ResizeLinear") {
            size = {*node.integer("height"), *node.integer("width")};
        } else if (node.op == "Conv" || node.op == "MaxPool") {
            const std::vector<int64_t> kernel = node.integers("kernel_shape");
            const std::vector<int64_t> dilations = node.integers("dilations");
            if (kernel.size() != 2 || std::any_of(dilations.begin(), dilations.end(), [](int64_t step) { return step != 1; })) continue;
            const bool ceil = node.integer("ceil_mode").value_or(0) != 0;
            size = {filter_stops(node, size.height, kernel[0], 0, ceil), filter_stops(node, size.width, kernel[1], 1, ceil)};
        } else if (std::find(kSameSize.begin(), kSameSize.end(), node.op) == kSameSize.end() || node.integer("axis").value_or(1) != 1) {
            continue;
        }
        sizes[node.outputs[0]] = size;
    }
    return sizes;
}

// The filters that scale rows or columns between their ends: one per target, with a weight for every source
std::string scale_filters(onnx::Model& model, int64_t from, int64_t to) {
    const std::string name = "core_ml_scale_" + std::to_string(from) + "_" + std::to_string(to);
    if (model.is_constant(name)) return name;
    std::vector<float> weights(static_cast<size_t>(from * to), 0.0f);
    for (int64_t target = 0; target < to; ++target) {
        const double at = to == 1 ? 0.0 : static_cast<double>(target * (from - 1)) / static_cast<double>(to - 1);
        const int64_t first = std::min(static_cast<int64_t>(at), from - 1);
        const float share = static_cast<float>(at - static_cast<double>(first));
        weights[static_cast<size_t>(target * from + first)] = 1.0f - share;
        if (share > 0) weights[static_cast<size_t>(target * from + first + 1)] = share;
    }
    const std::string data(reinterpret_cast<const char*>(weights.data()), weights.size() * sizeof(float));
    model.set_constant(name, {onnx::kFloat, {to, from, 1, 1}, data});
    return name;
}

// ONNX Runtime has no Core ML version of a resize that keeps the corners. Rows take the place of the channels for a 1 x 1
// filter that mixes them, then columns
void add_resize(onnx::Model& model, std::vector<onnx::Node>& nodes, const onnx::Node& node, PictureSize from) {
    const std::string &x = node.inputs[0], &y = node.outputs[0];
    const auto transpose = [&](const std::string& input, const std::string& output, const std::vector<int64_t>& order) {
        nodes.push_back({"Transpose", {input}, {output}, {}});
        model.set_integers(nodes.back(), "perm", order);
    };
    transpose(x, y + "_rows", {0, 2, 1, 3});
    nodes.push_back({"Conv", {y + "_rows", scale_filters(model, from.height, *node.integer("height"))}, {y + "_high"}, {}});
    transpose(y + "_high", y + "_columns", {0, 3, 2, 1});
    nodes.push_back({"Conv", {y + "_columns", scale_filters(model, from.width, *node.integer("width"))}, {y + "_wide"}, {}});
    transpose(y + "_wide", y, {0, 2, 3, 1});
}

void add_sum(std::vector<onnx::Node>& nodes, const onnx::Node& node) {
    std::string sum = node.inputs[0];
    for (size_t i = 1; i < node.inputs.size(); ++i) {
        const std::string next = i + 1 == node.inputs.size() ? node.outputs[0] : node.outputs[0] + "_" + std::to_string(i);
        nodes.push_back({"Add", {sum, node.inputs[i]}, {next}, {}});
        sum = next;
    }
}

// Rounding the size up is the same as more padding at the end
void round_down(onnx::Model& model, onnx::Node& pool, PictureSize from) {
    const std::vector<int64_t> kernel = pool.integers("kernel_shape"), strides = pool.integers("strides");
    std::vector<int64_t> pads = pool.integers("pads");
    if (pads.empty()) pads.assign(4, 0);
    for (size_t side = 0; side < 2; ++side) {
        const int64_t size = side == 0 ? from.height : from.width, stride = strides.empty() ? 1 : strides[side];
        const int64_t covered = (filter_stops(pool, size, kernel[side], side, true) - 1) * stride + kernel[side];
        pads[side + 2] += std::max<int64_t>(0, covered - size - pads[side] - pads[side + 2]);
    }
    pool.attributes.erase("ceil_mode");
    model.set_integers(pool, "pads", pads);
}

}  // namespace

void prepare_for_core_ml(onnx::Model& model, double exact_from) {
    model.use_float32();
    LayersToFilters(model).run();
    join_operators(model);
    model.add_domain(kFastOperators);
    const std::map<std::string, PictureSize> sizes = picture_sizes(model);
    std::vector<onnx::Node> nodes;
    nodes.reserve(model.nodes.size() * 2);
    for (onnx::Node& node : model.nodes) {
        const auto size = node.inputs.empty() ? sizes.end() : sizes.find(node.inputs[0]);
        if (node.op == "ResizeLinear" && size != sizes.end()) {
            add_resize(model, nodes, node, size->second);
            continue;
        }
        if (node.op == "Sum" && node.inputs.size() > 1) {
            add_sum(nodes, node);
            continue;
        }
        if (node.op == "MaxPool" && node.integer("ceil_mode").value_or(0) != 0 && sizes.contains(node.outputs[0])) {
            round_down(model, node, size->second);
        }
        if (node.op == "HardSwish" || (node.op == "HardSigmoid" && is_usual_hard_sigmoid(node))) {
            add_hard_activation(model, nodes, node);
            continue;
        }
        if (node.op == "Conv" && model.is_constant(node.inputs.at(1))) {
            onnx::Constant weights = model.constant(node.inputs[1]);
            const cv::Mat all(1, static_cast<int>(weights.data.size() / sizeof(float)), CV_32F, weights.data.data());
            if (weights.type == onnx::kFloat && cv::norm(all, cv::NORM_INF) >= exact_from) {
                add_exact_filter(model, nodes, node, std::move(weights));
                continue;
            }
        }
        nodes.push_back(node);
    }
    model.nodes = std::move(nodes);
}

}  // namespace etvr
