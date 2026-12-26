#include "trackers/fast_operators.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/core/hal/intrin.hpp>

#if defined(__MINGW32__) && !defined(_stdcall)
#define _stdcall __stdcall  // ONNX Runtime's header uses MSVC's spelling
#endif
#include <onnxruntime_cxx_api.h>

#include "trackers/winograd.hpp"

namespace etvr {
namespace {

using cv::v_float32x4;
constexpr int kLanes = 4;

// ONNX Runtime has a quick way for filters of one channel on x86 only. Elsewhere it copies every filter window out of the picture,
// which is more than half of a NEXT model's time
#if defined(__aarch64__) || defined(_M_ARM64)
constexpr bool kArm64 = true;
#else
constexpr bool kArm64 = false;
#endif
// Macs have matrix instructions that ONNX Runtime does the plain way with, only faster
#if defined(__APPLE__)
constexpr bool kFewerProducts = false;
#else
constexpr bool kFewerProducts = kArm64;
#endif

// The first count (1..4) numbers
void store_part(float* to, const v_float32x4& values, int count) {
    if (count == kLanes) return cv::v_store(to, values);
    float all[kLanes];
    cv::v_store(all, values);
    for (int i = 0; i < count; ++i) to[i] = all[i];
}

// Where the pixels of a filter lie, and how far apart rows are
struct Taps {
    std::vector<std::ptrdiff_t> offsets;  // of each filter value's first pixel
    std::ptrdiff_t row_step = 0;          // in the picture, for one output row
};

// Sums filter value * pixel for a tile of Rows x (4 * Vectors) output pixels. A CPU starts several of these sums before the
// first is done, so many at once cost little more than one
template <int Rows, int Vectors>
void filter_tile(const float* pixels, const Taps& taps, const float* filter, float bias, float* output, int width, int out_step) {
    v_float32x4 sums[Rows][Vectors];
    for (auto& row : sums) {
        for (v_float32x4& sum : row) sum = cv::v_setall_f32(bias);
    }
    for (size_t i = 0; i < taps.offsets.size(); ++i) {
        const v_float32x4 weight = cv::v_setall_f32(filter[i]);
        const float* from = pixels + taps.offsets[i];
        for (int row = 0; row < Rows; ++row) {
            for (int at = 0; at < Vectors; ++at) {
                sums[row][at] = cv::v_muladd(cv::v_load(from + row * taps.row_step + at * kLanes), weight, sums[row][at]);
            }
        }
    }
    for (int row = 0; row < Rows; ++row) {
        float* to = output + row * out_step;
        for (int at = 0; at < Vectors - 1; ++at) cv::v_store(to + at * kLanes, sums[row][at]);
        store_part(to + (Vectors - 1) * kLanes, sums[row][Vectors - 1], width - (Vectors - 1) * kLanes);
    }
}

template <int Rows>
void filter_rows(const float* pixels, const Taps& taps, const float* filter, float bias, float* output, int width) {
    int x = 0;
    for (; width - x > 4 * kLanes; x += 3 * kLanes) filter_tile<Rows, 3>(pixels + x, taps, filter, bias, output + x, 3 * kLanes, width);
    // The picture is padded enough to read whole vectors past its end
    const int rest = width - x;
    if (rest > 3 * kLanes) filter_tile<Rows, 4>(pixels + x, taps, filter, bias, output + x, rest, width);
    else if (rest > 2 * kLanes) filter_tile<Rows, 3>(pixels + x, taps, filter, bias, output + x, rest, width);
    else if (rest > kLanes) filter_tile<Rows, 2>(pixels + x, taps, filter, bias, output + x, rest, width);
    else if (rest > 0) filter_tile<Rows, 1>(pixels + x, taps, filter, bias, output + x, rest, width);
}

// Writes pixels 0, stride, 2 * stride.. to the first of to, 1, stride + 1.. to the second and so on
void deal_out(const float* from, int count, const std::vector<float*>& to) {
    const int stride = static_cast<int>(to.size());
    int x = 0;
    if (stride == 1) {
        for (; x <= count - kLanes; x += kLanes) cv::v_store(to[0] + x, cv::v_load(from + x));
    } else if (stride == 2) {
        for (; x <= count - 2 * kLanes; x += 2 * kLanes) {
            v_float32x4 even, odd;
            cv::v_load_deinterleave(from + x, even, odd);
            cv::v_store(to[0] + x / 2, even);
            cv::v_store(to[1] + x / 2, odd);
        }
    }
    for (; x < count; ++x) to[static_cast<size_t>(x % stride)][x / stride] = from[x];
}

// ---- The operators in ONNX Runtime ----

struct DepthwiseKernel {
    DepthwiseKernel(const OrtApi&, const OrtKernelInfo* info) {
        const Ort::ConstKernelInfo attributes(info);
        stride = static_cast<int>(attributes.GetAttribute<int64_t>("stride"));
        pad = static_cast<int>(attributes.GetAttribute<int64_t>("pad"));
    }
    void Compute(OrtKernelContext* context) {
        const Ort::KernelContext kernel(context);
        const Ort::ConstValue input = kernel.GetInput(0), filters = kernel.GetInput(1);
        const Ort::ConstValue bias = kernel.GetInputCount() > 2 ? kernel.GetInput(2) : Ort::ConstValue{nullptr};
        std::vector<int64_t> size = input.GetTensorTypeAndShapeInfo().GetShape();
        const auto filter_size = filters.GetTensorTypeAndShapeInfo().GetShape();
        const DepthwiseShape shape{static_cast<int>(size[2]), static_cast<int>(size[3]), static_cast<int>(filter_size[2]), stride, pad,
                                   size[1] == 1};
        const int64_t input_step = size[1] * size[2] * size[3];
        size[1] = filter_size[0];
        size[2] = shape.out_height();
        size[3] = shape.out_width();
        Ort::UnownedValue output = kernel.GetOutput(0, size);
        for (int64_t i = 0; i < size[0]; ++i) {
            depthwise_conv(shape, static_cast<int>(size[1]), input.GetTensorData<float>() + i * input_step, filters.GetTensorData<float>(),
                           bias ? bias.GetTensorData<float>() : nullptr,
                           output.GetTensorMutableData<float>() + i * size[1] * size[2] * size[3]);
        }
    }
    int stride, pad;
};

struct WinogradKernel {
    WinogradKernel(const OrtApi&, const OrtKernelInfo*) {}
    void Compute(OrtKernelContext* context) {
        const Ort::KernelContext kernel(context);
        const Ort::ConstValue input = kernel.GetInput(0), filters = kernel.GetInput(1), bias = kernel.GetInput(2);
        std::vector<int64_t> size = input.GetTensorTypeAndShapeInfo().GetShape();
        const int64_t input_step = size[1] * size[2] * size[3], inputs = size[1];
        size[1] = bias.GetTensorTypeAndShapeInfo().GetShape()[0];
        const WinogradShape shape{static_cast<int>(inputs), static_cast<int>(size[1]), static_cast<int>(size[2]), static_cast<int>(size[3])};
        Ort::UnownedValue output = kernel.GetOutput(0, size);
        for (int64_t i = 0; i < size[0]; ++i) {
            winograd_conv(shape, input.GetTensorData<float>() + i * input_step, filters.GetTensorData<float>(), bias.GetTensorData<float>(),
                          output.GetTensorMutableData<float>() + i * size[1] * size[2] * size[3]);
        }
    }
};

struct HardSwishKernel {
    HardSwishKernel(const OrtApi&, const OrtKernelInfo*) {}
    void Compute(OrtKernelContext* context) {
        const Ort::KernelContext kernel(context);
        const Ort::ConstValue input = kernel.GetInput(0);
        const auto info = input.GetTensorTypeAndShapeInfo();
        hard_swish(input.GetTensorData<float>(), kernel.GetOutput(0, info.GetShape()).GetTensorMutableData<float>(), info.GetElementCount());
    }
};

struct ChannelMeanKernel {
    ChannelMeanKernel(const OrtApi&, const OrtKernelInfo*) {}
    void Compute(OrtKernelContext* context) {
        const Ort::KernelContext kernel(context);
        const Ort::ConstValue input = kernel.GetInput(0);
        std::vector<int64_t> size = input.GetTensorTypeAndShapeInfo().GetShape();
        const auto channels = static_cast<size_t>(size[1]), pixels = static_cast<size_t>(size[2] * size[3]);
        size[1] = 1;
        float* output = kernel.GetOutput(0, size).GetTensorMutableData<float>();
        for (size_t i = 0; i < static_cast<size_t>(size[0]); ++i) {
            channel_mean(input.GetTensorData<float>() + i * channels * pixels, channels, pixels, output + i * pixels);
        }
    }
};

struct ResizeKernel {
    ResizeKernel(const OrtApi&, const OrtKernelInfo* info) {
        const Ort::ConstKernelInfo attributes(info);
        height = attributes.GetAttribute<int64_t>("height");
        width = attributes.GetAttribute<int64_t>("width");
    }
    void Compute(OrtKernelContext* context) {
        const Ort::KernelContext kernel(context);
        const Ort::ConstValue input = kernel.GetInput(0);
        const std::vector<int64_t> size = input.GetTensorTypeAndShapeInfo().GetShape();
        Ort::UnownedValue output = kernel.GetOutput(0, {size[0], size[1], height, width});
        const float* from = input.GetTensorData<float>();
        float* to = output.GetTensorMutableData<float>();
        for (int64_t i = 0; i < size[0] * size[1]; ++i, from += size[2] * size[3], to += height * width) {
            resize_linear(from, static_cast<int>(size[2]), static_cast<int>(size[3]), to, static_cast<int>(height), static_cast<int>(width));
        }
    }
    int64_t height, width;
};

template <class Op, class Kernel>
struct FloatOperator : Ort::CustomOpBase<Op, Kernel> {
    void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const { return new Kernel(api, info); }
    ONNXTensorElementDataType GetInputType(size_t) const { return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT; }
    size_t GetOutputTypeCount() const { return 1; }
    ONNXTensorElementDataType GetOutputType(size_t) const { return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT; }
};

struct DepthwiseOperator : FloatOperator<DepthwiseOperator, DepthwiseKernel> {
    const char* GetName() const { return "DepthwiseConv"; }
    size_t GetInputTypeCount() const { return 3; }
    OrtCustomOpInputOutputCharacteristic GetInputCharacteristic(size_t index) const {
        return index == 2 ? INPUT_OUTPUT_OPTIONAL : INPUT_OUTPUT_REQUIRED;
    }
};

struct WinogradOperator : FloatOperator<WinogradOperator, WinogradKernel> {
    const char* GetName() const { return "WinogradConv"; }
    size_t GetInputTypeCount() const { return 3; }
};

struct HardSwishOperator : FloatOperator<HardSwishOperator, HardSwishKernel> {
    const char* GetName() const { return "HardSwish"; }
    size_t GetInputTypeCount() const { return 1; }
};

struct ChannelMeanOperator : FloatOperator<ChannelMeanOperator, ChannelMeanKernel> {
    const char* GetName() const { return "ChannelMean"; }
    size_t GetInputTypeCount() const { return 1; }
};

struct ResizeOperator : FloatOperator<ResizeOperator, ResizeKernel> {
    const char* GetName() const { return "ResizeLinear"; }
    size_t GetInputTypeCount() const { return 1; }
};

// ---- Rewriting ----

std::optional<float> scalar(const onnx::Model& model, const std::string& tensor) {
    if (!model.is_constant(tensor)) return std::nullopt;
    const onnx::Constant value = model.constant(tensor);
    if (value.type != onnx::kFloat || value.data.size() != sizeof(float)) return std::nullopt;
    float number;
    std::memcpy(&number, value.data.data(), sizeof(number));
    return number;
}

bool all_equal(const std::vector<int64_t>& values, size_t count) {
    return values.size() == count && std::all_of(values.begin(), values.end(), [&](int64_t value) { return value == values[0]; });
}

// Our own operator for a convolution where every filter looks at one channel; false for all others. When that is the same one
// for all, ONNX Runtime is quicker with small filters
bool use_depthwise(onnx::Model& model, onnx::Node& node) {
    if (node.op != "Conv" || !model.is_constant(node.inputs.at(1))) return false;
    const onnx::Constant filters = model.constant(node.inputs[1]);
    const std::vector<int64_t> strides = node.integers("strides"), pads = node.integers("pads"), dilations = node.integers("dilations");
    const bool per_channel = !filters.shape.empty() && node.integer("group") == filters.shape[0];
    if (filters.type != onnx::kFloat || filters.shape.size() != 4 || filters.shape[1] != 1 || filters.shape[2] != filters.shape[3] ||
        filters.shape[2] < (per_channel ? 2 : 5) || filters.shape[0] < 2 || (!per_channel && node.integer("group").value_or(1) != 1) ||
        !all_equal(strides, 2) || !all_equal(pads, 4) || !(dilations.empty() || (all_equal(dilations, 2) && dilations[0] == 1))) {
        return false;
    }
    node.op = "DepthwiseConv";
    node.domain = kFastOperators;
    node.attributes.clear();
    model.set_integer(node, "stride", strides[0]);
    model.set_integer(node, "pad", pads[0]);
    return true;
}

// Our own operator for a 3 x 3 convolution of many channels; false for all others
bool use_winograd(onnx::Model& model, onnx::Node& node) {
    if (node.op != "Conv" || node.inputs.size() != 3 || !model.is_constant(node.inputs[1]) || !model.is_constant(node.inputs[2])) return false;
    const onnx::Constant filters = model.constant(node.inputs[1]);
    const std::vector<int64_t> strides = node.integers("strides"), dilations = node.integers("dilations");
    const auto ones = [](const std::vector<int64_t>& values) { return values.empty() || (all_equal(values, 2) && values[0] == 1); };
    if (filters.type != onnx::kFloat || filters.shape.size() != 4 || filters.shape[2] != 3 || filters.shape[3] != 3 ||
        filters.shape[1] < 16 || filters.shape[1] % 4 || filters.shape[0] % 8 || node.integer("group").value_or(1) != 1 || !ones(strides) ||
        !ones(dilations) || node.integers("pads") != std::vector<int64_t>(4, 1)) {
        return false;
    }
    std::vector<float> numbers(filters.data.size() / sizeof(float));
    std::memcpy(numbers.data(), filters.data.data(), filters.data.size());
    numbers = winograd_filters(static_cast<int>(filters.shape[1]), static_cast<int>(filters.shape[0]), numbers.data());
    const std::string name = node.outputs[0] + "_winograd";
    model.set_constant(name, {onnx::kFloat, {static_cast<int64_t>(numbers.size())},
                              std::string(reinterpret_cast<const char*>(numbers.data()), numbers.size() * sizeof(float))});
    node.op = "WinogradConv";
    node.domain = kFastOperators;
    node.inputs[1] = name;
    node.attributes.clear();
    return true;
}

// Finds and replaces groups of nodes. Those that lose their user are left out in the end
class Rewriter {
public:
    explicit Rewriter(onnx::Model& model) : model_(model) {
        for (size_t i = 0; i < model.nodes.size(); ++i) {
            for (const std::string& output : model.nodes[i].outputs) makers_.emplace(output, i);
            for (const std::string& input : model.nodes[i].inputs) ++users_[input];
        }
        for (const onnx::Value& output : model.outputs) ++users_[output.name];
    }

