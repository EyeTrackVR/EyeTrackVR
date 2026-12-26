#include <algorithm>
#include <limits>
#include <map>
#include <mutex>

#include "doctest.h"
#include "osc/vrcft_client.hpp"
#include "osc_test_util.hpp"
#include "support.hpp"
#include "vrcft_golden.hpp"

using namespace etvr;
using namespace std::string_literals;
using osc_test::parameter;
using vrcft::AvatarInfo;
using vrcft::Shape;

namespace {

using Messages = std::map<std::string, OscArgs>;
const std::string kFace = "/tracking/face/v1", kGaze = "/tracking/eye/LeftRightPitchYaw", kLids = "/tracking/eye/EyesClosedAmount";
const std::string kJaw = "/avatar/parameters/v2/JawOpen";
const net::Endpoint kServer{"127.0.0.1", 9100};

vrcft::UnifiedTrackingData frame(double jaw = 1.0) {
    vrcft::UnifiedTrackingData data;
    data.shapes[Shape::JawOpen] = jaw;
    return data;
}

AvatarInfo avatar(const std::string& id, std::vector<vrcft::AvatarParameter> parameters = {}, std::optional<bool> full_face = {}) {
    return {id, "test", std::move(parameters), full_face};
}

void add(Messages& messages, const std::vector<std::string>& packets) {
    for (const std::string& packet : packets) {
        for (ParsedOscMessage& message : osc::parse(packet)) messages[message.address] = std::move(message.args);
    }
}

// VRChat as the client's lookups see it
struct FakeVrchat {
    std::mutex mutex;
    std::optional<net::Endpoint> server;
    std::optional<AvatarInfo> worn;           // what OSCQuery lists; nullopt: no answer
    std::map<std::string, AvatarInfo> disk;
    int discoveries = 0, fetches = 0, polls = 0;

    template <class Change>
    auto with(const Change& change) {
        std::lock_guard lock(mutex);
        return change(*this);
    }
    VrcftClientDeps deps() {
        VrcftClientDeps deps;
        deps.discover = [this](const Event*) {
            std::lock_guard lock(mutex);
            ++discoveries;
            return server;
        };
        deps.fetch_avatar = [this](const net::Endpoint&, const Event*) {
            std::lock_guard lock(mutex);
            ++fetches;
            return worn;
        };
        deps.fetch_avatar_id = [this](const net::Endpoint&, const Event*) {
            std::lock_guard lock(mutex);
            ++polls;
            return worn ? std::optional<std::string>(worn->id) : std::nullopt;
        };
        deps.load_avatar_config = [this](const std::string& id) {
            std::lock_guard lock(mutex);
            const auto found = disk.find(id);
            return found == disk.end() ? std::nullopt : std::optional<AvatarInfo>(found->second);
        };
        deps.avatar_poll_s = 0.02;
        deps.discover_retry_s = 0.02;
        return deps;
    }
    VrcftClientOptions options() {
        VrcftClientOptions options;
        options.recv_port = 0;
        options.send_port = osc_test::free_udp_port();
        options.deps = deps();
        return options;
    }
};

// A client that is not started: no sockets, ticks by hand
struct ClientTest {
    FakeVrchat vrchat;
    VrcftClient client;
    explicit ClientTest(VrcftClientOptions options = {}) : client([&] {
        options.deps = vrchat.deps();
        return std::move(options);
    }()) {}
    Messages tick(const vrcft::UnifiedTrackingData& data) {
        client.update_tracking(data);
        return tick();
    }
    Messages tick() {
        Messages messages;
        add(messages, client.collect_packets());
        return messages;
    }
    void wear(AvatarInfo info) {
        const std::string id = info.id;
        vrchat.disk[id] = std::move(info);
        client.dispatch(kAvatarChangeAddress, {id});
    }
    void full_face(bool on) { client.dispatch(kFullFaceAddress, {on}); }
};

std::string worn_id(const VrcftClient& client) {
    const auto avatar = client.avatar();
    return avatar ? avatar->id : "";
}

struct Listener {
    net::UdpSocket socket;
    Listener() { socket.bind(net::kLoopback, 0); }
    int port() const { return socket.local().port; }
    // When a send arrived, with everything that came with it
    std::optional<double> next(Messages& messages, double timeout_s = 2.0) {
        auto packet = socket.receive(timeout_s);
        if (!packet) return std::nullopt;
        const double arrived = now_s();
        for (; packet; packet = socket.receive(0.02)) add(messages, {packet->data});
        return arrived;
    }
};

}  // namespace

