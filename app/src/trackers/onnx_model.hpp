// Takes .onnx files apart, for models that run faster in parts. Knows only the few fields of the format it needs and keeps
// all others as they are. A model it cannot follow is an error, and the caller then runs the file as a whole
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace etvr::onnx {

// Number types, as the format counts them
inline constexpr int kFloat = 1, kInt64 = 7, kFloat16 = 10;

struct Node {
    std::string op;
    std::vector<std::string> inputs;  // tensor names; empty for one that is left out
    std::vector<std::string> outputs;
    std::map<std::string, std::string_view, std::less<>> attributes;  // by name, encoded
    std::string domain;                                               // empty for the standard operators

    std::optional<int64_t> integer(std::string_view attribute) const;
    std::optional<float> number(std::string_view attribute) const;
    std::vector<int64_t> integers(std::string_view attribute) const;
    std::string_view text(std::string_view attribute) const;
};

// An input or output of a model
struct Value {
    std::string name;
    int type = kFloat;
    std::vector<int64_t> shape;  // -1 for a dynamic dimension; empty: not known
};

struct Constant {
    int type = kFloat;
    std::vector<int64_t> shape;
    std::string data;  // the numbers as they are in memory
};

// All methods throw std::runtime_error for what they cannot read. Copies are cheap: they share the numbers
class Model {
public:
    explicit Model(std::string file);
    static Model read(const std::filesystem::path& path);

    std::vector<Node> nodes;  // every node comes after those it needs
    std::vector<Value> inputs;
    std::vector<Value> outputs;

    // The node that makes a tensor, nullptr for constants and inputs
    const Node* maker(std::string_view tensor) const;
    bool is_constant(std::string_view tensor) const { return constants_.contains(tensor); }
    Constant constant(std::string_view tensor) const;
    std::vector<int64_t> integers(std::string_view tensor) const;  // of a constant; empty for anything else
    std::vector<std::string> constants() const;                    // names
    void set_constant(const std::string& tensor, const Constant& value);
    void set_integer(Node& node, const std::string& attribute, int64_t value);
    void set_integers(Node& node, const std::string& attribute, const std::vector<int64_t>& values);
    // Allows operators of our own
    void add_domain(std::string_view domain);
    // Every node that takes one tensor then takes the other
    void replace_input(std::string_view tensor, const std::string& other);

    bool has_halves() const;
    // Turns the model into one of float32 only
    void use_float32();

    // The indices of the nodes that wanted need, in order. What is in stop counts as given
    std::vector<size_t> needed(const std::vector<std::string>& wanted, const std::vector<std::string>& stop = {}) const;
    // The part of the model between these inputs and outputs, with its metadata
    Model cut(std::vector<Value> part_inputs, std::vector<Value> part_outputs) const;

    // The content of an .onnx file, without the constants that nothing uses
    std::string file() const;

private:
    std::string_view keep(std::string bytes);

    std::map<std::string, std::string_view, std::less<>> constants_;  // encoded
    std::string rest_;                                                // the fields around the graph, encoded
    std::vector<std::shared_ptr<const std::string>> memory_;          // what the views show
};

}  // namespace etvr::onnx
