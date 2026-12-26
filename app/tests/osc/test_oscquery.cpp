#include <algorithm>
#include <cctype>
#include <mutex>
#include <set>
#include <thread>

#include "doctest.h"
#include "osc/oscquery.hpp"
#include "osc_test_util.hpp"
#include "platform/http.hpp"
#include "support.hpp"

using namespace etvr;
using namespace std::string_literals;
using Received = mdns::Socket::Received;

namespace {

const std::string kInstance = "EyeTrackVR-TEST01";
const std::string kOscJson = mdns::kOscJsonService, kOsc = mdns::kOscService;
const std::vector<std::string> kInterfaces = {"127.0.0.1", "0.0.0.0", "192.168.1.5", "10.8.0.2"};

// What is on the wire, seen from outside
struct Network {
    std::mutex mutex;
    std::deque<std::optional<net::Datagram>> incoming;  // nullopt: a receive that fails
    std::set<std::string> refuse_join, refuse_send;
    std::vector<std::string> joined;
    std::vector<std::pair<std::string, std::string>> sent;  // interface, or address:port, and packet
    int open = 0;

    void hear(std::string packet, int port = mdns::kPort) {
        std::lock_guard lock(mutex);
        incoming.push_back(net::Datagram{std::move(packet), {"192.168.1.20", static_cast<uint16_t>(port)}});
    }
    std::vector<std::pair<std::string, std::string>> all_sent() {
        std::lock_guard lock(mutex);
        return sent;
    }
    mdns::SocketFactory factory() {
        return [this] { return std::make_unique<Socket>(*this); };
    }

    struct Socket final : mdns::Socket {
        explicit Socket(Network& network) : n(network) { ++n.open; }
        ~Socket() override { --n.open; }
        bool join(const std::string& address) override {
            if (n.refuse_join.contains(address)) return false;
            n.joined.push_back(address);
            return true;
        }
        bool send_multicast(std::string_view packet, const std::string& address) override {
            std::lock_guard lock(n.mutex);
            if (n.refuse_send.contains(address)) return false;
            n.sent.emplace_back(address, packet);
            return true;
        }
        bool send_to(const net::Endpoint& to, std::string_view packet) override {
            std::lock_guard lock(n.mutex);
            n.sent.emplace_back(to.address + ":" + std::to_string(to.port), packet);
            return true;
        }
        Received receive(net::Datagram& packet, double timeout_s) override {
            {
                std::lock_guard lock(n.mutex);
                if (!n.incoming.empty()) {
                    const auto next = std::move(n.incoming.front());
                    n.incoming.pop_front();
                    if (!next) return Received::Error;
                    packet = *next;
                    return Received::Packet;
                }
            }
            sleep_s(std::min(timeout_s, 0.005));
            return Received::Timeout;
        }
        Network& n;
    };
};

std::string query(const std::vector<mdns::Question>& questions, uint16_t id = 0) {
    std::string packet = mdns::build_response({}, {}, id, questions);
    packet[2] = packet[3] = 0;  // the flags of a query
    size_t offset = 12;
    for (const mdns::Question& question : questions) {
        offset += mdns::encode_name(question.name).size() + 4;
        if (question.unicast) packet[offset - 2] = static_cast<char>(0x80);
    }
    return packet;
}

oscquery::MdnsResponder responder(Network& network, std::vector<std::string> interfaces = {"127.0.0.1"}) {
    return {kInstance, {{kOscJson, 4321}, {kOsc, 9123}}, network.factory(), std::move(interfaces)};
}

std::string vrchat_answer(int port, const std::string& instance = "VRChat-Client-ABC123") {
    const oscquery::MdnsResponder vrchat(instance, {{kOscJson, port}}, nullptr, {});
    const auto reply = vrchat.answer(mdns::parse_query(mdns::build_query(kOscJson))->questions);
    return mdns::build_response(reply.answers, reply.additionals);
}

std::optional<net::Endpoint> discover(Network& network, double timeout_s = 1.0, const Event* stop = nullptr) {
    return mdns::discover_vrchat_oscquery(timeout_s, stop, mdns::kVrchatInstance, network.factory(), [] { return kInterfaces; });
}
const net::Endpoint kFound{"127.0.0.1", 4321};

const oscquery::Endpoints kEndpoints = {{"/avatar/change", {"s", 2, "Avatar change"}},
                                        {"/avatar/parameters/etvr_recenter", {"T", 2, "recenter"}}};

}  // namespace