TEST_CASE("held values go to the addresses of the avatar that loads") {
    ClientTest t;
    const Messages unknown = t.tick(frame(0.5));
    CHECK(unknown.size() == 2);  // no avatar known: only VRChat's own eye tracking
    CHECK(unknown.count(kGaze));
    CHECK(unknown.count(kLids));
    t.wear(avatar("avtr_jaw", {parameter("v2/JawOpen"), parameter("v2/EyeLidLeft")}));
    CHECK(t.tick()[kJaw] == OscArgs{0.5});
    CHECK(t.tick(frame(0.5)).empty());  // only changes

    // It animates its own lids, but has no gaze parameters
    vrcft::UnifiedTrackingData data = frame(0.5);
    data.left.openness = 0.5;
    data.left.gaze_x = 0.25;
    const Messages sent = t.tick(data);
    CHECK_FALSE(sent.count(kLids));
    CHECK(sent.count(kGaze));
    CHECK(sent.count("/avatar/parameters/v2/EyeLidLeft"));
}

TEST_CASE("frames that are not numbers leave the last values") {
    ClientTest t;
    t.wear(avatar("avtr", {parameter("v2/JawOpen"), parameter("v2/JawX")}));
    t.tick(frame(0.5));
    vrcft::UnifiedTrackingData data = frame(std::numeric_limits<double>::quiet_NaN());
    data.left.gaze_x = data.left.openness = std::numeric_limits<double>::quiet_NaN();
    CHECK(t.tick(data).empty());
    CHECK(t.tick(frame(0.75)).size() == 1);
}

TEST_CASE("the native face payload is sent only to avatars that take it") {
    ClientTest t;
    CHECK_FALSE(t.tick(frame()).count(kFace));
    t.full_face(true);
    Messages sent = t.tick(frame());
    REQUIRE(sent.count(kFace));
    CHECK(std::get<OscBytes>(sent[kFace][0])[36] == 255);  // the jaw
    CHECK_FALSE(t.tick(frame()).count(kFace));
    t.full_face(false);
    CHECK_FALSE(t.tick(frame(0.5)).count(kFace));
    t.full_face(true);
    CHECK(t.tick(frame(0.5)).count(kFace));
    t.wear(avatar("avtr_new"));
    CHECK_FALSE(t.tick(frame(0.25)).count(kFace));
    t.wear(avatar("avtr_face", {}, true));  // OSCQuery said so
    CHECK(t.tick(frame(0.25)).count(kFace));

    VrcftClientOptions off;
    off.native_face = false;
    ClientTest disabled(std::move(off));
    disabled.full_face(true);
    CHECK_FALSE(disabled.tick(frame()).count(kFace));
}

TEST_CASE("what OSC said about the face beats a stale OSCQuery answer") {
    FakeVrchat vrchat;
    Event looking, answer;
    VrcftClientOptions options = vrchat.options();
    options.deps.load_avatar_config = [&](const std::string& id) {
        looking.set();
        answer.wait_for(5);
        return avatar(id, {}, true);  // of the avatar before
    };
    VrcftClient client(options);
    client.notify_avatar_change("avtr_plain");
    CHECK(looking.wait_for(5));
    client.notify_full_face_tracking(false);
    answer.set();
    CHECK(wait_until([&] { return worn_id(client) == "avtr_plain"; }));
    client.update_tracking(frame());
    Messages sent;
    add(sent, client.collect_packets());
    CHECK_FALSE(sent.count(kFace));
}

TEST_CASE("only the newest of several avatar changes counts") {
    FakeVrchat vrchat;
    vrchat.server = kServer;
    Event looking;
    VrcftClientOptions options = vrchat.options();
    options.deps.fetch_avatar = [&](const net::Endpoint&, const Event* stop) -> std::optional<AvatarInfo> {
        if (vrchat.with([](FakeVrchat& v) { return ++v.fetches; }) > 1) return avatar("avtr_second", {parameter("v2/JawOpen")});
        looking.set();
        REQUIRE(stop);
        stop->wait_for(5);
        return std::nullopt;
    };
    options.deps.fetch_avatar_id = [](const net::Endpoint&, const Event*) { return "avtr_second"s; };
    options.use_oscquery = true;
    VrcftClient client(options);
    client.start();
    CHECK(looking.wait_for(5));  // the first look after discovery hangs until stop
    const double started = now_s();
    client.stop();
    CHECK(now_s() - started < 0.5);
    CHECK_FALSE(client.avatar());
    client.start();
    CHECK(wait_until([&] { return worn_id(client) == "avtr_second"; }));

    // A forwarded change ends the lookup of the one before
    Event first_running;
    std::atomic<bool> first_cancelled{false};
    options.deps.load_avatar_config = [](const std::string& id) { return avatar(id); };
    options.deps.fetch_avatar = [&](const net::Endpoint&, const Event* stop) -> std::optional<AvatarInfo> {
        if (first_running.is_set()) return std::nullopt;
        first_running.set();
        first_cancelled = stop->wait_for(5);
        return std::nullopt;
    };
    options.deps.discover_retry_s = options.deps.avatar_poll_s = 30;
    VrcftClient forwarded(options);
    forwarded.start();
    CHECK(first_running.wait_for(5));
    forwarded.notify_avatar_change("avtr_a");
    forwarded.notify_avatar_change("avtr_b");
    CHECK(wait_until([&] { return worn_id(forwarded) == "avtr_b"; }));
    forwarded.stop();
    CHECK(first_cancelled);
}