    // x * clip(x + 3, 0, 6) / 6, which ONNX Runtime takes several steps for
    void join_hard_swishes() {
        for (onnx::Node& node : model_.nodes) {
            if (node.op == "HardSwish") node.domain = kFastOperators;
            if (node.op != "Mul" || node.inputs.size() != 2) continue;
            for (size_t i = 0; i < 2; ++i) {
                const std::string x = node.inputs[i];
                const onnx::Node* divided = own(node.inputs[1 - i], "Div");
                if (!divided || scalar(model_, divided->inputs[1]) != 6.0f || !is_moved_clip(divided->inputs[0], x)) continue;
                node.op = "HardSwish";
                node.domain = kFastOperators;
                node.inputs = {x};
                break;
            }
        }
    }

    // The mean of the channels of pictures, which ONNX Runtime adds up pixel by pixel
    void use_channel_means() {
        for (onnx::Node& node : model_.nodes) {
            if (node.op != "ReduceMean" || node.inputs.size() != 1 || node.integer("keepdims").value_or(1) != 1 ||
                node.integers("axes") != std::vector<int64_t>{1} || !is_picture(node.inputs[0])) {
                continue;
            }
            node.op = "ChannelMean";
            node.domain = kFastOperators;
            node.attributes.clear();
        }
    }

