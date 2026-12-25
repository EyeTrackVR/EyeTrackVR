// The companion process: its loop against a stand-in SteamVR, and both ends of its connection
#include <atomic>
#include <mutex>
#include <thread>

#include "doctest.h"
#include "fake_openvr.hpp"
#include "platform/net.hpp"
#include "vr/dfr.hpp"
#include "vr/dfr_monitor.hpp"

using namespace etvr;
using namespace etvr::dfr_monitor;

namespace {

Options options_for(FakeSteamVr& steam) {
    Options options;
    options.open = [&steam] { return std::make_unique<FakeSession>(steam); };
    options.exe_of = [](int pid) { return pid == 4243 ? "C:\\Games\\pavlov.exe" : "C:\\Games\\hlvr.exe"; };
    options.read_gaze = [] { return std::nullopt; };
    options.scene_poll_s = options.tick_s = options.marker_tick_s = 0.002;
    return options;
}

template <class Condition>
bool until(const Condition& condition) {
    for (const double end = now_s() + 5; now_s() < end; sleep_s(0.001)) {
        if (condition()) return true;
    }
    return false;
}

Json state_message(bool dfr_available = true) {
    dashboard::PanelState state;
    state.dfr_available = dfr_available;
    state.dfr_key = "steam.app.546560";
    return dashboard::to_json(state);
}

const Json kScene = {{"type", "scene"}, {"pid", 4242}, {"key", "steam.app.546560"}, {"name", "Half-Life: Alyx"}, {"exe", "C:\\Games\\hlvr.exe"}};

struct FakeChild final : process::Child {
    std::atomic<bool> ended{false};
    std::atomic<int> kills{0};
    int pid() const override { return 1; }
    std::optional<int> poll() override { return ended ? std::optional(0) : std::nullopt; }
    std::optional<int> wait(double) override { return poll(); }
    void terminate() override {}
    void kill() override { ++kills; }
};

// Messages from the companion's reader thread
struct Inbox {
    std::mutex mutex;
    std::vector<Json> messages;
    dfr::Companion::OnMessage sink() {
        return [this](Json message) {
            std::lock_guard lock(mutex);
            messages.push_back(std::move(message));
        };
    }
    std::vector<Json> all() {
        std::lock_guard lock(mutex);
        return messages;
    }
    bool last_is(const Json& message) {
        const auto now = all();
        return !now.empty() && now.back() == message;
    }
};

}  // namespace

TEST_CASE("the companion names the game in front") {
    FakeSteamVr steam;
    std::vector<Json> sent;
    Event stop;
    BoundedQueue<Json> inbox(8);
    const auto emit = [&](const Json& message) {
        sent.push_back(message);
        if (message.value("pid", -1) == 0) steam.scene_pid = 4242;
        if (message.value("pid", -1) == 4242) steam.scene_pid = 4243;
        if (message.value("pid", -1) == 4243) steam.scene_pid = 7;
        if (message.value("pid", -1) == 7) stop.set();
    };
    CHECK(monitor(emit, stop, inbox, options_for(steam)) == 0);
    REQUIRE(sent.size() == 5);
    CHECK(sent[0] == Json{{"type", "hmd"}, {"left", {-1.5, 1.25, -1.0, 1.0}}, {"right", {-1.25, 1.5, -1.0, 1.0}}});
    CHECK(sent[1] == Json{{"type", "scene"}, {"pid", 0}});
    CHECK(sent[2] == kScene);
    CHECK(sent[3]["name"] == "pavlov.exe");  // SteamVR has no name for it
    CHECK(sent[4]["key"] == "pid.7");
    CHECK(steam.closed);
}

TEST_CASE("the panel comes with the first state, and games are reported without it") {
    FakeSteamVr steam;
    std::vector<Json> sent;
    Event stop;
    BoundedQueue<Json> inbox(8);
    dashboard::PanelState shown = dashboard::panel_state_from_json(state_message());
    for (const auto& button : dashboard::layout(shown)) {
        const auto [left, top, right, bottom] = button.rect;
        if (button.name == "dfr_enabled") steam.overlays.clicks = {{(left + right) / 2.0f, dashboard::kHeight - (top + bottom) / 2.0f}};
    }
    inbox.try_push(state_message());
    const auto emit = [&](const Json& message) {
        sent.push_back(message);
        if (message["type"] == "action" || message["type"] == "error") steam.scene_pid = 4242;
        if (message == kScene) stop.set();
    };
    CHECK(monitor(emit, stop, inbox, options_for(steam)) == 0);
    REQUIRE(sent.size() == 4);
    CHECK(sent[2] == Json{{"type", "action"}, {"name", "dfr_enabled"}, {"key", "steam.app.546560"}, {"value", true}});
    CHECK(steam.overlays.destroyed == std::vector<uint64_t>{FakeOverlays::kPanel});

    sent.clear();
    stop.clear();
    steam.scene_pid = 0;
    steam.overlays.broken = true;
    inbox.try_push(state_message());
    CHECK(monitor(emit, stop, inbox, options_for(steam)) == 0);
    REQUIRE(sent.size() == 4);
    CHECK(sent[2] == Json{{"type", "error"}, {"message", "dashboard unavailable (OverlayError_KeyInUse)"}});
}