TEST_CASE("an avatar listed without parameters is read from disk, or looked up again") {
    FakeVrchat vrchat;
    vrchat.server = kServer;
    vrchat.worn = avatar("avtr_loading", {}, true);
    SUBCASE("disk") {
        vrchat.disk["avtr_loading"] = avatar("avtr_loading", {parameter("v2/EyeLeftX")});
        VrcftClient client(vrchat.options());
        client.start();
        CHECK(wait_until([&] { return worn_id(client) == "avtr_loading"; }));
        CHECK(client.avatar()->parameters.size() == 1);
        CHECK(client.avatar()->full_face_tracking == true);  // OSCQuery's
    }
    SUBCASE("again") {
        const osc_test::LogCapture log;
        VrcftClientOptions options = vrchat.options();
        options.recv_port = osc_test::free_udp_port();
        VrcftClient client(options);
        client.start();
        CHECK_FALSE(client.polls_avatar());
        CHECK(wait_until([&] { return vrchat.with([](FakeVrchat& v) { return v.fetches; }) >= 4; }));
        CHECK(log.text().find("Avatar avtr_loading") == log.text().rfind("Avatar avtr_loading"));  // logged once
        vrchat.with([](FakeVrchat& v) { return v.worn = avatar("avtr_loading", {parameter("v2/JawOpen")}); });
        CHECK(wait_until([&] { return !client.avatar()->parameters.empty(); }));
        const int fetches = vrchat.with([](FakeVrchat& v) { return v.fetches; });
        sleep_s(0.1);
        CHECK(vrchat.with([](FakeVrchat& v) { return v.fetches; }) == fetches);  // complete, and VRChat tells about changes
        CHECK(vrchat.polls == 0);
    }
}

TEST_CASE("without a receive port of its own the client asks VRChat for the avatar") {
    net::UdpSocket other_app;
    other_app.bind(net::kLoopback, 0);
    for (const int port : {0, static_cast<int>(other_app.local().port), 70000}) {
        CAPTURE(port);
        FakeVrchat vrchat;
        vrchat.server = kServer;
        vrchat.worn = avatar("avtr_old", {parameter("v2/JawOpen")});
        VrcftClientOptions options = vrchat.options();
        options.recv_port = port;
        VrcftClient client(options);
        client.start();
        CHECK(client.polls_avatar());
        CHECK(wait_until([&] { return worn_id(client) == "avtr_old"; }));
        vrchat.with([](FakeVrchat& v) { return v.worn = avatar("avtr_new", {parameter("v2/JawOpen")}); });
        CHECK(wait_until([&] { return worn_id(client) == "avtr_new"; }));
        // VRChat quits: it is looked for again
        const int discoveries = vrchat.with([](FakeVrchat& v) {
            v.worn.reset();
            return v.discoveries;
        });
        CHECK(wait_until([&] { return vrchat.with([](FakeVrchat& v) { return v.discoveries; }) > discoveries; }));
        CHECK(worn_id(client) == "avtr_new");
        client.stop();
        CHECK_FALSE(client.polls_avatar());
    }
}

TEST_CASE("VRChat missing is logged once, and only while no avatar is known") {
    const osc_test::LogCapture log;
    const auto run = [](const std::function<void(VrcftClient&)>& before) {
        FakeVrchat vrchat;
        VrcftClientOptions options = vrchat.options();
        options.deps.load_avatar_config = [](const std::string& id) { return avatar(id); };
        VrcftClient client(options);
        before(client);
        client.start();
        CHECK(wait_until([&] { return vrchat.with([](FakeVrchat& v) { return v.discoveries; }) >= 3; }));
    };
    run([](VrcftClient& client) { client.dispatch(kAvatarChangeAddress, {"avtr_loaded"s}); });
    CHECK_FALSE(log.has("VRChat OSCQuery not found"));
    run([](VrcftClient&) {});
    const std::string text = log.text();
    CHECK(text.find("VRChat OSCQuery not found") != std::string::npos);
    CHECK(text.find("VRChat OSCQuery not found") == text.rfind("VRChat OSCQuery not found"));
}