    // x * a / b with two constants
    void join_factors() {
        for (onnx::Node& node : model_.nodes) {
            if (node.op != "Div") continue;
            const onnx::Node* product = own(node.inputs[0], "Mul");
            const auto divisor = scalar(model_, node.inputs[1]), factor = product ? scalar(model_, product->inputs[1]) : std::nullopt;
            if (!factor || !divisor) continue;
            const float both = *factor / *divisor;
            const std::string name = node.outputs[0] + "_factor";
            model_.set_constant(name, {onnx::kFloat, {}, std::string(reinterpret_cast<const char*>(&both), sizeof(both))});
            node.op = "Mul";
            node.inputs = {product->inputs[0], name};
        }
    }

    // A linear resize to a fixed size, which the model puts together from the size of its input
    void fix_resizes() {
        for (onnx::Node& node : model_.nodes) {
            if (node.op != "Resize" || node.inputs.size() != 4 || node.text("mode") != "linear" ||
                node.text("coordinate_transformation_mode") != "align_corners" || node.integer("antialias").value_or(0) != 0) {
                continue;
            }
            const onnx::Node* size = own(node.inputs[3], "Concat");
            const onnx::Node* batch = size && size->inputs.size() == 2 ? own(size->inputs[0], "Slice") : nullptr;
            const onnx::Node* shape = batch && batch->inputs.size() == 4 ? own(batch->inputs[0], "Shape") : nullptr;
            if (!shape || shape->inputs[0] != node.inputs[0] || model_.integers(batch->inputs[1]) != std::vector<int64_t>{0} ||
                model_.integers(batch->inputs[2]) != std::vector<int64_t>{2} || model_.integers(batch->inputs[3]) != std::vector<int64_t>{0}) {
                continue;
            }
            const std::vector<int64_t> target = model_.integers(size->inputs[1]);
            if (target.size() != 2) continue;
            node.op = "ResizeLinear";
            node.domain = kFastOperators;
            node.inputs = {node.inputs[0]};
            node.attributes.clear();
            model_.set_integer(node, "height", target[0]);
            model_.set_integer(node, "width", target[1]);
        }
    }

