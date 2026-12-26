#include <algorithm>
#include <stdexcept>

#include "doctest.h"
#include "osc/osc.hpp"
#include "osc/vrcft_app.hpp"
#include "osc_test_util.hpp"
#include "support.hpp"

using namespace etvr;
using namespace std::string_literals;
using osc_test::Sent;

namespace {

constexpr int kVrchatPort = 9100, kModulePort = 9101, kFoveationTestPort = 9102;  // recorded only
const std::string kEyeX = "/avatar/parameters/v2/EyeX";

OscMessage eye(double x, EyeId id = EyeId::Right) {
    EyeInfo info;
    info.x = x;
    info.blink = 1.0;
    return EyeInfoMessage{id, info};
}

struct ManagerTest {
    osc_test::TestConfig test;
    ConfigStore& store = test.store;
    osc_test::FakeNetwork network;
    OscQueue queue{100};
    OscHooks hooks;
    OscDeps deps;
    std::unique_ptr<OscManager> manager;

    explicit ManagerTest(std::function<void(Settings&)> change = {}) {
        test.set([](Settings& s) { s.gui_osc_vrcft_v2 = true; });
        if (change) test.set(change);
        deps.open_client = network.factory();
        deps.open_responder = osc_test::quiet_mdns;
        deps.resolve_target = [](bool, const Event*) -> streaming_target::Target { return {"127.0.0.1", "test"}; };
        deps.vrcft.discover = [](const Event*) { return std::nullopt; };
        deps.vrcft.load_avatar_config = [](const std::string&) { return std::nullopt; };
        deps.foveation_port = kFoveationTestPort;
        deps.foveation_mutex = "Local\\eyetrackvr-osc-gaze-test-manager";
        deps.gaze_memory_name = test.memory_name();
    }
    OscManager& make() {
        manager = std::make_unique<OscManager>(store, queue, hooks, deps);
        return *manager;
    }
    OscManager& start() {
        make().start();
        return *manager;
    }
    // As the settings page does it
    void change(const Json& settings) {
        store.update(settings);
        manager->update(settings);
    }
    bool sent(int port, const std::string& address, double value) {
        return wait_until([&] {
            const auto all = network.sent(port);
            return std::find(all.begin(), all.end(), Sent{address, {value}}) != all.end();
        });
    }
};

}  // namespace

TEST_CASE("eye samples go to VRChat, or to the module in its mode, and commands always to the module") {
    ManagerTest t;
    t.start();
    t.queue.push_latest(eye(0.4));
    t.queue.push_latest(VrcftModuleMessage{"set", "threshold", OscArg(int32_t{0})});
    CHECK(t.sent(kVrchatPort, kEyeX, 0.4));
    CHECK(wait_until([&] { return t.network.count(kModulePort, "/command/set/threshold/") == 1; }));
    CHECK(t.network.count(kModulePort, kEyeX) == 0);

    t.change({{"gui_use_module", true}});
    t.queue.push_latest(eye(0.5));
    t.queue.push_latest(EyebrowMessage{EyeId::Right, 0.75});
    CHECK(t.sent(kModulePort, kEyeX, 0.5));
    CHECK(t.sent(kModulePort, "/avatar/parameters/v2/BrowExpression", 0.75));  // the module reads 0..1
    t.manager->shutdown();
    CHECK(t.network.count(kVrchatPort, "/avatar/parameters/v2/BrowExpression") == 0);
}

TEST_CASE("an endpoint that cannot be used leaves the others working") {
    const osc_test::LogCapture log;
    ManagerTest t([](Settings& s) { s.gui_osc_address = "no-such-host.invalid"; });
    const auto open = t.deps.open_client;
    t.deps.open_client = [open](const std::string& host, int port) {
        if (host == "no-such-host.invalid") throw std::runtime_error("unknown host");
        return open(host, port);
    };
    t.start();
    t.queue.push_latest(eye(0.4));
    t.queue.push_latest(VrcftModuleMessage{"set", "x", OscArg(1.0)});
    CHECK(t.sent(kModulePort, "/command/set/x/", 1.0));
    CHECK(log.has("VRChat OSC output disabled: cannot send to no-such-host.invalid:9100 (unknown host)"));
    t.change({{"gui_osc_port", 70000}});
    CHECK(wait_until([&] { return log.has("not in the range 1-65535"); }));
}

