// The camera stream from the Quest app
#include <functional>
#include <future>
#include <thread>

#include "camera/net_golden.hpp"
#include "camera/quest_stream.hpp"
#include "doctest.h"
#include "platform/net.hpp"
#include "platform/private_files.hpp"

using namespace etvr;

namespace {

std::string frame(uint8_t side, uint32_t seq, const std::string& payload, uint8_t type = 1, uint8_t codec = 1, uint32_t length = 0) {
    std::string data{static_cast<char>(type), static_cast<char>(side), static_cast<char>(codec), 0};
    const auto number = [&](uint32_t value) {
        for (int shift = 24; shift >= 0; shift -= 8) data += static_cast<char>(value >> shift);
    };
    number(seq);
    data.append(16, '\0');  // both times
    number(length ? length : static_cast<uint32_t>(payload.size()));
    return data + payload;
}

// A stand-in Quest that serves one client
struct Quest {
    private_files::TempDir dir{"etvr-stream-"};
    ConfigStore store{dir.path()};
    net::TcpListener listener;
    std::unique_ptr<QuestStream> stream;

    explicit Quest(const char* left = "hmdcam://left", const char* right = "hmdcam://right") {
        store.edit([&](Config& config) {
            config.left_eye.capture_source = std::string(left);
            config.right_eye.capture_source = std::string(right);
        });
        const QuestDevice device{"Quest 3", net::kLoopback, kQuestModeStream, listener.port(), true, true, ""};
        stream = std::make_unique<QuestStream>(store, [device] { return std::vector{device}; });
        stream->start();
    }
    net::TcpSocket client() { return listener.accept(5).value(); }
};

std::string read(net::TcpSocket& socket, size_t size) {
    std::string data(size, '\0');
    REQUIRE(socket.read_exact(data.data(), size, 5));
    return data;
}

}  // namespace

TEST_CASE("the stream's packets are Python's") {
    const Json& hello = golden()["hello"];
    CHECK(quest_stream_hello(false, false) == from_hex(hello[0]));
    CHECK(quest_stream_hello(true, false) == from_hex(hello[1]));
    CHECK(quest_stream_hello(false, true) == from_hex(hello[2]));
    CHECK(quest_stream_hello(true, true) == from_hex(hello[3]));
    CHECK(quest_stream_ack(0xFEDCBA98) == from_hex(golden()["ack"]));
    const QuestFrameHeader header = parse_quest_frame_header(from_hex(golden()["frame_header"]));
    CHECK((header.type == 1 && header.side == 1 && header.codec == 1 && header.flags == 9));
    CHECK(header.seq == 0x89ABCDEF);
    CHECK(header.captured_us == (1ull << 63) + 5);
    CHECK(header.sent_us == 1234567890123ull);
    CHECK(header.length == 65536);
}

TEST_CASE("the quest's clock is followed as in Python") {
    QuestClockOffset clock;
    for (const Json& step : golden()["clock"])
        CHECK(clock.update(step[0], step[1]) == doctest::Approx(step[2].get<double>()).epsilon(1e-13));
}

TEST_CASE("stream sources are not the tracked on quest sources") {
    CHECK(quest_stream_side(std::string("hmdcam://Left")) == EyeId::Left);
    CHECK_FALSE(quest_stream_side(std::string("hmd://left")));
    CHECK_FALSE(quest_stream_side(std::string("hmdcam://both")));
}

TEST_CASE("the PC says which eyes it wants") {
    Quest quest("hmdcam://left", "COM3");
    auto client = quest.client();
    CHECK(read(client, 8) == std::string("ETVS\x01\x01\x00\x00", 8));
}

TEST_CASE("the newest picture of each eye is kept and every frame acknowledged") {
    Quest quest;
    auto client = quest.client();
    read(client, 8);
    const std::string large(300000, 'n');
    client.send_all(frame(0, 1, "old") + frame(1, 2, "right") + frame(0, 3, "raw", 1, 7) + frame(0, 4, large));
    for (const uint32_t seq : {1u, 2u, 3u, 4u}) CHECK(read(client, 4) == quest_stream_ack(seq));
    // A frame is acknowledged before it is stored, so the last one may still be on its way in
    const auto left = quest.stream->latest(EyeId::Left, 1, 5);
    REQUIRE(left);
    CHECK(left->jpeg == large);
    CHECK(left->capture_ts <= now_s());
    CHECK(left->capture_ts > now_s() - 5);
    CHECK(quest.stream->latest(EyeId::Right, std::nullopt, 5).value().jpeg == "right");
    CHECK(quest.stream->connected());
    CHECK_FALSE(quest.stream->latest(EyeId::Left, left->count, 0.02));
}

TEST_CASE("anything but a frame ends the connection") {
    for (const std::string& bad : {frame(0, 1, "x", 9), frame(2, 1, "x"), frame(0, 1, "", 1, 1, kQuestMaxFrameBytes + 1)}) {
        Quest quest;
        auto client = quest.client();
        read(client, 8);
        client.send_all(frame(0, 1, "good"));
        read(client, 4);
        client.send_all(bad);
        char end;
        CHECK_FALSE(client.read_exact(&end, 1, 5));
        const double deadline = now_s() + 5;
        while (quest.stream->latest(EyeId::Left, std::nullopt, 0) && now_s() < deadline) sleep_s(0.001);
        CHECK_FALSE(quest.stream->latest(EyeId::Left, std::nullopt, 0));
    }
}

TEST_CASE("a change of the wanted eyes connects again with the new ones") {
    Quest quest;
    auto client = quest.client();
    read(client, 8);
    quest.store.edit([](Config& config) { config.left_eye.capture_source = 0; });
    client.send_all(frame(0, 1, "x"));
    auto next = quest.client();
    CHECK(read(next, 8) == from_hex(golden()["hello"][2]));
}

TEST_CASE("stop ends a silent connection at once") {
    Quest quest;
    auto client = quest.client();
    read(client, 8);
    const double started = now_s();
    quest.stream->stop();
    CHECK(now_s() - started < 1.0);
    CHECK_FALSE(quest.stream->connected());
}