TEST_CASE("the packets are those of the DNS format") {
    CHECK(mdns::encode_name("_osc._udp.local.") == "\x04_osc\x04_udp\x05local\0"s);
    CHECK(mdns::build_query("a.b") == "\0\0\0\0\0\1\0\0\0\0\0\0\1a\1b\0\0\x0C\0\1"s);
    CHECK(mdns::encode_record("a", mdns::kTypeTxt, 4500, "xyz", true) == "\1a\0\0\x10\x80\1\0\0\x11\x94\0\3xyz"s);
    CHECK(mdns::build_response({"AB"}, {"C"}, 0x1234).substr(0, 15) == "\x12\x34\x84\0\0\0\0\1\0\0\0\1ABC"s);
}

TEST_CASE("queries are read, responses and damaged packets are not") {
    const auto parsed = mdns::parse_query(query({{"_OSC._udp.Local", mdns::kTypePtr, true}, {"x", mdns::kTypeAny, false}}, 7));
    REQUIRE(parsed);
    CHECK(parsed->id == 7);
    REQUIRE(parsed->questions.size() == 2);
    CHECK(parsed->questions[0].name == kOsc);
    CHECK(parsed->questions[0].unicast);
    CHECK_FALSE(parsed->questions[1].unicast);
    const std::string valid = mdns::build_query(kOscJson);
    CHECK_FALSE(mdns::parse_query(mdns::build_response({}, {}, 0, {{"x", 1, false}})));
    for (size_t size = 0; size < valid.size(); ++size) CHECK_FALSE(mdns::parse_query(valid.substr(0, size)));
    CHECK_FALSE(mdns::parse_query("\0\0\0\0\0\1\0\0\0\0\0\0\xC0\x0C\0\1\0\1"s));  // a name that points to itself
}

TEST_CASE("SRV records are read through name compression and up to a cut") {
    const std::string name = "VRChat-Client-AB._oscjson._tcp.local";
    // Owner and target point to the name in the question
    const std::string record = "\xC0\x0C\0\x21\0\1\0\0\0\x78\0\x08\0\0\0\0\x1E\x61\xC0\x0C"s;
    const std::string packet = mdns::build_response({record}, {}, 0, {{name, mdns::kTypeSrv, false}});
    const auto records = mdns::parse_srv_records(packet);
    REQUIRE(records.size() == 1);
    CHECK(records[0].owner == name);
    CHECK(records[0].target == name);
    CHECK(records[0].port == 7777);
    // The port is enough: only it is used
    for (size_t size = 0; size < packet.size(); ++size) {
        CAPTURE(size);
        CHECK(mdns::parse_srv_records(packet.substr(0, size)).size() == (size >= packet.size() - 2 ? 1 : 0));
    }
}

TEST_CASE("the responder answers for our services only") {
    Network network;
    const auto ours = responder(network);
    const std::string http = kInstance + "." + kOscJson, osc = kInstance + "." + kOsc, host = kInstance + ".local";
    const auto lower = [](std::string text) {
        for (char& c : text) c = static_cast<char>(std::tolower(c));
        return text;
    };
    const auto ask = [&ours](const std::string& name, uint16_t type) { return ours.answer({{name, type, false}}); };
    const std::string ptr = mdns::encode_record(kOsc, mdns::kTypePtr, 4500, mdns::encode_name(osc), false);
    const std::string srv = mdns::encode_record(osc, mdns::kTypeSrv, 120, "\0\0\0\0\x23\xA3"s + mdns::encode_name(host), true);
    const std::string txt = mdns::encode_record(osc, mdns::kTypeTxt, 4500, "\x09txtvers=1", true);
    const std::string address = mdns::encode_record(host, mdns::kTypeA, 120, "\x7F\0\0\1"s, true);

    const auto service = ask(kOsc, mdns::kTypePtr);
    CHECK(service.answers == std::vector{ptr});
    CHECK(service.additionals == std::vector{srv, txt, address});
    CHECK(ask(mdns::kServicesMeta, mdns::kTypePtr).answers.size() == 2);
    CHECK(ask(lower(osc), mdns::kTypeSrv).answers == std::vector{srv});
    CHECK(ask(lower(osc), mdns::kTypeTxt).answers == std::vector{txt});
    CHECK(ask(lower(osc), mdns::kTypeAny).answers == std::vector{srv, txt});
    CHECK(ask(lower(host), mdns::kTypeA).answers == std::vector{address});
    CHECK(ask("_http._tcp.local", mdns::kTypePtr).answered.empty());
    CHECK(ask("vrchat-client-ab12._oscjson._tcp.local", mdns::kTypeSrv).answers.empty());
    CHECK(ask(lower(http), mdns::kTypePtr).answers.empty());
    // VRChat's own lookup finds the HTTP port in it
    const auto reply = ask(kOscJson, mdns::kTypePtr);
    const auto found = mdns::parse_srv_records(mdns::build_response(reply.answers, reply.additionals));
    REQUIRE(found.size() == 1);
    CHECK(found[0].owner == http);
    CHECK(found[0].port == 4321);
}

