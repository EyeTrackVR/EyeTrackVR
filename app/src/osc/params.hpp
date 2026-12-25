// Which avatar parameters a tracking value drives, and how it is encoded for them: VRCFT's rules (pyvrcft/params.py)
#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "osc/avatar.hpp"
#include "osc/osc_codec.hpp"

namespace etvr::vrcft {

inline constexpr const char* kDefaultPrefix = "/avatar/parameters/";

// One avatar parameter driven by a value. Remembers what it sent last
class OutputSlot {
public:
    enum class Kind {
        Float,
        Bool,      // true below the threshold
        Bit,       // one bit of VRCFT's binary form
        Negative,  // the sign of the binary form
        RawBool,   // value is 0 or 1
    };

    static OutputSlot make_float(std::string address);
    static OutputSlot make_bool(std::string address, double threshold);
    // bit_count bits describe the value; without has_negative, values below 0 clear every bit
    static OutputSlot make_bit(std::string address, int shift, int bit_count, bool has_negative);
    static OutputSlot make_negative(std::string address);
    static OutputSlot make_raw_bool(std::string address);

    OscArg encode(double value) const;
    // The value to send, or nullopt when it is not finite or encodes to what was sent last
    std::optional<OscArg> update(double value);

    Kind kind() const { return kind_; }
    bool binary() const { return kind_ == Kind::Bit || kind_ == Kind::Negative; }
    const std::string& address() const { return address_; }

private:
    OutputSlot(Kind kind, std::string address);
    double wire(double value) const;  // bools as 0 or 1
    OscArg argument(double wire) const;

    Kind kind_;
    std::string address_;
    double threshold_ = 0.5;
    int shift_ = 0;
    int bit_count_ = 0;
    bool has_negative_ = false;
    std::optional<double> last_;  // wire() of what was sent
};

// address is name itself or ends in "/name". A name without "v2/" does not match an address with it
bool address_matches(std::string_view address, std::string_view name);
// Every form of name ("v2/JawOpen") the avatar declares: float, bool, then the bits by weight and the sign
std::vector<OutputSlot> resolve_slots(std::string_view name, const std::vector<AvatarParameter>& parameters,
                                      double bool_threshold = 0.5);
// The bool parameters of that name, sent as they are ("EyeTrackingActive")
std::vector<OutputSlot> resolve_bool_slots(std::string_view name, const std::vector<AvatarParameter>& parameters);

}  // namespace etvr::vrcft
