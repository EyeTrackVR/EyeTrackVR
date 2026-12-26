#include <stdexcept>
#include <system_error>

#include "doctest.h"
#include "osc/osc_receiver.hpp"
#include "osc/vrcft_client.hpp"
#include "osc_test_util.hpp"
#include "platform/http.hpp"
#include "support.hpp"

using namespace etvr;
using namespace std::string_literals;

namespace {

struct Received {
    std::mutex mutex;
    std::vector<OscArgs> all;
    OscListener listener() {
        return [this](const OscArgs& args) {
            std::lock_guard lock(mutex);
            all.push_back(args);
        };
    }
    std::vector<OscArgs> get() {
        std::lock_guard lock(mutex);
        return all;
    }
};

Settings receiver_settings(bool oscquery) {
    Settings settings;
    settings.gui_osc_oscquery = oscquery;
    settings.gui_osc_receiver_port = osc_test::free_udp_port();
    return settings;
}

std::unique_ptr<mdns::Socket> no_mdns() { throw std::runtime_error("mDNS port unavailable"); }

bool port_is_free(int port) {
    try {
        net::UdpSocket().bind(net::kLoopback, static_cast<uint16_t>(port));
        return true;
    } catch (const std::system_error&) {
        return false;
    }
}

}  // namespace

TEST_CASE("the receiver listens where VRChat can reach it") {
    CHECK(receiver_bind_address("127.0.0.1") == "127.0.0.1");
    CHECK(receiver_bind_address(" 127.0.0.2 ") == "127.0.0.2");
    CHECK(receiver_bind_address("localhost") == "localhost");
    CHECK(receiver_bind_address("::1") == "::1");
    for (const char* elsewhere : {"192.168.1.50", "vr-pc.local", "auto", "127.evil.example", ""}) CHECK(receiver_bind_address(elsewhere) == "0.0.0.0");
}

TEST_CASE("VRChat on this PC gets any free port, advertised, until the receiver stops") {
    const Settings settings = receiver_settings(true);
    OscListeners listeners;
    Received received;
    listeners.add("recenter", "/avatar/parameters/recenter", {received.listener()});
    OscReceiver receiver(settings, listeners, osc_test::quiet_mdns);
    REQUIRE(receiver.bound());
    CHECK(receiver.address() == "127.0.0.1");
    CHECK(receiver.port() != settings.gui_osc_receiver_port);
    CHECK(receiver.oscquery_port() != 0);
    http::Request request;
    request.url = "http://127.0.0.1:" + std::to_string(receiver.oscquery_port()) + "/";
    request.use_proxy = false;
    const Json tree = Json::parse(http::default_client().send(request).body);
    CHECK(tree.dump().find("/avatar/parameters/recenter") != std::string::npos);
    CHECK(tree.dump().find(kAvatarChangeAddress) != std::string::npos);

    receiver.start();
    const auto client = open_osc_client(net::kLoopback, receiver.port());
    client->send_message("/avatar/parameters/other", {true});
    client->send_message("/avatar/parameters/recenter", {true});
    CHECK(wait_until([&] { return !received.get().empty(); }));
    CHECK(received.get() == std::vector<OscArgs>{{true}});

    const int port = receiver.port();
    receiver.stop();
    receiver.stop();
    CHECK(port_is_free(port));
    CHECK_THROWS(net::TcpSocket::connect(net::kLoopback, static_cast<uint16_t>(receiver.oscquery_port()), 0.5));
}

TEST_CASE("without mDNS, with the automatic port off or with VRChat elsewhere the fixed port is used") {
    const OscListeners listeners;
    Settings settings = receiver_settings(true);
    {
        const osc_test::LogCapture log;
        const OscReceiver receiver(settings, listeners, no_mdns);
        CHECK(receiver.port() == settings.gui_osc_receiver_port);
        CHECK(receiver.oscquery_port() == 0);
        CHECK(log.has("OSCQuery unavailable (mDNS port unavailable); falling back to fixed receiver port"));
    }
    {
        settings.gui_osc_address = "192.0.2.10";
        const OscReceiver receiver(settings, listeners, osc_test::quiet_mdns);
        CHECK(receiver.address() == "0.0.0.0");
        CHECK(receiver.port() == settings.gui_osc_receiver_port);
        CHECK(receiver.oscquery_port() == 0);
    }
    settings = receiver_settings(false);
    settings.gui_osc_address = "localhost";
    const OscReceiver receiver(settings, listeners, osc_test::quiet_mdns);
    CHECK(receiver.address() == "127.0.0.1");
    CHECK(receiver.port() == settings.gui_osc_receiver_port);
}