TEST_CASE("the responder announces, answers each asker its way and says goodbye") {
    Network network;
    network.refuse_join = {"10.8.0.2"};
    auto ours = responder(network, {"127.0.0.1", "10.8.0.2", "192.168.1.5"});
    ours.start();
    const auto sent = [&network](size_t count) { return wait_until([&] { return network.all_sent().size() >= count; }); };
    const std::string announcement = mdns::build_response(ours.all_records(), {});
    CHECK(sent(2));
    CHECK(network.all_sent() == std::vector{std::pair("127.0.0.1"s, announcement), std::pair("192.168.1.5"s, announcement)});

    // A one-shot querier: its id and only our question come back, by unicast, with a short lifetime
    const mdns::Question json{kOscJson, mdns::kTypePtr, false};
    network.hear(query({json, {"_other._tcp.local", mdns::kTypePtr, false}}, 0x1234), 50000);
    CHECK(sent(3));
    const auto brief = ours.answer({json}, 10);
    CHECK(network.all_sent()[2] ==
          std::pair("192.168.1.20:50000"s, mdns::build_response(brief.answers, brief.additionals, 0x1234, {json})));

    // Multicast at most once a second per question; unicast questions always
    const auto full = ours.answer({json});
    const std::string reply = mdns::build_response(full.answers, full.additionals);
    network.hear("garbage");
    network.hear(query({json}));
    network.hear(query({json}));
    network.hear(query({{kOscJson, mdns::kTypePtr, true}}));
    CHECK(sent(6));
    const auto all = network.all_sent();
    CHECK(all[3] == std::pair("127.0.0.1"s, reply));
    CHECK(all[4] == std::pair("192.168.1.5"s, reply));
    CHECK(all[5] == std::pair("192.168.1.20:5353"s, reply));

    const double started = now_s();
    ours.stop();
    CHECK(now_s() - started < 0.5);
    CHECK(network.all_sent().back() == std::pair("192.168.1.5"s, mdns::build_response(ours.all_records(0), {})));
    CHECK(network.open == 0);

    network.refuse_join = {"127.0.0.1"};
    CHECK_THROWS(responder(network).start());
}

TEST_CASE("VRChat is looked for on every adapter that lets us") {
    Network network;
    network.hear(vrchat_answer(5555, "EyeTrackVR-ABC123"));  // another program
    network.hear(vrchat_answer(4321));
    SUBCASE("all of them") {
        CHECK(discover(network) == kFound);
        CHECK(network.joined == kInterfaces);
        REQUIRE(network.sent.size() == kInterfaces.size());
        CHECK(network.sent[0].second == mdns::build_query(kOscJson));
    }
    SUBCASE("some refuse") {
        network.refuse_join = {"10.8.0.2"};
        network.refuse_send = {"192.168.1.5"};
        CHECK(discover(network) == kFound);
        CHECK(network.sent.size() == 2);
    }
    SUBCASE("none can be joined: the system's default") {
        network.refuse_join = {kInterfaces.begin(), kInterfaces.end()};
        CHECK(discover(network) == kFound);
        REQUIRE(network.sent.size() == 1);
        CHECK(network.sent[0].first.empty());
    }
    SUBCASE("one receive fails") {
        network.incoming.push_front(std::nullopt);
        CHECK(discover(network) == kFound);
    }
    CHECK(network.open == 0);
}

