#include <fstream>

#include "doctest.h"
#include "osc/oscquery.hpp"
#include "osc/streaming_target.hpp"
#include "osc_test_util.hpp"

using namespace etvr;
namespace st = etvr::streaming_target;

namespace {

// Shaped like ~/.local/share/Steam/logs/vrlink.txt on a retail Frame
const std::string kUsb = R"(Sat Oct 24 2026 10:51:51.866085 [Info] - Starting session with ID: 01c574ff
Sat Oct 24 2026 10:51:51.866496 [Info] - SVLDataLinkUber::AddAndInitLinkTransfer 10.0.0.50 / PEERED: false
Sat Oct 24 2026 10:51:51.867107 [Info] - SVLDataLinkUber::AddAndInitLinkTransfer 10.35.78.1 / PEERED: false
Sat Oct 24 2026 10:51:51.867620 [Info] - SVLDataLinkTransferUDP::SetPeer 10.86.200.233 -> 10.86.200.234 (Connect: 0 / Resource temporarily unavailable)
Sat Oct 24 2026 10:51:51.867757 [Info] - SVLDataLinkUber::AddAndInitLinkTransfer 10.86.200.233 / PEERED: true
Sat Oct 24 2026 10:51:51.874058 [Info] - Output stream (-1) state changed: connecting
Sat Oct 24 2026 10:51:52.191505 [Info] - Output stream (176) state changed: streaming
Sat Oct 24 2026 10:51:54.244834 [Info] - Input stream (182) state changed: unconnected
)";
const std::string kHotspot = R"(Thu Oct 15 2026 21:26:03.242288 [Info] - Starting session with ID: 01d87b6a
Thu Oct 15 2026 21:26:03.248276 [Info] - SVLDataLinkTransferUDP::SetPeer 10.35.78.1 -> 10.35.78.29 (Connect: 0 / Resource temporarily unavailable)
Thu Oct 15 2026 21:26:03.248382 [Info] - SVLDataLinkUber::AddAndInitLinkTransfer 10.35.78.1 / PEERED: true
Thu Oct 15 2026 21:26:03.589401 [Info] - Output stream (191) state changed: streaming
)";
const std::string kEnded = "Sat Oct 24 2026 10:52:39.469341 [Info] - Output stream (176) state changed: unconnected\n";
const std::string kRemote = R"([2026-10-24 12:10:08] Received broadcast message from client 4353674097254835025 (SMALL): 10.86.200.234:27036
[2026-10-24 12:47:27] Received broadcast message from client 4353674097254835025 (SMALL): 4353674097254835025:27036
[2026-10-24 12:47:31] Received broadcast message from client 4353674097254835025 (SMALL): 10.0.0.79:27036
[2026-10-24 12:47:32] SoftAP: Disabled streaming mode
)";

std::string replaced(std::string text, const std::string& from, const std::string& to) {
    for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) text.replace(at, from.size(), to);
    return text;
}

net::Datagram answer(const std::string& instance, const std::string& from) {
    const oscquery::MdnsResponder responder(instance, {{mdns::kOscJsonService, 4321}}, osc_test::quiet_mdns, {});
    const auto query = mdns::parse_query(mdns::build_query(mdns::kOscJsonService));
    REQUIRE(query);
    const auto reply = responder.answer(query->questions);
    return {mdns::build_response(reply.answers, reply.additionals), {from, 5353}};
}

}  // namespace

TEST_CASE("a live Steam Link session gives the PC on its working link") {
    CHECK(st::vrlink_peer(kUsb) == "10.86.200.234");
    CHECK(st::vrlink_peer(kHotspot) == "10.35.78.29");
    // Only the newest session counts
    CHECK(st::vrlink_peer(kHotspot + kEnded + kUsb) == "10.86.200.234");
    CHECK(st::vrlink_peer(kUsb + kHotspot) == "10.35.78.29");
    CHECK_FALSE(st::vrlink_peer(kUsb + kEnded));
    CHECK_FALSE(st::vrlink_peer(replaced(kUsb, "PEERED: true", "PEERED: false")));
    CHECK_FALSE(st::vrlink_peer(""));
}

