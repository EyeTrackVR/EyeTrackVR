#include <limits>
#include <stdexcept>

#include "doctest.h"
#include "osc/osc_client.hpp"
#include "osc_test_util.hpp"

using namespace etvr;

TEST_CASE("an OSC endpoint needs a host and a real port") {
    const auto good = validate_osc_endpoint("test", " 127.0.0.1 ", 9000);
    REQUIRE(good);
    CHECK(good->host == "127.0.0.1");
    CHECK(good->port == 9000);
    CHECK(validate_osc_endpoint("test", "localhost", 65535));
    const osc_test::LogCapture log;
    for (const int port : {70000, 65536, 0, -5}) CHECK_FALSE(validate_osc_endpoint("test", "127.0.0.1", port));
    CHECK(log.has("test OSC output disabled: port 70000 is not in the range 1-65535"));
    CHECK_FALSE(validate_osc_endpoint("test", "  \t", 9000));
    CHECK(log.has("address is empty"));
}

TEST_CASE("a message arrives as one UDP packet, by address and by name") {
    net::UdpSocket vrchat;
    vrchat.bind(net::kLoopback, 0);
    for (const char* host : {"127.0.0.1", "localhost"}) {
        CAPTURE(host);
        const auto client = open_osc_client(host, vrchat.local().port);
        CHECK(client->send_message("/a", {1.5}));
        CHECK(client->send_message("/b", {int32_t{2}, true}));
        auto packet = vrchat.receive(2.0);
        REQUIRE(packet);
        CHECK(packet->data == osc::encode_message("/a", {1.5}));
        packet = vrchat.receive(2.0);
        REQUIRE(packet);
        CHECK(packet->data == osc::encode_message("/b", {int32_t{2}, true}));
    }
    CHECK_THROWS_AS(open_osc_client("not a host name", 9000), std::runtime_error);
}

TEST_CASE("the guard drops values that are not numbers and holds back repeated errors") {
    struct Failing final : OscClient {
        int calls = 0;
        bool send_message(const std::string&, const OscArgs&) override {
            ++calls;
            throw std::runtime_error("unreachable");
        }
    } failing;
    double now = 100;
    const osc_test::LogCapture log;
    ThrottledLog throttled("osc", 60, [&now] { return now; });
    SafeOscClient safe(&failing, "VRChat", throttled);
    for (int i = 0; i < 200; ++i) CHECK_FALSE(safe.send_message("/x", {0.5}));
    CHECK(failing.calls == 200);
    CHECK(log.text() == "VRChat OSC send of /x failed: unreachable\n");
    now += 61;
    safe.send_message("/x", {0.5});
    CHECK(log.has("(199 similar suppressed)"));

    CHECK_FALSE(safe.send_message("/x", {0.0, std::numeric_limits<double>::quiet_NaN()}));
    CHECK_FALSE(safe.send_message("/x", {std::numeric_limits<double>::infinity()}));
    CHECK(failing.calls == 201);
    CHECK(log.has("Dropped VRChat OSC message /x with non-finite value"));

    osc_test::RecordingClient working;
    CHECK(SafeOscClient(&working, "VRChat", throttled).send_message("/x", {0.5}));
    CHECK_FALSE(SafeOscClient(nullptr, "VRChat", throttled).send_message("/x", {0.5}));
}