TEST_CASE("a lookup that finds nothing ends") {
    Network network;
    const double started = now_s();
    SUBCASE("in time") { CHECK_FALSE(discover(network, 0.1)); }
    SUBCASE("when nothing can be sent") {
        network.refuse_send = {kInterfaces.begin(), kInterfaces.end()};
        CHECK_FALSE(discover(network, 5));
    }
    SUBCASE("on a dead socket") {
        network.incoming.assign(1000, std::nullopt);
        CHECK_FALSE(discover(network, 5));
        CHECK(network.incoming.size() > 900);
    }
    SUBCASE("when stopped") {
        Event stop;
        stop.set();
        CHECK_FALSE(discover(network, 5, &stop));
    }
    SUBCASE("when stopped while the system looks up this PC's name") {
        const auto looking = std::make_shared<Event>(), answer = std::make_shared<Event>();
        const auto hangs = [looking, answer] {
            looking->set();
            answer->wait_for(10);
            return kInterfaces;
        };
        Event stop;
        std::thread stopper([&] {
            CHECK(looking->wait_for(5));
            stop.set();
        });
        CHECK_FALSE(mdns::discover_vrchat_oscquery(5, &stop, mdns::kVrchatInstance, network.factory(), hangs));
        stopper.join();
        CHECK(network.sent.empty());
        answer->set();
    }
    SUBCASE("without a socket") {
        const mdns::SocketFactory none = []() -> std::unique_ptr<mdns::Socket> { throw std::runtime_error("no"); };
        CHECK_FALSE(mdns::discover_vrchat_oscquery(5, nullptr, "", none, [] { return kInterfaces; }));
    }
    CHECK(now_s() - started < 1.0);
}

TEST_CASE("the OSCQuery server tells VRChat where our receiver is") {
    CHECK(oscquery::build_tree(kEndpoints) == Json::parse(R"({"FULL_PATH": "/", "ACCESS": 0, "CONTENTS": {"avatar": {
        "FULL_PATH": "/avatar", "ACCESS": 0, "CONTENTS": {
            "change": {"FULL_PATH": "/avatar/change", "ACCESS": 2, "TYPE": "s", "DESCRIPTION": "Avatar change"},
            "parameters": {"FULL_PATH": "/avatar/parameters", "ACCESS": 0, "CONTENTS": {
                "etvr_recenter": {"FULL_PATH": "/avatar/parameters/etvr_recenter", "ACCESS": 2, "TYPE": "T",
                                  "DESCRIPTION": "recenter"}}}}}}})"));

    oscquery::Advertiser advertiser(osc_test::quiet_mdns);
    advertiser.start(45678, kEndpoints);
    const auto get = [&advertiser](const std::string& target, const char* method = "GET") {
        http::Request request;
        request.url = "http://127.0.0.1:" + std::to_string(advertiser.http_port()) + target;
        request.method = method;
        request.use_proxy = false;
        request.connect_timeout_s = 2;
        return http::default_client().send(request);
    };
    // A caller that connects and says nothing holds nobody up
    const net::TcpSocket silent = net::TcpSocket::connect(net::kLoopback, static_cast<uint16_t>(advertiser.http_port()), 2);
    CHECK_FALSE(advertiser.discovered());
    const Json host = get("/?HOST_INFO").json();
    CHECK(host["NAME"] == advertiser.instance());
    CHECK(host["OSC_IP"] == "127.0.0.1");
    CHECK(host["OSC_PORT"] == 45678);
    CHECK(host["OSC_TRANSPORT"] == "UDP");
    CHECK(advertiser.discovered());
    CHECK(get("/").json() == oscquery::build_tree(kEndpoints));
    CHECK(get("/avatar/").json()["FULL_PATH"] == "/avatar");
    CHECK(get("/avatar%2Fchange?type").json() == Json{{"TYPE", "s"}});
    CHECK(get("/avatar/change?RANGE").status == 204);
    for (const char* missing : {"/avatar/parameters/unknown", "/avatar/change/x", "/CONTENTS"}) CHECK(get(missing).status == 404);
    CHECK(get("/", "DELETE").status == 501);

    const double started = now_s();
    advertiser.stop();
    CHECK(now_s() - started < 0.6);
    CHECK_THROWS(get("/"));
}

TEST_CASE("without mDNS nothing is left running") {
    oscquery::Advertiser advertiser([]() -> std::unique_ptr<mdns::Socket> { throw std::runtime_error("port 5353"); });
    CHECK_THROWS(advertiser.start(45678, kEndpoints));
    CHECK_THROWS(net::TcpSocket::connect(net::kLoopback, static_cast<uint16_t>(advertiser.http_port()), 0.5));
}