TEST_CASE("remote play gives the newest address a PC announced") {
    CHECK(st::remote_play_peer(kRemote) == "10.0.0.79");
    for (const char* unusable : {"10.0.0.255", "127.0.0.1", "0.0.0.0", "239.1.1.1", "10.0.0.999"}) {
        CHECK(st::remote_play_peer(replaced(kRemote, "10.0.0.79", unusable)) == "10.86.200.234");
    }
    CHECK_FALSE(st::remote_play_peer(""));
}

TEST_CASE("the PC is looked for in the Steam logs first, then over mDNS") {
    const private_files::TempDir logs("etvr-steam-logs-");
    const auto write = [&](const char* name, const std::string& text) { std::ofstream(logs.path() / name, std::ios::binary) << text; };
    const mdns::SocketFactory lan = [] {
        return std::make_unique<osc_test::FakeMdns>(std::vector{answer("VRChat-Client-AB12", "192.0.2.42")});
    };
    const auto target = [&](bool use_mdns) {
        const st::Target found = st::resolve(use_mdns, nullptr, logs.path(), lan);
        return found.address + " " + found.source;
    };
    CHECK(target(false) == "127.0.0.1 no streaming PC found");
    CHECK(target(true) == "192.0.2.42 VRChat mDNS");
    write("remote_connections.txt", kRemote);
    CHECK(target(true) == "10.0.0.79 Steam remote play");
    write("vrlink.txt", kUsb + std::string(300 * 1024, '\n') + kHotspot);  // only the end is read
    CHECK(target(true) == "10.35.78.29 Steam Link VR session");
}

TEST_CASE("over mDNS only VRChat on another machine counts") {
    const std::vector<net::Datagram> replies = {
        answer("VRChat-Client-OWN", "192.0.2.2"),     // this machine
        answer("EyeTrackVR-ABC123", "192.0.2.9"),     // another OSCQuery app
        answer("VRChat-Client-AB12", "192.0.2.255"),  // not a host
        {"garbage", {"192.0.2.10", 5353}},
        answer("VRChat-Client-AB12", "192.0.2.42"),
    };
    int asked = 0;
    const auto own = [&] { return ++asked, std::vector<std::string>{"192.0.2.2"}; };
    const auto lan = [&] { return std::make_unique<osc_test::FakeMdns>(replies); };
    CHECK(st::mdns_vrchat_host(1.0, nullptr, lan, own) == "192.0.2.42");
    CHECK_FALSE(st::mdns_vrchat_host(0.05, nullptr, osc_test::quiet_mdns, own));
    CHECK_FALSE(st::mdns_vrchat_host(1.0, nullptr, []() -> std::unique_ptr<mdns::Socket> { throw std::runtime_error("no socket"); }, own));
    Event stop;
    stop.set();
    CHECK_FALSE(st::mdns_vrchat_host(30.0, &stop, osc_test::quiet_mdns, own));
    CHECK(asked == 1);  // a slow lookup: not made while VRChat does not answer
}

TEST_CASE("on a Steam Frame an address on this PC becomes auto, once") {
    CHECK(st::is_auto(" Auto "));
    CHECK_FALSE(st::is_auto("127.0.0.1"));
    CHECK_FALSE(st::is_auto(""));

    osc_test::TestConfig test;
    st::use_auto_on_frame(test.store, false);
    CHECK(test.store.get()->settings.gui_osc_address == "127.0.0.1");
    st::use_auto_on_frame(test.store, true);
    ConfigStore saved(test.dir.path());
    saved.load();
    CHECK(saved.get()->settings.gui_osc_address == "auto");
    // An address typed later stays
    test.set([](Settings& s) { s.gui_osc_address = "localhost"; });
    st::use_auto_on_frame(test.store, true);
    CHECK(test.store.get()->settings.gui_osc_address == "localhost");

    osc_test::TestConfig other_pc;
    other_pc.set([](Settings& s) { s.gui_osc_address = "192.0.2.7"; });
    st::use_auto_on_frame(other_pc.store, true);
    CHECK(other_pc.store.get()->settings.gui_osc_address == "192.0.2.7");
}