TEST_CASE("the log says which way the eyes go") {
    ClientTest t;
    const auto line = [&t](std::vector<vrcft::AvatarParameter> parameters) {
        const osc_test::LogCapture log;
        t.wear(avatar("avtr_a", std::move(parameters)));
        return log.text();
    };
    CHECK(line({parameter("EyeLeftX"), parameter("EyeLidLeft")}).find("not sent: the avatar has its own eye parameters") !=
          std::string::npos);
    CHECK(line({parameter("EyeLeftX")}).find("sent for eyelids:") != std::string::npos);
    CHECK(line({parameter("JawOpen")}).find("sent for gaze and eyelids:") != std::string::npos);
}

TEST_CASE("avatar changes arrive on the receive port, garbage does not hurt it") {
    FakeVrchat vrchat;
    vrchat.disk["avtr_rx"] = avatar("avtr_rx", {parameter("v2/JawOpen")});
    VrcftClientOptions options = vrchat.options();
    options.recv_port = osc_test::free_udp_port();
    options.use_oscquery = false;
    VrcftClient client(options);
    client.start();
    net::UdpSocket sender;
    const net::Endpoint to{net::kLoopback, static_cast<uint16_t>(options.recv_port)};
    sender.send_to(to, "#bundle\0\0\0\0\0\0\0\0\1\xFF\xFF\xFF\xF4\0\0\0\0"s);
    sender.send_to(to, osc::encode_message(kAvatarChangeAddress, {"avtr_unknown"s}));
    sender.send_to(to, osc::encode_message(kAvatarChangeAddress, {3}));
    sender.send_to(to, osc::encode_message(kAvatarChangeAddress, {"avtr_rx"s}));
    CHECK(wait_until([&] { return worn_id(client) == "avtr_rx"; }));
}

TEST_CASE("a frame is sent at once, but not faster than the rate, and idle ticks send what became known") {
    FakeVrchat vrchat;
    vrchat.disk["avtr"] = avatar("avtr", {parameter("v2/JawOpen")});
    Listener listener;
    VrcftClientOptions options = vrchat.options();
    options.send_host = "localhost";
    options.send_port = listener.port();
    options.rate = 4;
    options.use_oscquery = false;
    VrcftClient client(options);
    client.start();
    Messages sent;
    client.update_tracking(frame(0.25));
    const auto first = listener.next(sent);
    REQUIRE(first);
    CHECK_FALSE(sent.count(kJaw));

    for (const double jaw : {0.125, 0.75, 0.5}) client.update_tracking(frame(jaw));
    client.dispatch(kAvatarChangeAddress, {"avtr"s});
    const auto second = listener.next(sent);
    REQUIRE(second);
    CHECK(*second - *first >= 0.2);
    CHECK(sent[kJaw] == OscArgs{0.5});  // the newest frame

    sleep_s(0.35);
    const double updated = now_s();
    client.update_tracking(frame(1.0));
    const auto third = listener.next(sent);
    REQUIRE(third);
    CHECK(*third - updated < 0.15);

    // Tracking has stopped; the held values still go out
    client.dispatch("/vrcft/settings/forceRelevant", {true});
    sent.clear();
    CHECK(listener.next(sent));
    CHECK(sent.count("/avatar/parameters/v2/MouthClosed"));
}

TEST_CASE("a failing send is logged once in a while and does not end the output") {
    const osc_test::LogCapture log;
    FakeVrchat vrchat;
    VrcftClientOptions options = vrchat.options();
    options.send_host = "255.255.255.255";  // refused without the broadcast option
    options.use_oscquery = false;
    VrcftClient client(options);
    client.start();
    for (int i = 0; i < 15; ++i) {
        vrcft::UnifiedTrackingData data;
        data.left.gaze_x = i / 100.0;
        client.update_tracking(data);
        sleep_s(0.012);
    }
    client.stop();
    const std::string text = log.text();
    CHECK(text.find("OSC send to 255.255.255.255") != std::string::npos);
    CHECK(text.find("OSC send to") == text.rfind("OSC send to"));
}

TEST_CASE("stop does not wait for the pause after a failed lookup") {
    FakeVrchat vrchat;
    VrcftClientOptions options = vrchat.options();
    options.deps.discover_retry_s = 30;
    VrcftClient client(options);
    client.start();
    CHECK(wait_until([&] { return vrchat.with([](FakeVrchat& v) { return v.discoveries; }) > 0; }));
    const double started = now_s();
    client.stop();
    client.stop();
    CHECK(now_s() - started < 0.5);
}
