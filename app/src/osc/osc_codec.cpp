#include "osc/osc_codec.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <type_traits>

namespace etvr {

std::optional<bool> single_bool(const OscArgs& args) {
    const bool* value = args.size() == 1 ? std::get_if<bool>(&args[0]) : nullptr;
    return value ? std::optional<bool>(*value) : std::nullopt;
}

std::optional<std::string> single_string(const OscArgs& args) {
    const std::string* value = args.size() == 1 ? std::get_if<std::string>(&args[0]) : nullptr;
    return value ? std::optional<std::string>(*value) : std::nullopt;
}

bool all_finite(const OscArgs& args) {
    for (const OscArg& arg : args) {
        const double* value = std::get_if<double>(&arg);
        if (value && !std::isfinite(*value)) return false;
    }
    return true;
}

namespace osc {
namespace {

constexpr std::string_view kBundleHeader("#bundle\0\0\0\0\0\0\0\0\1", 16);  // with the time tag "immediately"
constexpr size_t kBundleNameSize = 8;
constexpr int kMaxBundleDepth = 256;

void append_u32(std::string& out, uint32_t value) {
    const char bytes[4] = {static_cast<char>(value >> 24), static_cast<char>(value >> 16), static_cast<char>(value >> 8),
                           static_cast<char>(value)};
    out.append(bytes, 4);
}

// Zeros until size bytes from start are a multiple of 4
void pad(std::string& out, size_t start) { out.append((4 - (out.size() - start) % 4) % 4, '\0'); }

void append_string(std::string& out, std::string_view text) {
    const size_t start = out.size();
    out.append(text);
    out.push_back('\0');
    pad(out, start);
}

void append_float(std::string& out, double value) {
    const float narrow = static_cast<float>(value);
    if (std::isinf(narrow) && !std::isinf(value)) throw std::out_of_range("float too large to pack with f format");
    uint32_t bits;
    std::memcpy(&bits, &narrow, sizeof(bits));
    append_u32(out, bits);
}

char type_tag(const OscArg& arg) {
    switch (arg.index()) {
        case 0: return std::get<bool>(arg) ? 'T' : 'F';
        case 1: return 'i';
        case 2: return 'f';
        case 3: return 's';
        default: return 'b';
    }
}

void append_args(std::string& out, const OscArgs& args) {
    const size_t tags = out.size();
    out.push_back(',');
    for (const OscArg& arg : args) out.push_back(type_tag(arg));
    out.push_back('\0');
    pad(out, tags);
    for (const OscArg& arg : args) {
        std::visit(
            [&out](const auto& value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, int32_t>) {
                    append_u32(out, static_cast<uint32_t>(value));
                } else if constexpr (std::is_same_v<T, double>) {
                    append_float(out, value);
                } else if constexpr (std::is_same_v<T, std::string>) {
                    append_string(out, value);
                } else if constexpr (std::is_same_v<T, OscBytes>) {
                    append_u32(out, static_cast<uint32_t>(value.size()));
                    const size_t start = out.size();
                    out.append(value.begin(), value.end());
                    pad(out, start);
                }
            },
            arg);
    }
}

// Reads one message or bundle. Every getter returns false at the end of the data
class Reader {
public:
    explicit Reader(std::string_view data) : data_(data) {}