TEST_CASE("a fixed port in use is logged and nothing is received") {
    net::UdpSocket other_app;
    other_app.bind(net::kLoopback, 0);
    Settings settings = receiver_settings(false);
    settings.gui_osc_receiver_port = other_app.local().port;
    const osc_test::LogCapture log;
    const OscListeners listeners;
    OscReceiver receiver(settings, listeners, osc_test::quiet_mdns);
    CHECK_FALSE(receiver.bound());
    CHECK(receiver.port() == 0);
    CHECK(log.has("Failed to start OSC receiver on 127.0.0.1:"));
    receiver.start();
    receiver.stop();
}

TEST_CASE("a failing listener does not stop the receiver") {
    Received received;
    OscListeners listeners;
    listeners.add("bad", "/bad", {[](const OscArgs&) { throw std::runtime_error("boom"); }});
    listeners.add("good", "/good", {received.listener()});
    OscReceiver receiver(receiver_settings(false), listeners, osc_test::quiet_mdns);
    receiver.start();
    net::UdpSocket vrchat;
    const net::Endpoint to{net::kLoopback, static_cast<uint16_t>(receiver.port())};
    vrchat.send_to(to, "garbage");
    vrchat.send_to(to, osc::pack_bundles({osc::encode_message("/bad", {}), osc::encode_message("/good", {int32_t{1}, int32_t{2}})})[0]);
    CHECK(wait_until([&] { return !received.get().empty(); }));
    CHECK(received.get() == std::vector<OscArgs>{{int32_t{1}, int32_t{2}}});
}

TEST_CASE("toggles saved in an avatar do not press anything") {
    double now = 100;
    std::vector<std::string> got;
    OscListeners listeners;
    for (const char* address : {"/recalibrate", kAvatarChangeAddress, kFullFaceAddress}) {
        listeners.add(address, address, {[&got, address](const OscArgs&) { got.push_back(address); }});
    }
    OscReceiver receiver(receiver_settings(false), listeners, osc_test::quiet_mdns, [&now] { return now; });
    const osc_test::LogCapture log;
    receiver.handle("/recalibrate", {true});  // no avatar change seen: a press
    receiver.handle(kAvatarChangeAddress, {"avtr_1"s});
    receiver.handle(kFullFaceAddress, {true});
    receiver.handle("/recalibrate", {false});
    CHECK_FALSE(log.has("ignored"));
    receiver.handle("/recalibrate", {true});  // the avatar's saved value
    CHECK(log.has("OSC /recalibrate ignored: sent by the avatar that just loaded"));
    now += kAvatarLoadS;
    receiver.handle("/recalibrate", {true});
    CHECK(got == std::vector<std::string>{"/recalibrate", kAvatarChangeAddress, kFullFaceAddress, "/recalibrate"});
}

TEST_CASE("listener groups can share an address and move apart") {
    std::string calls;
    const auto note = [&calls](char c) { return std::vector<OscListener>{[&calls, c](const OscArgs&) { calls.push_back(c); }}; };
    const auto call = [&](OscListeners& listeners, const char* address) {
        calls.clear();
        for (const auto& listener : listeners.find(address)) listener({});
        return calls;
    };
    OscListeners listeners;
    listeners.add("recenter", "/shared", note('a'));
    listeners.add("recalibrate", "/shared", note('b'));
    CHECK(call(listeners, "/shared") == "ab");
    CHECK(listeners.move("recenter", "/elsewhere"));
    CHECK_FALSE(listeners.move("recenter", "/elsewhere"));
    CHECK_FALSE(listeners.move("unknown", "/elsewhere"));
    CHECK(call(listeners, "/shared") == "b");
    CHECK(call(listeners, "/elsewhere") == "a");
    CHECK(listeners.move("recenter", "/shared"));
    CHECK(call(listeners, "/shared") == "ba");
    CHECK(listeners.addresses() == std::vector<std::string>{"/shared"});
}