    // A sum over tensors that were stacked only for it
    void join_sums() {
        for (onnx::Node& node : model_.nodes) {
            if (node.op != "ReduceSum" || node.inputs.size() != 2 || node.integer("keepdims") != 0) continue;
            const onnx::Node* stack = own(node.inputs[0], "Concat");
            const std::vector<int64_t> axis = model_.integers(node.inputs[1]);
            if (!stack || axis.size() != 1 || stack->integer("axis") != axis[0]) continue;
            std::vector<std::string> parts;
            for (const std::string& input : stack->inputs) {
                const onnx::Node* part = own(input, "Unsqueeze");
                if (part && part->inputs.size() == 2 && model_.integers(part->inputs[1]) == axis) parts.push_back(part->inputs[0]);
            }
            if (parts.size() != stack->inputs.size()) continue;
            node.op = "Sum";
            node.inputs = std::move(parts);
            node.attributes.clear();
        }
    }

    void finish() { model_ = model_.cut(model_.inputs, model_.outputs); }

private:
    // The node that makes a tensor, when it is of this kind and nobody else needs the tensor
    const onnx::Node* own(const std::string& tensor, std::string_view op) const {
        const auto maker = makers_.find(tensor);
        if (maker == makers_.end() || users_.at(tensor) != 1) return nullptr;
        const onnx::Node& node = model_.nodes[maker->second];
        return node.op == op ? &node : nullptr;
    }
    // clip(x + 3, 0, 6)
    bool is_moved_clip(const std::string& tensor, const std::string& x) const {
        const onnx::Node* clipped = own(tensor, "Clip");
        const onnx::Node* moved = clipped && clipped->inputs.size() == 3 ? own(clipped->inputs[0], "Add") : nullptr;
        return moved && moved->inputs[0] == x && scalar(model_, moved->inputs[1]) == 3.0f && scalar(model_, clipped->inputs[1]) == 0.0f &&
               scalar(model_, clipped->inputs[2]) == 6.0f;
    }
    // An input with all four sizes, or a part or a scaled one of those
    bool is_picture(std::string tensor) const {
        for (auto maker = makers_.find(tensor); maker != makers_.end(); maker = makers_.find(tensor)) {
            const onnx::Node& node = model_.nodes[maker->second];
            if (node.op != "Slice" && node.op != "Cast" && node.op != "Div") return false;
            tensor = node.inputs[0];
        }
        return std::any_of(model_.inputs.begin(), model_.inputs.end(),
                           [&](const onnx::Value& input) { return input.name == tensor && input.shape.size() == 4; });
    }

