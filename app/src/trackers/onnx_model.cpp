#include "trackers/onnx_model.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <set>
#include <stdexcept>
#include <utility>

#include <opencv2/core.hpp>

namespace etvr::onnx {
namespace {

// One field of a protobuf message
struct Field {
    uint32_t number = 0;
    uint32_t wire = 0;
    uint64_t value = 0;      // of a number
    std::string_view bytes;  // of anything else
};
constexpr uint32_t kNumber = 0, kFixed64 = 1, kBytes = 2, kFixed32 = 5;

// The field numbers of onnx.proto
namespace model { constexpr uint32_t kGraph = 7, kOperators = 8; }
namespace graph { constexpr uint32_t kNode = 1, kConstant = 5, kInput = 11, kOutput = 12; }
namespace node { constexpr uint32_t kInput = 1, kOutput = 2, kOp = 4, kAttribute = 5, kDomain = 7; }
namespace attribute { constexpr uint32_t kName = 1, kFloat = 2, kInt = 3, kText = 4, kTensor = 5, kGraph = 6, kInts = 8, kGraphs = 11, kType = 20; }
namespace tensor { constexpr uint32_t kDims = 1, kType = 2, kName = 8, kRaw = 9, kLocation = 14; }

[[noreturn]] void fail(const std::string& why) { throw std::runtime_error("The ONNX model can't be taken apart: " + why); }

class Reader {
public:
    explicit Reader(std::string_view bytes) : bytes_(bytes) {}