    bool string(std::string_view& out) {
        const size_t end = offset_ <= data_.size() ? data_.find('\0', offset_) : std::string_view::npos;
        if (end == std::string_view::npos) return false;
        out = data_.substr(offset_, end - offset_);
        offset_ = (end + 4) / 4 * 4;
        return true;
    }
    template <class T>
    bool number(T& out) {
        if (left() < sizeof(T)) return false;
        uint64_t bits = 0;
        for (size_t i = 0; i < sizeof(T); ++i) bits = bits << 8 | static_cast<uint8_t>(data_[offset_ + i]);
        offset_ += sizeof(T);
        if constexpr (sizeof(T) == 4) {
            const auto word = static_cast<uint32_t>(bits);
            std::memcpy(&out, &word, 4);
        } else {
            std::memcpy(&out, &bits, 8);
        }
        return true;
    }
    // size bytes, which must be there. padded also skips to the next multiple of 4
    bool bytes(size_t size, std::string_view& out, bool padded) {
        if (left() < size) return false;
        out = data_.substr(offset_, size);
        offset_ += padded ? (size + 3) / 4 * 4 : size;
        return true;
    }
    void skip(size_t size) { offset_ += size; }

private:
    size_t left() const { return offset_ < data_.size() ? data_.size() - offset_ : 0; }
    std::string_view data_;
    size_t offset_ = 0;
};

// False when the argument is cut off or its type, and so its size, is not known
bool read_arg(char tag, Reader& reader, OscArgs& args) {
    int32_t integer = 0;
    std::string_view text;
    switch (tag) {
        case 'T':
        case 'F': args.emplace_back(tag == 'T'); return true;
        case 'i':
            if (!reader.number(integer)) return false;
            args.emplace_back(integer);
            return true;
        case 'f': {
            float value = 0;
            if (!reader.number(value)) return false;
            args.emplace_back(static_cast<double>(value));
            return true;
        }
        case 'd': {
            double value = 0;
            if (!reader.number(value)) return false;
            args.emplace_back(value);
            return true;
        }
        case 's':
            if (!reader.string(text)) return false;
            args.emplace_back(std::string(text));
            return true;
        case 'b':
            if (!reader.number(integer) || integer < 0 || !reader.bytes(static_cast<size_t>(integer), text, true)) return false;
            args.emplace_back(OscBytes(text.begin(), text.end()));
            return true;
        default: return false;
    }
}

void parse_into(std::string_view data, std::vector<ParsedOscMessage>& out, int depth) {
    Reader reader(data);
    if (data.substr(0, kBundleNameSize) == kBundleHeader.substr(0, kBundleNameSize)) {
        if (depth >= kMaxBundleDepth) return;
        reader.skip(kBundleHeader.size());
        int32_t size = 0;
        std::string_view element;
        while (reader.number(size) && size > 0 && reader.bytes(static_cast<size_t>(size), element, false)) {
            parse_into(element, out, depth + 1);
        }
        return;
    }
    std::string_view address, tags;
    if (!reader.string(address) || address.substr(0, 1) != "/" || !reader.string(tags)) return;
    ParsedOscMessage message{std::string(address), {}};
    tags.remove_prefix(std::min(tags.find_first_not_of(','), tags.size()));
    message.args.reserve(tags.size());
    for (const char tag : tags) {
        if (!read_arg(tag, reader, message.args)) break;
    }
    out.push_back(std::move(message));
}

}  // namespace

std::string encode_string(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 4);
    append_string(out, text);
    return out;
}

std::string encode_message(std::string_view address, const OscArgs& args) {
    std::string out;
    append_message(out, address, args);
    return out;
}

std::string encode_message_to(std::string_view encoded_address, const OscArgs& args) {
    std::string out;
    out.reserve(encoded_address.size() + 16);
    out.append(encoded_address);
    append_args(out, args);
    return out;
}

void append_message(std::string& packet, std::string_view address, const OscArgs& args) {
    append_string(packet, address);
    append_args(packet, args);
}

std::vector<std::string> pack_bundles(const std::vector<std::string>& messages, size_t max_size) {
    std::vector<std::string> bundles;
    for (const std::string& message : messages) {
        const bool fits = !bundles.empty() && bundles.back().size() + 4 + message.size() <= max_size;
        if (!fits) bundles.emplace_back(kBundleHeader);
        append_u32(bundles.back(), static_cast<uint32_t>(message.size()));
        bundles.back().append(message);
    }
    return bundles;
}

std::vector<ParsedOscMessage> parse(std::string_view packet) {
    std::vector<ParsedOscMessage> out;
    parse_into(packet, out, 0);
    return out;
}

}  // namespace osc
}  // namespace etvr
