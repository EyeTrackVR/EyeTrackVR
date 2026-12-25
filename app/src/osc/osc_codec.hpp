// OSC 1.0 messages and bundles (pyvrcft/osc.py)
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace etvr {

using OscBytes = std::vector<uint8_t>;
// Doubles are sent as float32 ("f"), bools as "T"/"F", bytes as a blob ("b")
using OscArg = std::variant<bool, int32_t, double, std::string, OscBytes>;
using OscArgs = std::vector<OscArg>;

struct ParsedOscMessage {
    std::string address;
    OscArgs args;
    bool operator==(const ParsedOscMessage&) const = default;
};

// The value of a message with exactly one argument of that type, else nullopt
std::optional<bool> single_bool(const OscArgs& args);
std::optional<std::string> single_string(const OscArgs& args);
// False when any double is NaN or infinite
bool all_finite(const OscArgs& args);

namespace osc {

inline constexpr size_t kMaxBundleSize = 4096;

// Packets are byte strings, as net::UdpSocket takes them
// UTF-8, zero-terminated and padded to 4 bytes
std::string encode_string(std::string_view text);
// Throws std::out_of_range for a finite double beyond float32
std::string encode_message(std::string_view address, const OscArgs& args);
// The same with the address already encoded by encode_string()
std::string encode_message_to(std::string_view encoded_address, const OscArgs& args);
// encode_message() at the end of packet, for a buffer used again. After an exception packet holds part of a message
void append_message(std::string& packet, std::string_view address, const OscArgs& args);
// Encoded messages in as few "immediately" bundles as possible, each at most max_size bytes unless one message is larger
std::vector<std::string> pack_bundles(const std::vector<std::string>& messages, size_t max_size = kMaxBundleSize);

// Every message in a packet, bundles flattened. Never throws: a malformed packet gives what parsed cleanly before the
// fault, a message with an unknown type tag keeps the arguments before it. "f" and "d" both become doubles
std::vector<ParsedOscMessage> parse(std::string_view packet);

}  // namespace osc
}  // namespace etvr
