#include <limits>

#include "doctest.h"
#include "osc/params.hpp"
#include "vrcft_golden.hpp"

using namespace etvr;
using namespace etvr::vrcft;
using osc_test::parameter;
using Kind = OutputSlot::Kind;

TEST_CASE("bits encode values as the Python app does") {
    for (const Json& c : osc_test::vrcft_golden()["bits"]) {
        CAPTURE(c.dump());
        CHECK(OutputSlot::make_bit("/x", c[0], c[1], c[2]).encode(c[3]) == OscArg(c[4].get<bool>()));
    }
}

TEST_CASE("a value drives the parameter of exactly its name") {
    const std::string root = "/avatar/parameters/";
    CHECK(address_matches(root + "v2/JawOpen", "v2/JawOpen"));
    CHECK(address_matches(root + "FT/v2/JawOpen", "v2/JawOpen"));
    CHECK(address_matches("JawOpen", "JawOpen"));
    CHECK(address_matches(root + "Fav2x/JawOpen", "JawOpen"));
    for (const char* other : {"v2/JawOpen", "FT/v1/JawOpen", "xJawOpen", "JawOpenSuffix", "JawOpen/x"}) {
        CAPTURE(other);
        CHECK_FALSE(address_matches(root + other, "JawOpen"));
    }
}

TEST_CASE("every form an avatar declares is found, bits by weight") {
    const auto slots = resolve_slots("v2/JawX",
                                     {
                                         parameter("v2/JawX4", ParamType::Bool), parameter("v2/JawXNegative", ParamType::Bool),
                                         parameter("v2/JawX1", ParamType::Bool), parameter("FT/v2/JawX1", ParamType::Bool),
                                         parameter("v2/JawX3", ParamType::Bool), parameter("v2/JawX2"),
                                         parameter("v2/JawX0", ParamType::Bool),
                                         parameter("v2/JawX99999999999999999999999", ParamType::Bool),
                                         parameter("v2/JawX", ParamType::Bool),
                                         parameter("v2/JawX", ParamType::Float), parameter("v2/JawX", ParamType::Int),
                                     },
                                     0.3);
    REQUIRE(slots.size() == 5);
    CHECK(slots[0].kind() == Kind::Bool);
    CHECK(slots[0].encode(0.2) == OscArg(true));  // VRCFT: true below the threshold
    CHECK(slots[0].encode(0.3) == OscArg(false));
    CHECK(slots[1].kind() == Kind::Float);
    CHECK(slots[2].address() == "/avatar/parameters/v2/JawX1");  // the first of two
    CHECK(slots[3].address() == "/avatar/parameters/v2/JawX4");
    CHECK(slots[4].kind() == Kind::Negative);
    // Two bits: 0.75 is 3 of 4
    CHECK(slots[2].encode(-0.75) == OscArg(true));
    CHECK(slots[3].encode(-0.75) == OscArg(false));
    CHECK(slots[4].encode(-0.75) == OscArg(true));
}

TEST_CASE("only changes are sent, and nothing that is not a number") {
    OutputSlot slot = OutputSlot::make_float("/x");
    CHECK(slot.update(0.25) == OscArg(0.25));
    CHECK_FALSE(slot.update(0.25));
    CHECK_FALSE(slot.update(std::numeric_limits<double>::infinity()));
    CHECK_FALSE(slot.update(0.25));
    OutputSlot bit = OutputSlot::make_bit("/x1", 0, 3, false);
    CHECK_FALSE(bit.update(std::numeric_limits<double>::quiet_NaN()));
    CHECK(bit.update(0.5) == OscArg(false));
    CHECK_FALSE(bit.update(0.6));
    CHECK(bit.update(0.2) == OscArg(true));
}
