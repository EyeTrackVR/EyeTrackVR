#include "osc/params.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <utility>

namespace etvr::vrcft {
namespace {

bool is_digit(char c) { return c >= '0' && c <= '9'; }

bool ends_with(std::string_view text, std::string_view end) {
    return text.size() >= end.size() && text.substr(text.size() - end.size()) == end;
}

std::string_view without_digits(std::string_view text) {
    while (!text.empty() && is_digit(text.back())) text.remove_suffix(1);
    return text;
}

// The bit a parameter named "<name><weight>" stands for; nullopt when the weight is not a power of two
std::optional<int> bit_shift(std::string_view name) {
    uint64_t weight = 0;
    for (const char c : name.substr(without_digits(name).size())) {
        const auto digit = static_cast<uint64_t>(c - '0');
        if (weight > (UINT64_MAX - digit) / 10) return std::nullopt;
        weight = weight * 10 + digit;
    }
    if (weight == 0 || (weight & (weight - 1))) return std::nullopt;
    int shift = 0;
    while (weight >>= 1) ++shift;
    return shift;
}

}  // namespace

OutputSlot::OutputSlot(Kind kind, std::string address) : kind_(kind), address_(std::move(address)) {}

OutputSlot OutputSlot::make_float(std::string address) { return {Kind::Float, std::move(address)}; }
OutputSlot OutputSlot::make_bool(std::string address, double threshold) {
    OutputSlot slot(Kind::Bool, std::move(address));
    slot.threshold_ = threshold;
    return slot;
}
OutputSlot OutputSlot::make_bit(std::string address, int shift, int bit_count, bool has_negative) {
    OutputSlot slot(Kind::Bit, std::move(address));
    slot.shift_ = shift;
    slot.bit_count_ = bit_count;
    slot.has_negative_ = has_negative;
    return slot;
}
OutputSlot OutputSlot::make_negative(std::string address) { return {Kind::Negative, std::move(address)}; }
OutputSlot OutputSlot::make_raw_bool(std::string address) { return {Kind::RawBool, std::move(address)}; }

double OutputSlot::wire(double value) const {
    switch (kind_) {
        case Kind::Float: return value;
        case Kind::Bool: return value < threshold_;
        case Kind::Negative: return value < 0;
        case Kind::RawBool: return value != 0;
        case Kind::Bit: break;
    }
    // VRCFT's BinaryBaseParameter.ProcessBinary
    if (!std::isfinite(value) || (!has_negative_ && value < 0)) return 0;
    value = std::fabs(value);
    if (value > 0.99999) return 1;
    return static_cast<double>(static_cast<uint64_t>(std::ldexp(value, bit_count_)) >> shift_ & 1);
}

OscArg OutputSlot::argument(double wire) const {
    if (kind_ == Kind::Float) return wire;
    return wire != 0;
}

OscArg OutputSlot::encode(double value) const { return argument(wire(value)); }

std::optional<OscArg> OutputSlot::update(double value) {
    if (!std::isfinite(value)) return std::nullopt;
    const double encoded = wire(value);
    if (last_ == encoded) return std::nullopt;
    last_ = encoded;
    return argument(encoded);
}

bool address_matches(std::string_view address, std::string_view name) {
    if (address == name) return true;
    if (!ends_with(address, name)) return false;
    address.remove_suffix(name.size());
    if (address.empty() || address.back() != '/') return false;
    address.remove_suffix(1);
    // ".../v2" + "/JawOpen" is another parameter than the v1 "JawOpen"
    const size_t size = address.size();
    return !(size >= 2 && address[size - 2] == 'v' && is_digit(address[size - 1]));
}

std::vector<OutputSlot> resolve_slots(std::string_view name, const std::vector<AvatarParameter>& parameters, double bool_threshold) {
    std::vector<OutputSlot> slots;
    std::map<int, const AvatarParameter*> bits;
    const AvatarParameter* negative = nullptr;
    const std::string negative_name = std::string(name) + "Negative";
    for (const AvatarParameter& p : parameters) {
        if (address_matches(p.address, name)) {
            if (p.type == ParamType::Float) slots.push_back(OutputSlot::make_float(p.address));
            if (p.type == ParamType::Bool) slots.push_back(OutputSlot::make_bool(p.address, bool_threshold));
        }
        if (p.type != ParamType::Bool) continue;
        const std::string_view stem = without_digits(p.address);
        if (stem.size() < p.address.size() && address_matches(stem, name)) {
            if (const std::optional<int> shift = bit_shift(p.name)) bits.try_emplace(*shift, &p);
        }
        if (!negative && address_matches(p.address, negative_name)) negative = &p;
    }
    for (const auto& [shift, p] : bits) {
        slots.push_back(OutputSlot::make_bit(p->address, shift, static_cast<int>(bits.size()), negative != nullptr));
    }
    if (negative) slots.push_back(OutputSlot::make_negative(negative->address));
    return slots;
}

std::vector<OutputSlot> resolve_bool_slots(std::string_view name, const std::vector<AvatarParameter>& parameters) {
    std::vector<OutputSlot> slots;
    for (const AvatarParameter& p : parameters) {
        if (p.type == ParamType::Bool && address_matches(p.address, name)) slots.push_back(OutputSlot::make_raw_bool(p.address));
    }
    return slots;
}

}  // namespace etvr::vrcft