TEST_CASE("one failing message does not stop the output") {
    const osc_test::LogCapture log;
    ManagerTest t;
    int calls = 0;
    std::vector<bool> single;
    t.hooks.on_eye_info = [&](EyeId, const EyeInfo&, bool single_eye) {
        single.push_back(single_eye);
        if (++calls == 1) throw std::runtime_error("boom");
    };
    t.start();
    t.queue.push_latest(eye(0.3));
    t.queue.push_latest(eye(0.4));
    CHECK(t.sent(kVrchatPort, kEyeX, 0.4));
    CHECK(log.has("Failed to send OSC message EYE_INFO: boom"));
    t.manager->shutdown();
    CHECK(t.network.count(kVrchatPort, kEyeX) == 1);
    CHECK(single == std::vector<bool>{true, true});
}

TEST_CASE("the sender restarts when a setting it was built from changes, and only then") {
    ManagerTest t;
    t.start();
    t.queue.push_latest(eye(0.1));
    REQUIRE(t.sent(kVrchatPort, kEyeX, 0.1));
    const size_t clients = t.network.opened().size();
    CHECK(clients == 2);
    t.change({{"gui_osc_port", kVrchatPort}, {"gui_osc_address", "127.0.0.1"}});  // named but the same
    t.change({{"gui_flip_y_axis", true}});
    CHECK(t.network.opened().size() == clients);

    const std::pair<Json, std::string> changes[] = {
        {{{"gui_osc_port", 9200}}, "127.0.0.1:9200"},
        {{{"gui_osc_address", " localhost "}}, "localhost:9200"},
        {{{"gui_VRCFTModulePort", 9201}}, "127.0.0.1:9201"},
        {{{"gui_VRCFTModuleIPAddress", "127.0.0.2"}}, "127.0.0.2:9201"},
        {{{"gui_foveation_gaze", true}}, "127.0.0.1:9102"},
    };
    for (const auto& [change, client] : changes) {
        CAPTURE(client);
        t.change(change);
        CHECK(wait_until([&, expected = client] {
            const auto opened = t.network.opened();
            return std::find(opened.begin(), opened.end(), expected) != opened.end();
        }));
    }
    size_t before = t.network.opened().size();
    for (const Json& change : {Json{{"gui_pyvrcft_native_face", false}}, Json{{"gui_babble_port", 9202}}}) {
        t.change(change);
        CHECK(wait_until([&] { return t.network.opened().size() >= before + 3; }));
        before = t.network.opened().size();
    }
    // Live settings need no restart
    t.change({{"gui_osc_vrcft_v2", false}, {"gui_vrc_native", true}});
    t.queue.push_latest(eye(0.2));
    CHECK(wait_until([&] { return t.network.count(9200, "/tracking/eye/LeftRightVec") == 1; }));
    CHECK(t.network.opened().size() == before);
}

TEST_CASE("foveation gaze goes out next to any mode, and only where it can work") {
    ManagerTest t([](Settings& s) { s.gui_foveation_gaze = true; });
    std::atomic<bool> supported{true};
    t.hooks.foveation_supported = [&] { return supported.load(); };
    t.start();
    t.queue.push_latest(eye(0.5));
    CHECK(wait_until([&] { return t.network.count(kFoveationTestPort, kFoveationAddress) == 1; }));
    CHECK(t.sent(kVrchatPort, kEyeX, 0.5));
    supported = false;
    t.change({{"gui_use_module", true}});  // any restart
    t.queue.push_latest(eye(0.6));
    CHECK(t.sent(kModulePort, kEyeX, 0.6));
    CHECK(t.network.count(kFoveationTestPort, kFoveationAddress) == 1);
}