    std::optional<Field> next() {
        if (bytes_.empty()) return std::nullopt;
        const uint64_t key = varint();
        Field field{static_cast<uint32_t>(key >> 3), static_cast<uint32_t>(key & 7), 0, {}};
        switch (field.wire) {
            case kNumber: field.value = varint(); break;
            case kBytes: field.bytes = take(varint()); break;
            case kFixed32: field.bytes = take(4); break;
            case kFixed64: field.bytes = take(8); break;
            default: fail("unknown field");
        }
        return field;
    }
    uint64_t varint() {
        uint64_t value = 0;
        for (int shift = 0; shift < 64 && !bytes_.empty(); shift += 7) {
            const auto byte = static_cast<unsigned char>(bytes_.front());
            bytes_.remove_prefix(1);
            value |= static_cast<uint64_t>(byte & 127) << shift;
            if (byte < 128) return value;
        }
        fail("the file ends early");
    }
    bool done() const { return bytes_.empty(); }

private:
    std::string_view take(uint64_t size) {
        if (size > bytes_.size()) fail("the file ends early");
        const std::string_view taken = bytes_.substr(0, static_cast<size_t>(size));
        bytes_.remove_prefix(static_cast<size_t>(size));
        return taken;
    }
    std::string_view bytes_;
};

void put_varint(std::string& out, uint64_t value) {
    for (; value > 127; value >>= 7) out.push_back(static_cast<char>((value & 127) | 128));
    out.push_back(static_cast<char>(value));
}
void put(std::string& out, uint32_t number, uint64_t value) {
    put_varint(out, uint64_t{number} << 3 | kNumber);
    put_varint(out, value);
}
void put(std::string& out, uint32_t number, std::string_view bytes, uint32_t wire = kBytes) {
    put_varint(out, uint64_t{number} << 3 | wire);
    if (wire == kBytes) put_varint(out, bytes.size());
    out.append(bytes);
}
void put(std::string& out, const Field& field) {
    if (field.wire == kNumber) {
        put(out, field.number, field.value);
    } else {
        put(out, field.number, field.bytes, field.wire);
    }
}

std::optional<Field> find(std::string_view message, uint32_t number) {
    Reader reader(message);
    while (const auto field = reader.next()) {
        if (field->number == number) return field;
    }
    return std::nullopt;
}

// Of a repeated number, in either of its two spellings
void read_numbers(const Field& field, std::vector<int64_t>& to) {
    if (field.wire == kNumber) {
        to.push_back(static_cast<int64_t>(field.value));
        return;
    }
    for (Reader reader(field.bytes); !reader.done();) to.push_back(static_cast<int64_t>(reader.varint()));
}

Node read_node(std::string_view bytes) {
    Node result;
    Reader reader(bytes);
    while (const auto field = reader.next()) {
        if (field->number == node::kInput) result.inputs.emplace_back(field->bytes);
        if (field->number == node::kOutput) result.outputs.emplace_back(field->bytes);
        if (field->number == node::kOp) result.op = field->bytes;
        if (field->number == node::kDomain && !field->bytes.empty() && field->bytes != "ai.onnx") fail("an operator of another domain");
        if (field->number == node::kAttribute) {
            const auto name = find(field->bytes, attribute::kName);
            if (!name) fail("an attribute without a name");
            if (find(field->bytes, attribute::kGraph) || find(field->bytes, attribute::kGraphs)) fail("a graph inside of the graph");
            result.attributes.emplace(name->bytes, field->bytes);
        }
    }
    return result;
}

std::string write_node(const Node& from) {
    std::string out;
    for (const std::string& name : from.inputs) put(out, node::kInput, name);
    for (const std::string& name : from.outputs) put(out, node::kOutput, name);
    put(out, node::kOp, from.op);
    for (const auto& [name, bytes] : from.attributes) put(out, node::kAttribute, bytes);
    if (!from.domain.empty()) put(out, node::kDomain, from.domain);
    return out;
}

// Value: name 1, type 2. Type: tensor 1. Tensor type: number type 1, shape 2. Shape: dimension 1. Dimension: size 1, name 2
Value read_value(std::string_view bytes) {
    Value value;
    if (const auto name = find(bytes, 1)) value.name = name->bytes;
    const auto type = find(bytes, 2);
    const auto tensor_type = type ? find(type->bytes, 1) : std::nullopt;
    if (!tensor_type) fail("an input or output is no tensor");
    if (const auto element = find(tensor_type->bytes, 1)) value.type = static_cast<int>(element->value);
    if (const auto shape = find(tensor_type->bytes, 2)) {
        Reader reader(shape->bytes);
        while (const auto dimension = reader.next()) {
            const auto size = find(dimension->bytes, 1);
            value.shape.push_back(size ? static_cast<int64_t>(size->value) : -1);
        }
    }
    return value;
}

std::string write_value(const Value& value) {
    std::string shape;
    for (const int64_t size : value.shape) {
        std::string dimension;
        if (size >= 0) put(dimension, 1, static_cast<uint64_t>(size));
        put(shape, 1, dimension);
    }
    std::string tensor_type, type, out;
    put(tensor_type, 1, static_cast<uint64_t>(value.type));
    if (!value.shape.empty()) put(tensor_type, 2, shape);
    put(type, 1, tensor_type);
    put(out, 1, value.name);
    put(out, 2, type);
    return out;
}

Constant read_constant(std::string_view bytes) {
    Constant value;
    bool raw = false;
    Reader reader(bytes);
    while (const auto field = reader.next()) {
        if (field->number == tensor::kDims) read_numbers(*field, value.shape);
        if (field->number == tensor::kType) value.type = static_cast<int>(field->value);
        if (field->number == tensor::kLocation && field->value != 0) fail("its numbers are in another file");
        if (field->number == tensor::kRaw) {
            value.data = field->bytes;
            raw = true;
        }
    }
    if (!raw) fail("numbers in an unusual form");
    return value;
}

std::string write_constant(const std::string& name, const Constant& value) {
    std::string out;
    out.reserve(value.data.size() + 64);
    for (const int64_t size : value.shape) put(out, tensor::kDims, static_cast<uint64_t>(size));
    put(out, tensor::kType, static_cast<uint64_t>(value.type));
    put(out, tensor::kName, name);
    put(out, tensor::kRaw, value.data);
    return out;
}

Constant to_float32(const Constant& half) {
    Constant result{kFloat, half.shape, std::string(half.data.size() * 2, '\0')};
    const int count = static_cast<int>(half.data.size() / 2);
    if (count == 0) return result;
    const cv::Mat from(1, count, CV_16F, const_cast<char*>(half.data.data()));
    cv::Mat to(1, count, CV_32F, result.data.data());
    from.convertTo(to, CV_32F);
    return result;
}

bool is_half(std::string_view encoded_tensor) {
    const auto type = find(encoded_tensor, tensor::kType);
    return type && type->value == kFloat16;
}

}  // namespace

std::optional<int64_t> Node::integer(std::string_view name) const {
    const auto found = attributes.find(name);
    const auto value = found == attributes.end() ? std::nullopt : find(found->second, attribute::kInt);
    return value ? std::optional(static_cast<int64_t>(value->value)) : std::nullopt;
}

std::optional<float> Node::number(std::string_view name) const {
    const auto found = attributes.find(name);
    const auto value = found == attributes.end() ? std::nullopt : find(found->second, attribute::kFloat);
    if (!value) return std::nullopt;
    float result;
    std::memcpy(&result, value->bytes.data(), sizeof(result));
    return result;
}

std::string_view Node::text(std::string_view name) const {
    const auto found = attributes.find(name);
    const auto value = found == attributes.end() ? std::nullopt : find(found->second, attribute::kText);
    return value ? value->bytes : std::string_view{};
}

std::vector<int64_t> Node::integers(std::string_view name) const {
    std::vector<int64_t> result;
    const auto found = attributes.find(name);
    if (found == attributes.end()) return result;
    Reader reader(found->second);
    while (const auto field = reader.next()) {
        if (field->number == attribute::kInts) read_numbers(*field, result);
    }
    return result;
}

Model::Model(std::string file) {
    Reader reader(keep(std::move(file)));
    std::string_view graph_bytes;
    while (const auto field = reader.next()) {
        if (field->number == model::kGraph) {
            graph_bytes = field->bytes;
        } else {
            put(rest_, *field);
        }
    }
    if (graph_bytes.empty()) fail("it has no graph");
    Reader graph_reader(graph_bytes);
    while (const auto field = graph_reader.next()) {
        if (field->number == graph::kNode) nodes.push_back(read_node(field->bytes));
        if (field->number == graph::kInput) inputs.push_back(read_value(field->bytes));
        if (field->number == graph::kOutput) outputs.push_back(read_value(field->bytes));
        if (field->number == graph::kConstant) {
            const auto name = find(field->bytes, tensor::kName);
            if (!name) fail("a constant without a name");
            constants_.emplace(name->bytes, field->bytes);
        }
    }
    // Old files name their constants among the inputs too
    std::erase_if(inputs, [&](const Value& input) { return is_constant(input.name); });
}

Model Model::read(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (!stream || error) fail("no such file");
    std::string bytes(static_cast<size_t>(size), '\0');
    if (!stream.read(bytes.data(), static_cast<std::streamsize>(size))) fail("the file can't be read");
    return Model(std::move(bytes));
}

const Node* Model::maker(std::string_view tensor) const {
    const auto found = std::find_if(nodes.begin(), nodes.end(), [&](const Node& candidate) {
        return std::find(candidate.outputs.begin(), candidate.outputs.end(), tensor) != candidate.outputs.end();
    });
    return found == nodes.end() ? nullptr : &*found;
}

Constant Model::constant(std::string_view tensor) const {
    const auto found = constants_.find(tensor);
    if (found == constants_.end()) fail(std::string(tensor) + " is no constant");
    return read_constant(found->second);
}

std::vector<int64_t> Model::integers(std::string_view tensor) const {
    const Constant value = is_constant(tensor) ? constant(tensor) : Constant();
    std::vector<int64_t> numbers(value.type == kInt64 ? value.data.size() / sizeof(int64_t) : 0);
    std::memcpy(numbers.data(), value.data.data(), numbers.size() * sizeof(int64_t));
    return numbers;
}

std::vector<std::string> Model::constants() const {
    std::vector<std::string> names;
    for (const auto& [name, bytes] : constants_) names.push_back(name);
    return names;
}

void Model::set_constant(const std::string& tensor, const Constant& value) { constants_[tensor] = keep(write_constant(tensor, value)); }

void Model::set_integer(Node& node, const std::string& name, int64_t value) {
    std::string out;
    put(out, attribute::kName, name);
    put(out, attribute::kInt, static_cast<uint64_t>(value));
    put(out, attribute::kType, uint64_t{2});
    node.attributes[name] = keep(std::move(out));
}

void Model::set_integers(Node& node, const std::string& name, const std::vector<int64_t>& values) {
    std::string out;
    put(out, attribute::kName, name);
    for (const int64_t value : values) put(out, attribute::kInts, static_cast<uint64_t>(value));
    put(out, attribute::kType, uint64_t{7});
    node.attributes[name] = keep(std::move(out));
}

void Model::add_domain(std::string_view domain) {
    std::string set;  // domain 1, version 2
    put(set, 1, domain);
    put(set, 2, uint64_t{1});
    put(rest_, model::kOperators, set);
}

void Model::replace_input(std::string_view tensor, const std::string& other) {
    for (Node& user : nodes) std::replace(user.inputs.begin(), user.inputs.end(), std::string(tensor), other);
}

bool Model::has_halves() const {
    return std::any_of(constants_.begin(), constants_.end(), [](const auto& constant) { return is_half(constant.second); }) ||
           std::any_of(inputs.begin(), inputs.end(), [](const Value& input) { return input.type == kFloat16; });
}

void Model::use_float32() {
    for (const std::string& name : constants()) {
        if (is_half(constants_.at(name))) set_constant(name, to_float32(constant(name)));
    }
    for (Node& changed : nodes) {
        for (auto& [name, bytes] : changed.attributes) {
            const auto value = find(bytes, attribute::kTensor);
            const bool half_tensor = value && is_half(value->bytes);
            const bool half_cast = changed.op == "Cast" && name == "to" && changed.integer("to") == kFloat16;
            if (!half_tensor && !half_cast) continue;
            std::string out;
            Reader reader(bytes);
            while (auto field = reader.next()) {
                if (half_tensor && field->number == attribute::kTensor) {
                    put(out, attribute::kTensor, write_constant("", to_float32(read_constant(field->bytes))));
                    continue;
                }
                if (half_cast && field->number == attribute::kInt) field->value = kFloat;
                put(out, *field);
            }
            bytes = keep(std::move(out));
        }
    }
    for (auto* values : {&inputs, &outputs}) {
        for (Value& value : *values) value.type = value.type == kFloat16 ? kFloat : value.type;
    }
}

std::vector<size_t> Model::needed(const std::vector<std::string>& wanted, const std::vector<std::string>& stop) const {
    std::map<std::string_view, size_t> makers;
    for (size_t i = 0; i < nodes.size(); ++i) {
        for (const std::string& output : nodes[i].outputs) makers.emplace(output, i);
    }
    const std::set<std::string_view> given(stop.begin(), stop.end());
    std::set<size_t> found;
    std::vector<std::string_view> open(wanted.begin(), wanted.end());
    while (!open.empty()) {
        const std::string_view tensor = open.back();
        open.pop_back();
        const auto made_by = makers.find(tensor);
        if (given.contains(tensor) || made_by == makers.end() || !found.insert(made_by->second).second) continue;
        for (const std::string& input : nodes[made_by->second].inputs) open.push_back(input);
    }
    return {found.begin(), found.end()};
}

Model Model::cut(std::vector<Value> part_inputs, std::vector<Value> part_outputs) const {
    const auto names = [](const std::vector<Value>& values) {
        std::vector<std::string> result;
        for (const Value& value : values) result.push_back(value.name);
        return result;
    };
    Model part = *this;
    part.nodes.clear();
    part.constants_.clear();
    std::set<std::string_view> known{""};
    for (const Value& input : part_inputs) known.insert(input.name);
    for (const size_t index : needed(names(part_outputs), names(part_inputs))) {
        const Node& taken = nodes[index];
        for (const std::string& input : taken.inputs) {
            if (known.contains(input)) continue;
            const auto constant = constants_.find(input);
            if (constant == constants_.end()) fail(input + " is made outside of the part");
            part.constants_.insert(*constant);
            known.insert(input);
        }
        known.insert(taken.outputs.begin(), taken.outputs.end());
        part.nodes.push_back(taken);
    }
    for (const Value& output : part_outputs) {
        if (!known.contains(output.name)) fail("nothing makes " + output.name);
    }
    part.inputs = std::move(part_inputs);
    part.outputs = std::move(part_outputs);
    return part;
}

std::string Model::file() const {
    std::set<std::string_view> used;
    for (const Node& written : nodes) used.insert(written.inputs.begin(), written.inputs.end());
    for (const Value& output : outputs) used.insert(output.name);
    size_t size = 0;
    for (const auto& [name, bytes] : constants_) size += used.contains(name) ? bytes.size() + 16 : 0;
    std::string graph_bytes;
    graph_bytes.reserve(size + nodes.size() * 256);
    for (const Node& written : nodes) put(graph_bytes, graph::kNode, write_node(written));
    put(graph_bytes, 2, "part");  // a graph must have a name
    for (const auto& [name, bytes] : constants_) {
        if (used.contains(name)) put(graph_bytes, graph::kConstant, bytes);
    }
    for (const Value& input : inputs) put(graph_bytes, graph::kInput, write_value(input));
    for (const Value& output : outputs) put(graph_bytes, graph::kOutput, write_value(output));
    std::string out;
    out.reserve(rest_.size() + graph_bytes.size() + 16);
    out = rest_;
    put(out, model::kGraph, graph_bytes);
    return out;
}

std::string_view Model::keep(std::string bytes) {
    memory_.push_back(std::make_shared<const std::string>(std::move(bytes)));
    return *memory_.back();
}

}  // namespace etvr::onnx
