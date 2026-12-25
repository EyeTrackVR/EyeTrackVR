// The wire contract with the Quest app (native/quest_app, Link.kt / Osc.kt)
#include <future>

#include "camera/net_golden.hpp"
#include "camera/quest_link.hpp"
#include "doctest.h"
#include "platform/private_files.hpp"

using namespace etvr;

namespace {

const std::string kQuest = "192.168.1.50";

std::string reply(const std::string& mode, const std::vector<std::string>& eyes = {"left", "right"}, const std::string& pc = "") {
    return Json{{"etvr", "quest"}, {"name", "Quest 3"}, {"mode", mode}, {"stream", 28351}, {"eyes", eyes}, {"pc", pc}}.dump();
}

std::string pass_datagram(uint32_t seq) {
    std::string data = from_hex(golden()["passes"][0]["data"]);
    for (int i = 0; i < 4; ++i) data[40 + i] = static_cast<char>(seq >> (24 - 8 * i));
    return data;
}

struct Link {
    private_files::TempDir dir{"etvr-quest-"};
    ConfigStore store{dir.path()};
    QuestLink link{store, "pc"};

    Link(CaptureSource left, CaptureSource right) {
        store.edit([&](Config& config) {
            config.left_eye.capture_source = std::move(left);
            config.right_eye.capture_source = std::move(right);
        });
    }
    void hear(std::string_view data, const std::string& address = kQuest) { link.handle(data, address, link.wants_passes()); }
    std::vector<std::string> sources() {
        std::vector<std::string> all;
        for (const auto& device : link.devices()) {
            for (auto& source : device.sources()) all.push_back(source);
        }
        return all;
    }
};

QuestDevice quest(const std::string& mode, bool left = true, bool right = true, const std::string& pc = "") {
    return {"Quest 3", "10.0.0.9", mode, 28351, left, right, pc};
}
const CaptureSource kNoSource;
CaptureSource at(const char* address) { return std::string(address); }

}  // namespace

TEST_CASE("quest sources name an eye") {
    CHECK(quest_source_side(at(" HMD://Left/ ")) == EyeId::Left);
    CHECK(quest_source_side(at("hmd://right")) == EyeId::Right);
    CHECK_FALSE(quest_source_side(at("hmd://both")));
    CHECK(is_quest_source(at("hmd://both")));
    CHECK_FALSE(is_quest_source(at("hmdcam://left")));
    CHECK_FALSE(is_quest_source(0));
    CHECK_FALSE(is_quest_source(kNoSource));
}

TEST_CASE("the probe is Python's, byte for byte") {
    CHECK(quest_control_packet("probe", "B\xc3\xbcro \"PC\" \\ 1\x7f\xf0\x9f\x98\x80") == golden()["probe"].get<std::string>());
}

TEST_CASE("passes are read as Python reads them") {
    for (const Json& sample : golden()["passes"]) {
        const std::string data = from_hex(sample["data"]);
        const auto pass = parse_quest_pass(data, 100.0);
        const Json& expected = sample["expected"];
        CHECK(pass.has_value() == !expected.is_null());
        if (!pass || expected.is_null()) continue;
        CHECK(pass->seq == expected["seq"].get<int32_t>());
        CHECK(pass->raw == expected["raw"].get<std::array<float, 12>>());
        CHECK(pass->pupil.has_value() == !expected["pupil"].is_null());
        if (pass->pupil) CHECK(*pass->pupil == expected["pupil"].get<std::array<float, 2>>());
        CHECK(pass->left_valid == expected["valid"][0].get<bool>());
        CHECK(pass->right_valid == expected["valid"][1].get<bool>());
        CHECK(pass->capture_ts == doctest::Approx(expected["ts"].get<double>()).epsilon(1e-12));
        CHECK(pass->model == expected["model"].get<std::string>());
        for (size_t size = 0; size < data.size(); ++size) CHECK_FALSE(parse_quest_pass(std::string_view(data).substr(0, size), 100.0));
    }
}

TEST_CASE("a pass wakes a waiting reader and comes once") {
    Link quest(at("hmd://left"), at("hmd://right"));
    CHECK_FALSE(quest.link.tracking());
    auto waiting = std::async(std::launch::async, [&] { return quest.link.wait_pass(std::nullopt, 5.0); });
    quest.hear(pass_datagram(7));
    const auto pass = waiting.get();
    REQUIRE(pass);
    CHECK(pass->seq == 7);
    CHECK(quest.link.tracking());
    CHECK_FALSE(quest.link.wait_pass(7, 0));
    CHECK(quest.link.wait_pass(6, 0));
}

TEST_CASE("a late datagram does not replace a newer pass, a restart does") {
    Link quest(at("hmd://left"), at("hmd://right"));
    quest.hear(pass_datagram(5));
    quest.hear(pass_datagram(4));
    quest.hear(pass_datagram(0));  // still reordering, not a restart
    CHECK(quest.link.latest_pass()->seq == 5);
    quest.hear(pass_datagram(5000));
    quest.hear(pass_datagram(0));
    CHECK(quest.link.latest_pass()->seq == 0);
}