TEST_CASE("a name lookup that hangs delays neither a change nor the exit") {
    ManagerTest t([](Settings& s) { s.gui_osc_address = "slow.example"; });
    const auto release = std::make_shared<Event>();
    t.deps.open_client = [release](const std::string& host, int) -> std::unique_ptr<OscClient> {
        if (host == "slow.example") release->wait_for(20);
        throw std::runtime_error("unknown host");
    };
    const double start = now_s();
    t.start();
    t.change({{"gui_osc_port", 9300}});
    t.manager->shutdown();
    CHECK(now_s() - start < 5.0);
    release->set();
}

TEST_CASE("the receiver follows its settings and an edited address") {
    ManagerTest t([](Settings& s) {
        s.gui_ROSC = true;
        s.gui_osc_oscquery = false;
    });
    std::atomic<int> pressed{0};
    OscManager& manager = t.make();
    CHECK_THROWS_AS(manager.add_setting_listeners("gui_no_such_setting", {}), std::out_of_range);
    manager.add_setting_listeners("gui_osc_recenter_address", {[&](const OscArgs& args) { pressed += single_bool(args).value_or(false); }});
    t.change({{"gui_osc_recenter_address", "/before/start"}});
    CHECK_FALSE(manager.receiver_port());
    manager.start();
    const int fixed = t.store.get()->settings.gui_osc_receiver_port;
    CHECK(manager.receiver_port() == fixed);
    auto vrchat = open_osc_client(net::kLoopback, fixed);
    vrchat->send_message("/before/start", {true});
    CHECK(wait_until([&] { return pressed == 1; }));

    t.change({{"gui_osc_recenter_address", "/avatar/parameters/mine"}});
    vrchat->send_message("/before/start", {true});
    vrchat->send_message("/avatar/parameters/mine", {true});
    CHECK(wait_until([&] { return pressed == 2; }));

    // Any free port instead: the old one is released, and VRChat is told of a new address through a restart
    t.change({{"gui_osc_oscquery", true}});
    REQUIRE(manager.receiver_port());
    CHECK(manager.receiver_port() != fixed);
    net::UdpSocket().bind(net::kLoopback, static_cast<uint16_t>(fixed));
    t.change({{"gui_osc_recenter_address", "/avatar/parameters/other"}});
    REQUIRE(manager.receiver_port());
    open_osc_client(net::kLoopback, *manager.receiver_port())->send_message("/avatar/parameters/other", {true});
    CHECK(wait_until([&] { return pressed == 3; }));

    t.change({{"gui_ROSC", false}});
    CHECK_FALSE(manager.receiver_port());
    t.change({{"gui_ROSC", true}});
    CHECK(manager.receiver_port());
    manager.shutdown();
    CHECK_FALSE(manager.receiver_port());
    t.change({{"gui_osc_oscquery", false}});
    CHECK_FALSE(manager.receiver_port());
}