    onnx::Model& model_;
    std::map<std::string, size_t> makers_;
    std::map<std::string, int> users_;
};

}  // namespace

void depthwise_conv(const DepthwiseShape& shape, int channels, const float* input, const float* filters, const float* bias, float* output) {
    const int kernel = shape.kernel, stride = shape.stride, pad = shape.pad;
    const int out_height = shape.out_height(), out_width = shape.out_width();
    // Each row of the padded picture as `stride` rows: pixels 0, stride, 2 * stride.., then 1, stride + 1.. A filter value's
    // pixels then lie side by side, whatever the stride is
    const std::ptrdiff_t part = (shape.width + 2 * pad + stride - 1) / stride + 3 * kLanes;
    const std::ptrdiff_t row_step = part * stride;
    std::vector<float> padded(static_cast<size_t>(row_step * (shape.height + 2 * pad)), 0.0f);
    Taps taps{{}, row_step * stride};
    for (int i = 0; i < kernel; ++i) {
        for (int j = 0; j < kernel; ++j) taps.offsets.push_back(i * row_step + j % stride * part + j / stride);
    }
    std::vector<float*> starts(static_cast<size_t>(stride));
    for (int channel = 0; channel < channels; ++channel) {
        const int unread = channel == 0 || !shape.same_input ? shape.height : 0;
        for (int y = 0; y < unread; ++y) {
            for (int i = 0; i < stride; ++i) {
                starts[static_cast<size_t>(i)] = padded.data() + (y + pad) * row_step + (i + pad) % stride * part + (i + pad) / stride;
            }
            deal_out(input, shape.width, starts);
            input += shape.width;
        }
        const float start = bias ? bias[channel] : 0.0f;
        const auto rows = [&]<int kRows>(int& y) {
            for (; y <= out_height - kRows; y += kRows) {
                filter_rows<kRows>(padded.data() + y * taps.row_step, taps, filters, start, output + y * out_width, out_width);
            }
        };
        int y = 0;
        rows.template operator()<4>(y);
        rows.template operator()<2>(y);
        rows.template operator()<1>(y);
        output += out_height * out_width;
        filters += kernel * kernel;
    }
}

void channel_mean(const float* input, size_t channels, size_t pixels, float* output) {
    const float share = 1.0f / static_cast<float>(channels);
    const v_float32x4 shares = cv::v_setall_f32(share), one = cv::v_setall_f32(1.0f);
    size_t i = 0;
    for (; i + 4 * kLanes <= pixels; i += 4 * kLanes) {
        v_float32x4 a = cv::v_setzero_f32(), b = a, c = a, d = a;
        for (size_t channel = 0; channel < channels; ++channel) {
            const float* from = input + channel * pixels + i;
            a = cv::v_muladd(cv::v_load(from), one, a);
            b = cv::v_muladd(cv::v_load(from + kLanes), one, b);
            c = cv::v_muladd(cv::v_load(from + 2 * kLanes), one, c);
            d = cv::v_muladd(cv::v_load(from + 3 * kLanes), one, d);
        }
        const v_float32x4 zero = cv::v_setzero_f32();
        cv::v_store(output + i, cv::v_muladd(a, shares, zero));
        cv::v_store(output + i + kLanes, cv::v_muladd(b, shares, zero));
        cv::v_store(output + i + 2 * kLanes, cv::v_muladd(c, shares, zero));
        cv::v_store(output + i + 3 * kLanes, cv::v_muladd(d, shares, zero));
    }
    for (; i < pixels; ++i) {
        float sum = 0.0f;
        for (size_t channel = 0; channel < channels; ++channel) sum += input[channel * pixels + i];
        output[i] = sum * share;
    }
}

void hard_swish(const float* input, float* output, size_t count) {
    const v_float32x4 zero = cv::v_setzero_f32(), one = cv::v_setall_f32(1.0f), three = cv::v_setall_f32(3.0f);
    const v_float32x4 six = cv::v_setall_f32(6.0f), sixth = cv::v_setall_f32(1.0f / 6.0f);
    size_t i = 0;
    for (; i + kLanes <= count; i += kLanes) {
        const v_float32x4 x = cv::v_load(input + i);
        // Older OpenCV versions add and multiply with operators, newer ones with functions, but all have v_muladd
        const v_float32x4 gate = cv::v_min(cv::v_max(cv::v_muladd(x, one, three), zero), six);
        cv::v_store(output + i, cv::v_muladd(cv::v_muladd(x, gate, zero), sixth, zero));
    }
    for (; i < count; ++i) output[i] = input[i] * std::clamp(input[i] + 3.0f, 0.0f, 6.0f) * (1.0f / 6.0f);
}

void resize_linear(const float* input, int height, int width, float* output, int out_height, int out_width) {
    // The two source pixels of a target pixel, and the share of the second one
    struct Between {
        int first = 0, second = 0;
        float share = 0.0f;
    };
    const auto between = [](int target, int out_size, int size) {
        const float at = out_size == 1 ? 0.0f : static_cast<float>(target) * static_cast<float>(size - 1) / static_cast<float>(out_size - 1);
        const int first = std::min(static_cast<int>(at), size - 1);
        return Between{first, std::min(first + 1, size - 1), at - static_cast<float>(first)};
    };
    std::vector<Between> columns;
    columns.reserve(static_cast<size_t>(out_width));
    for (int x = 0; x < out_width; ++x) columns.push_back(between(x, out_width, width));
    // Every source row at the target's width, then between two of those
    std::vector<float> wide(static_cast<size_t>(height) * out_width);
    for (int y = 0; y < height; ++y) {
        const float* from = input + y * width;
        float* to = wide.data() + y * out_width;
        for (int x = 0; x < out_width; ++x) {
            const Between& at = columns[static_cast<size_t>(x)];
            to[x] = from[at.first] * (1.0f - at.share) + from[at.second] * at.share;
        }
    }
    for (int y = 0; y < out_height; ++y) {
        const Between at = between(y, out_height, height);
        const float *above = wide.data() + at.first * out_width, *below = wide.data() + at.second * out_width;
        float* to = output + y * out_width;
        for (int x = 0; x < out_width; ++x) to[x] = above[x] * (1.0f - at.share) + below[x] * at.share;
    }
}

void add_fast_operators(Ort::SessionOptions& options) {
    // Never destroyed: sessions keep using them
    static const DepthwiseOperator* depthwise = new DepthwiseOperator;
    static const WinogradOperator* winograd = new WinogradOperator;
    static const HardSwishOperator* hard_swishes = new HardSwishOperator;
    static const ChannelMeanOperator* means = new ChannelMeanOperator;
    static const ResizeOperator* resizes = new ResizeOperator;
    static const OrtCustomOpDomain* domain = [] {
        Ort::CustomOpDomain made(kFastOperators);
        made.Add(depthwise);
        made.Add(winograd);
        made.Add(hard_swishes);
        made.Add(means);
        made.Add(resizes);
        return made.release();
    }();
    options.Add(const_cast<OrtCustomOpDomain*>(domain));
}

void join_operators(onnx::Model& model) {
    Rewriter rewriter(model);
    rewriter.join_factors();
    rewriter.fix_resizes();
    rewriter.join_sums();
    rewriter.finish();
}

void prepare_for_cpu(onnx::Model& model) {
    if (model.has_halves()) return;  // the operators are for float32
    for (onnx::Node& node : model.nodes) {
        if (kArm64 && use_depthwise(model, node)) continue;
        if (kFewerProducts) use_winograd(model, node);
    }
    join_operators(model);
    Rewriter rewriter(model);
    rewriter.join_hard_swishes();
    rewriter.use_channel_means();
    rewriter.finish();
    model.add_domain(kFastOperators);
}

}  // namespace etvr