TEST_CASE("without SteamVR the companion says so and fails") {
    std::vector<Json> sent;
    Event stop;
    BoundedQueue<Json> inbox(1);
    Options options;
    options.open = []() -> std::unique_ptr<OpenVrSession> { throw OpenVrLibraryMissing("no library"); };
    CHECK(monitor([&](const Json& message) { sent.push_back(message); }, stop, inbox, options) == 1);
    CHECK(sent == std::vector<Json>{{{"type", "error"}, {"message", "SteamVR not available (no library)"}}});
}

TEST_CASE("app and companion talk over their connection until SteamVR quits") {
    FakeSteamVr steam;
    steam.scene_pid = 4242;
    std::atomic<bool> quit{false};
    Options options = options_for(steam);
    options.exe_of = [&](int) {
        steam.polls_before_quit = 50;
        return "C:\\Games\\hlvr.exe";
    };
    Inbox inbox;
    std::thread child_process;
    std::atomic<int> code{-1}, spawned{0};
    const auto child = std::make_shared<FakeChild>();
    const auto companion = dfr::make_companion(inbox.sink(), [&](const process::SpawnOptions& start) {
        ++spawned;
        const auto argument = std::find(start.args.begin(), start.args.end(), kArgument);
        REQUIRE(argument != start.args.end());
        child_process = std::thread([&, port = std::stoi(argument[1])] {
            code = run(port, options);
            child->ended = true;
        });
        return child;
    });
    CHECK(companion->connection() == 0);
    CHECK_FALSE(companion->send(state_message()));
    companion->ensure(true);
    CHECK(until([&] { return companion->connection() != 0 || !inbox.all().empty(); }));
    companion->send(state_message());
    companion->ensure(true);  // it runs
    child_process.join();
    CHECK(code == 0);
    CHECK(until([&] { return inbox.last_is({{"type", "scene"}, {"pid", 0}}); }));  // the game is gone with it
    const auto messages = inbox.all();
    REQUIRE(messages.size() == 4);
    CHECK(messages[0]["type"] == "hmd");
    CHECK(messages[1] == kScene);
    CHECK(messages[2] == Json{{"type", "quit"}});  // the last line arrives
    CHECK(steam.acknowledged);
    CHECK(companion->connection() == 0);
    companion->ensure(true);  // it just ended: not again within seconds
    CHECK(spawned == 1);
}

TEST_CASE("the companion ends when the app closes the connection") {
    FakeSteamVr steam;
    Inbox inbox;
    std::thread child_process;
    std::atomic<int> code{-1};
    const auto child = std::make_shared<FakeChild>();
    const auto companion = dfr::make_companion(inbox.sink(), [&](const process::SpawnOptions& start) {
        child_process = std::thread([&, port = std::stoi(start.args.back())] {
            code = run(port, options_for(steam));
            child->ended = true;
        });
        return child;
    });
    companion->ensure(true);
    CHECK(until([&] { return inbox.last_is({{"type", "scene"}, {"pid", 0}}); }));
    const size_t count = inbox.all().size();
    companion->stop();
    child_process.join();
    CHECK(code == 0);
    CHECK(steam.closed);
    CHECK(inbox.all().size() == count);  // nothing more after the end was asked for
}

TEST_CASE("junk on the connection is passed over, and a companion that won't end is killed") {
    Inbox inbox;
    std::optional<net::TcpSocket> socket;
    const auto child = std::make_shared<FakeChild>();
    const auto companion = dfr::make_companion(inbox.sink(), [&](const process::SpawnOptions& start) {
        socket = net::TcpSocket::connect(net::kLoopback, static_cast<uint16_t>(std::stoi(start.args.back())), 5);
        return child;
    });
    companion->ensure(true);
    socket->send_all("not json\n[1]\n\xff\xfe\n{\"type\":\"scene\",\"pid\":5}\n");
    CHECK(until([&] { return inbox.last_is({{"type", "scene"}, {"pid", 5}}); }));
    CHECK(inbox.all().size() == 1);
    CHECK(companion->send({{"type", "state"}, {"note", "\xff"}}));
    std::string line;
    CHECK(socket->read_line(line, 5));
    CHECK(Json::parse(line)["type"] == "state");
    companion->ensure(false);
    CHECK(child->kills == 1);
    CHECK(companion->connection() == 0);
    CHECK_FALSE(socket->read_line(line, 5));
}

TEST_CASE("nobody listening is a clean failure") { CHECK(run(1, {}) == 1); }