TEST_CASE("passes are ignored until an eye uses its own quest source") {
    for (const auto& [left, right] : {std::pair("COM3", "COM4"), std::pair("hmd://right", "hmd://left")}) {
        Link quest(at(left), at(right));
        quest.hear(pass_datagram(1));
        CHECK_FALSE(quest.link.latest_pass());
        CHECK_FALSE(quest.link.tracking());
    }
}

TEST_CASE("a probe reply offers the sources for its mode") {
    Link quest(kNoSource, kNoSource);
    quest.hear(reply("stream"));
    CHECK(quest.sources() == std::vector<std::string>{"hmdcam://left", "hmdcam://right"});
    quest.hear(reply("pc", {"right"}));
    CHECK(quest.sources() == std::vector<std::string>{"hmd://right"});
    quest.hear(reply("standalone"));
    CHECK(quest.sources().empty());
    CHECK(quest.link.devices().size() == 1);
}

TEST_CASE("junk datagrams are ignored") {
    Link quest(at("hmd://left"), at("hmd://right"));
    for (const std::string& data :
         {std::string(), std::string("{not json"), std::string(R"({"etvr":"probe"})"), std::string("/etvr/quest/next\0", 17),
          std::string(R"({"etvr":"quest","stream":null})"), std::string(R"({"etvr":"quest","stream":"x"})"),
          std::string(R"({"etvr":"quest","eyes":3})"), std::string("{\"etvr\":\"\xff\"}")})
        quest.hear(data);
    CHECK(quest.link.devices().empty());
    CHECK_FALSE(quest.link.latest_pass());
}

TEST_CASE("what a reply leaves out gets a default, and names are cut by character") {
    const auto bare = parse_quest_reply(R"({"etvr":"quest","name":null})", kQuest);
    REQUIRE(bare);
    CHECK(bare->name == "Quest");
    CHECK(bare->address == kQuest);
    CHECK(bare->stream_port == 0);
    CHECK_FALSE((bare->left || bare->right));
    std::string name, cut;
    for (int i = 0; i < 50; ++i) name += "\xc3\xa9";
    cut = name.substr(0, 80);
    const auto full = parse_quest_reply(Json{{"etvr", "quest"}, {"name", name}, {"stream", "28351"}, {"eyes", {"right"}}}.dump(), kQuest);
    CHECK(full->name == cut);
    CHECK(full->stream_port == 28351);
    CHECK((full->right && !full->left));
    CHECK(parse_quest_reply(R"({"etvr":"quest","stream":70000})", kQuest)->stream_port == 0);
}

TEST_CASE("a deeply nested reply does not run out of stack") {
    for (const char* key : {"name", "mode", "pc", "stream", "eyes"}) {
        const std::string data = std::string(R"({"etvr":"quest",")") + key + "\":" + std::string(32000, '[') + std::string(32000, ']') + "}";
        std::async(std::launch::async, [&] { parse_quest_reply(data, kQuest); }).get();
    }
}

TEST_CASE("a quest that chose this PC offers its tracking") {
    const CaptureSource left = at("hmdcam://left"), right = at("hmdcam://right");
    const auto offer = quest_switch_offer(quest("pc", true, true, "pc"), "pc", left, right);
    REQUIRE(offer);
    CHECK((offer->left == at("hmd://left") && offer->right == at("hmd://right")));
    // Chosen for another PC, or for none yet: nothing to offer here
    CHECK_FALSE(quest_switch_offer(quest("pc", true, true, "other"), "pc", left, right));
    CHECK_FALSE(quest_switch_offer(quest("pc"), "pc", kNoSource, kNoSource));
    // Already on it
    CHECK_FALSE(quest_switch_offer(quest("pc", true, true, "pc"), "pc", at(" HMD://left"), at("hmd://right")));
}

TEST_CASE("a quest back to streaming offers its cameras only to the PC it tracked for") {
    const auto offer = quest_switch_offer(quest("stream"), "pc", at("hmd://left"), at("hmd://right"));
    REQUIRE(offer);
    CHECK((offer->left == at("hmdcam://left") && offer->right == at("hmdcam://right")));
    CHECK_FALSE(quest_switch_offer(quest("stream"), "pc", 0, at("COM3")));
    CHECK_FALSE(quest_switch_offer(quest("stream"), "pc", at("hmdcam://left"), at("hmdcam://right")));
}

TEST_CASE("a one camera quest leaves the other eye to this PC") {
    auto offer = quest_switch_offer(quest("pc", false, true, "pc"), "pc", at("hmdcam://left"), 2);
    REQUIRE(offer);
    CHECK((offer->left == kNoSource && offer->right == at("hmd://right")));
    offer = quest_switch_offer(quest("pc", true, false, "pc"), "pc", kNoSource, 2);
    REQUIRE(offer);
    CHECK((offer->left == at("hmd://left") && offer->right == CaptureSource(2)));
    CHECK_FALSE(quest_switch_offer(quest("pc", false, false, "pc"), "pc", at("hmdcam://left"), kNoSource));
}

TEST_CASE("the link reads the chosen PC from the reply") {
    Link quest(at("hmdcam://left"), at("hmdcam://right"));
    quest.hear(reply("pc", {"left"}, "pc"), "10.0.0.9");
    const auto offer = quest.link.switch_offer();
    REQUIRE(offer);
    CHECK(offer->device.address == "10.0.0.9");
    CHECK((offer->left == at("hmd://left") && offer->right == kNoSource));
}
