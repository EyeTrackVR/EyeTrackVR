#include <limits>

#include "doctest.h"
#include "osc/foveation_gaze_sender.hpp"
#include "osc/vrchat_osc_sender.hpp"
#include "osc_golden.hpp"
#include "osc_test_util.hpp"

using namespace etvr;

namespace {

// Encodes like the UDP client
struct WireClient final : OscClient {
    std::vector<std::string> packets;
    bool send_message(const std::string& address, const OscArgs& args) override {
        packets.push_back(osc::encode_message(address, args));
        return true;
    }
    std::vector<std::string> take() { return std::exchange(packets, {}); }
};

double number(const Json& value) { return value.is_number() ? value.get<double>() : std::numeric_limits<double>::quiet_NaN(); }

std::vector<std::string> packets(const Json& encoded) {
    std::vector<std::string> out;
    for (const Json& packet : encoded) out.push_back(osc_test::base64_decode(packet.get<std::string>()));
    return out;
}

}  // namespace

TEST_CASE("every classic output mode and the foveation port send the packets of the Python app") {
    const osc_test::TestConfig test;
    for (const Json& golden : osc_test::golden().at("cases")) {
        CAPTURE(golden.at("name").get<std::string>());
        Json settings = golden.at("settings");
        settings["gui_outer_side_falloff"] = true;  // old files must still send exactly these packets
        const Config config = config_from_json(
            {{"version", kConfigVersion}, {"settings", settings}, {"eye_display_id", golden.at("display")}});
        set_headset_projection(std::vector<double>{0, 0, 0, 0});
        if (golden.at("headset").is_array()) set_headset_projection(golden.at("headset").get<std::vector<double>>());
        set_vertical_flip(golden.at("flip"));

        double now = 1000.0;
        ThrottledLog log("test");
        WireClient vrchat, tool;
        SafeOscClient safe_vrchat(&vrchat, "VRChat", log), safe_tool(&tool, "Foveation gaze", log);
        VrchatOscSender sender([&now] { return now; });
        FoveationGazeSender foveation("Local\\etvr-test-output", test.memory_name());
        foveation.start(config.settings, safe_tool);
        size_t step = 0;
        for (const Json& frame : golden.at("frames")) {
            CAPTURE(step++);
            now += number(frame.at("dt"));
            EyeInfo info;
            info.x = number(frame.at("x"));
            info.y = number(frame.at("y"));
            info.pupil_dilation = number(frame.at("dilation"));
            info.blink = number(frame.at("blink"));
            info.squeeze = number(frame.at("squeeze"));
            if (const Json& dfr = frame.at("dfr"); dfr.is_array()) {
                info.dfr_x = number(dfr[0]);
                info.dfr_y = number(dfr[1]);
            }
            const auto eye = static_cast<EyeId>(frame.at("eye").get<int>());
            foveation.output_eye_info(eye, info, config);
            sender.output_eye_info(eye, info, safe_vrchat, config);
            if (const Json& brow = frame.at("brow"); !brow.is_null()) {
                sender.output_eyebrow_info(eye, number(brow), safe_vrchat, config, golden.at("to_module"));
            }
            CHECK(vrchat.take() == packets(frame.at("vrchat")));
            // Trigonometry: the last bits depend on the system's math library
            const auto expected = packets(frame.at("foveation")), sent = tool.take();
            REQUIRE(sent.size() == expected.size());
            for (size_t i = 0; i < sent.size(); ++i) {
                const auto a = osc::parse(sent[i]), b = osc::parse(expected[i]);
                REQUIRE(a.size() == 1);
                CHECK(a[0].address == b[0].address);
                REQUIRE(a[0].args.size() == 4);
                for (size_t k = 0; k < 4; ++k) {
                    CHECK(std::get<double>(a[0].args[k]) == doctest::Approx(std::get<double>(b[0].args[k])).epsilon(1e-5).scale(1));
                }
            }
        }
    }
    set_headset_projection(std::vector<double>{0, 0, 0, 0});
    set_vertical_flip(false);
}

TEST_CASE("no classic mode selected sends nothing to VRChat") {
    osc_test::RecordingClient client;
    VrchatOscSender().output_eye_info(EyeId::Right, {}, client, Config{});
    CHECK(client.sent.empty());
}

TEST_CASE("a brow that is not a number holds the last one") {
    const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
    osc_test::RecordingClient client;
    VrchatOscSender sender;
    for (const bool to_module : {false, true}) {
        for (const double brow : {nan, inf, -inf}) sender.output_eyebrow_info(EyeId::Left, brow, client, Config{}, to_module);
    }
    CHECK(client.sent.empty());
}

TEST_CASE("a normally open or widened eye is not closed for VRChat's native eyelids") {
    CHECK(native_eyes_closed(0.0) == 1.0);
    CHECK(native_eyes_closed(0.375) == 0.5);
    CHECK(native_eyes_closed(kLidNormalOpen) == 0.0);
    CHECK(native_eyes_closed(1.0) == 0.0);
    CHECK(native_eyes_closed(-0.1) == 1.0);
    CHECK(lid_to_unified(0.85).wide == doctest::Approx(0.5));
}