TEST_CASE("the auto address starts from the Steam logs and follows the PC") {
    ManagerTest t([](Settings& s) { s.gui_osc_address = "auto"; });
    struct Lookup {
        std::mutex mutex;
        std::string address = "192.0.2.1";
        std::vector<bool> used_mdns;
        bool fail = false;
    } lookup;
    t.deps.auto_check_interval_s = 0.005;
    t.deps.resolve_target = [&](bool use_mdns, const Event*) -> streaming_target::Target {
        std::lock_guard lock(lookup.mutex);
        lookup.used_mdns.push_back(use_mdns);
        if (lookup.fail) throw std::runtime_error("log file vanished");
        return {lookup.address, "test"};
    };
    const auto rounds = [&] {
        std::lock_guard lock(lookup.mutex);
        return lookup.used_mdns.size();
    };
    OscManager& manager = t.make();
    CHECK(manager.target_address() == "192.0.2.1");
    CHECK(lookup.used_mdns == std::vector<bool>{false});
    manager.start();
    CHECK(wait_until([&] { return rounds() > 5 && t.network.opened().size() == 2; }));
    CHECK(t.network.opened()[0] == "192.0.2.1:9100");
    {
        std::lock_guard lock(lookup.mutex);
        CHECK(lookup.used_mdns.back());
        lookup.fail = true;
    }
    const size_t failing_from = rounds();
    CHECK(wait_until([&] { return rounds() > failing_from + 2; }));
    CHECK(t.network.opened().size() == 2);  // the same PC, or a failed lookup: no restart
    {
        std::lock_guard lock(lookup.mutex);
        lookup.fail = false;
        lookup.address = "192.0.2.2";
    }
    CHECK(wait_until([&] { return t.network.opened().size() == 4; }));
    CHECK(t.network.opened()[2] == "192.0.2.2:9100");
    t.change({{"gui_osc_address", " 192.0.2.3 "}});
    CHECK(manager.target_address() == "192.0.2.3");
    manager.shutdown();  // the watcher uses lookup
}

TEST_CASE("integrations are synced one at a time, the newest value last, and closed after that") {
    ManagerTest t([](Settings& s) { s.gui_foveation_gaze = true; });
    std::mutex mutex;
    std::vector<std::string> calls;
    Event first_running, release;
    t.hooks.sync_integrations = [&](bool enabled) {
        {
            std::lock_guard lock(mutex);
            calls.push_back(enabled ? "on" : "off");
        }
        first_running.set();
        release.wait_for(5);
    };
    t.hooks.close_integrations = [&] {
        std::lock_guard lock(mutex);
        calls.push_back("close");
    };
    OscManager& manager = t.start();
    REQUIRE(first_running.wait_for(5));
    t.change({{"gui_foveation_gaze", false}});
    t.change({{"gui_foveation_gaze", true}});
    t.change({{"gui_foveation_gaze", false}});
    t.change({{"gui_flip_y_axis", true}});
    release.set();
    manager.shutdown();
    manager.shutdown();
    CHECK(calls == std::vector<std::string>{"on", "off", "close"});
}

TEST_CASE("the built-in VRCFT output sends to VRChat and hears about avatar changes") {
    net::UdpSocket vrchat;
    vrchat.bind(net::kLoopback, 0);
    const int port = vrchat.local().port;
    ManagerTest t([port](Settings& s) {
        s.gui_osc_vrcft_v2 = false;
        s.gui_pyvrcft = true;
        s.gui_osc_port = port;
        s.gui_ROSC = true;
        s.gui_osc_oscquery = false;
    });
    std::mutex mutex;
    std::vector<std::string> avatars;
    t.deps.vrcft.load_avatar_config = [&](const std::string& id) -> std::optional<vrcft::AvatarInfo> {
        std::lock_guard lock(mutex);
        avatars.push_back(id);
        return std::nullopt;
    };
    OscManager& manager = t.start();
    CHECK(manager.babble_state() == BabbleState::Off);
    // Until the first sample nothing is sent for the eyes: keep looking down and right
    std::map<std::string, OscArgs> received;
    const std::string gaze = "/tracking/eye/LeftRightPitchYaw", lids = "/tracking/eye/EyesClosedAmount";
    CHECK(wait_until([&] {
        EyeInfo info;
        info.x = 0.25;
        info.y = -0.5;
        info.blink = 0.75;
        t.queue.push_latest(EyeInfoMessage{EyeId::Right, info});
        if (const auto packet = vrchat.receive(0.05)) {
            for (auto& message : osc::parse(packet->data)) received[message.address] = std::move(message.args);
        }
        return received.count(gaze) && std::get<double>(received[gaze][1]) > 0 && received.count(lids);
    }));
    REQUIRE(received.count(gaze));
    CHECK(std::get<double>(received[gaze][0]) > 0);  // down
    CHECK(received[lids] == OscArgs{0.0});
    CHECK(t.network.sent(port).empty());  // no classic parameters next to it

    open_osc_client(net::kLoopback, *manager.receiver_port())->send_message("/avatar/change", {"avtr_test"s});
    CHECK(wait_until([&] {
        std::lock_guard lock(mutex);
        return std::find(avatars.begin(), avatars.end(), "avtr_test") != avatars.end();
    }));
    const int babble_port = osc_test::free_udp_port();
    t.change({{"gui_babble", true}, {"gui_babble_port", babble_port}});
    CHECK(wait_until([&] { return manager.babble_state() == BabbleState::Waiting; }));

    // VRCFaceTracking's output instead: everything goes to the module
    t.change(vrcft_app::output_settings());
    t.queue.clear();
    t.queue.push_latest(eye(0.4));
    CHECK(t.sent(kModulePort, kEyeX, 0.4));
    CHECK(manager.babble_state() == BabbleState::Off);
    manager.shutdown();
}

