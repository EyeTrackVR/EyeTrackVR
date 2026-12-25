#include <fstream>
#include <random>

#include "doctest.h"
#include "osc/osc_codec.hpp"
#include "osc_golden.hpp"

using namespace etvr;
using namespace std::string_literals;

namespace {

const std::string kHeader = "#bundle\0\0\0\0\0\0\0\0\1"s;

std::string be32(int32_t value) {
    std::string out;
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<char>(static_cast<uint32_t>(value) >> shift));
    return out;
}

}  // namespace

TEST_CASE("every argument type is encoded as python-osc does, and read back") {
    const OscArgs args = {true, false, int32_t{-3}, int32_t{2147483647}, 0.1, -1.5e-7, "caf\xc3\xa9"s, ""s, OscBytes{1, 2, 3}};
    const std::string packet = osc::encode_message("/a/b", args);
    CHECK(packet == osc_test::base64_decode(osc_test::golden().at("all_argument_types").get<std::string>()));
    CHECK(osc::encode_message_to(osc::encode_string("/a/b"), args) == packet);
    const auto parsed = osc::parse(packet);
    REQUIRE(parsed.size() == 1);
    CHECK(parsed[0].address == "/a/b");
    REQUIRE(parsed[0].args.size() == args.size());
    CHECK(std::get<double>(parsed[0].args[4]) == static_cast<double>(0.1f));  // float32 on the wire
    CHECK(std::get<std::string>(parsed[0].args[6]) == "caf\xc3\xa9");
    CHECK(std::get<OscBytes>(parsed[0].args[8]) == OscBytes{1, 2, 3});
    CHECK_THROWS_AS(osc::encode_message("/a", {1e39}), std::out_of_range);
    CHECK(osc::encode_message("/a", {}) == "/a\0\0,\0\0\0"s);
}

TEST_CASE("doubles are read, and an unknown type keeps the arguments before it") {
    const std::string packet = "/d\0\0,dfX\0\0\0\0"s + "\x40\x04\0\0\0\0\0\0"s + "\x3f\x80\0\0"s + be32(0);
    CHECK(osc::parse(packet) == std::vector<ParsedOscMessage>{{"/d", {2.5, 1.0}}});
}

TEST_CASE("bundles stay under the size limit and lose nothing") {
    std::vector<std::string> messages;
    std::vector<ParsedOscMessage> expected;
    for (int i = 0; i < 300; ++i) {
        const std::string address = "/avatar/parameters/p" + std::to_string(i);
        messages.push_back(osc::encode_message(address, {static_cast<double>(i)}));
        expected.push_back({address, {static_cast<double>(i)}});
    }
    const auto bundles = osc::pack_bundles(messages, 1024);
    CHECK(bundles.size() > 1);
    std::vector<ParsedOscMessage> parsed;
    for (const std::string& bundle : bundles) {
        CHECK(bundle.size() <= 1024);
        for (auto& message : osc::parse(bundle)) parsed.push_back(std::move(message));
    }
    CHECK(parsed == expected);
    CHECK(osc::pack_bundles({}).empty());
    // One message over the limit still goes out, alone
    CHECK(osc::pack_bundles({messages[0], std::string(64, 'x'), messages[1]}, 40).size() == 3);
}

TEST_CASE("malformed packets end cleanly with what was valid") {
    const std::string valid = osc::encode_message("/avatar/change", {"avtr_x"s});
    const std::vector<ParsedOscMessage> change = {{"/avatar/change", {"avtr_x"s}}};
    CHECK(osc::parse(kHeader + be32(-12) + std::string(16, '\0')).empty());
    CHECK(osc::parse(kHeader + std::string(32, '\0')).empty());
    CHECK(osc::parse(kHeader + be32(4096) + valid).empty());
    CHECK(osc::parse(kHeader + be32(static_cast<int32_t>(valid.size())) + valid + be32(-8) + std::string(8, '\0')) == change);
    CHECK(osc::parse("no-slash\0\0\0\0,f\0\0"s).empty());
    CHECK(osc::parse("/unterminated").empty());
    CHECK(osc::parse("").empty());
    std::string blob = osc::encode_message("/b", {OscBytes{1, 2}});
    blob[10] = 3;  // a size past the end
    CHECK(osc::parse(blob) == std::vector<ParsedOscMessage>{{"/b", {}}});

    std::string nested = valid;
    while (nested.size() < 65000) nested = kHeader + be32(static_cast<int32_t>(nested.size())) + nested;
    osc::parse(nested);
    std::mt19937 random(1234);
    for (int i = 0; i < 2000; ++i) {
        std::string body(random() % 65, '\0');
        for (char& c : body) c = static_cast<char>(random());
        osc::parse(body);
        osc::parse(kHeader + body);
        osc::parse("/x\0\0"s + body);
    }
}

TEST_CASE("only a single value of the right type counts as one") {
    CHECK(single_bool({true}) == true);
    CHECK_FALSE(single_bool({int32_t{1}}));
    CHECK_FALSE(single_bool({true, true}));
    CHECK(single_string({"x"s}) == "x");
    CHECK_FALSE(single_string({}));
    CHECK(all_finite({1.0, "nan"s, true}));
    CHECK_FALSE(all_finite({1.0, std::numeric_limits<double>::quiet_NaN()}));
}