TEST_CASE("local mouth weights share the native face payload and yield to Babble") {
    net::UdpSocket vrchat;
    vrchat.bind(net::kLoopback, 0);
    ManagerTest t([&](Settings& s) {
        s.gui_osc_vrcft_v2 = false;
        s.gui_pyvrcft = s.gui_ROSC = true;
        s.gui_osc_oscquery = false;
        s.gui_osc_port = vrchat.local().port;
    });
    t.store.edit([](Config& c) { c.face_camera = std::make_shared<CameraConfig>(); });
    OscManager& manager = t.start();
    REQUIRE(manager.receiver_port());
    const auto avatar = open_osc_client(net::kLoopback, *manager.receiver_port());
    const auto jaw = [&](double value, int expected) {
        return wait_until([&] {
            avatar->send_message(kFullFaceAddress, {true});
            manager.output_camera_face({{vrcft::Shape::JawOpen, value}}, value > 0);
            t.queue.push_latest(eye(0.1));
            const auto packet = vrchat.receive(0.05);
            if (!packet) return false;
            for (const auto& message : osc::parse(packet->data)) {
                if (message.address != "/tracking/face/v1") continue;
                const auto& bytes = std::get<OscBytes>(message.args.at(0));
                if (bytes.at(vrcft::kFaceV1EyeKeys + static_cast<size_t>(vrcft::Shape::JawOpen)) == expected) return true;
            }
            return false;
        }, 3);
    };
    CHECK(jaw(1, 255));
    CHECK(jaw(0, 0));
    const int port = osc_test::free_udp_port();
    t.change({{"gui_babble", true}, {"gui_babble_port", port}});
    REQUIRE(wait_until([&] { return manager.babble_state() == BabbleState::Waiting; }));
    CHECK(jaw(1, 0));
    open_osc_client(net::kLoopback, port)->send_message("/jawOpen", {1.0});
    REQUIRE(wait_until([&] { return manager.babble_state() == BabbleState::Receiving; }));
    CHECK(jaw(0, 255));
}

TEST_CASE("the built-in VRCFT output is not started without a usable address") {
    const osc_test::LogCapture log;
    ManagerTest t([](Settings& s) {
        s.gui_osc_vrcft_v2 = false;
        s.gui_pyvrcft = true;
        s.gui_osc_port = 99999;
    });
    t.start();
    CHECK(wait_until([&] { return log.has("pyVRCFT sender not started: VRChat OSC endpoint is invalid"); }));
    t.queue.push_latest(eye(0.4));
    t.queue.push_latest(VrcftModuleMessage{"set", "x", OscArg(1.0)});
    CHECK(t.sent(kModulePort, "/command/set/x/", 1.0));
}
