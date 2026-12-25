#include <algorithm>
#include <cmath>
#include <limits>

#include "doctest.h"
#include "osc/pyvrcft_sender.hpp"
#include "osc/vrchat_osc_sender.hpp"
#include "osc_golden.hpp"
#include "vrcft_golden.hpp"

using namespace etvr;
using osc_test::parameter;
using vrcft::Shape;

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

vrcft::AvatarInfo golden_avatar(const std::string& id) {
    vrcft::AvatarInfo info{id, id, {}, std::nullopt};
    for (const Json& entry : osc_test::vrcft_golden()["avatars"][id]) {
        const std::string type = entry[1];
        info.parameters.push_back(parameter(entry[0], type == "float"  ? vrcft::ParamType::Float
                                                      : type == "bool" ? vrcft::ParamType::Bool
                                                                       : vrcft::ParamType::Int));
    }
    if (id == "avtr_v1") info.full_face_tracking = true;
    return info;
}

// A sender whose client is not started
struct SenderTest {
    std::shared_ptr<VrcftClient> client;
    PyVrcftSender sender;
    Config config;

    explicit SenderTest(bool force = false, vrcft::GazeLimits limits = {}) {
        VrcftClientOptions options = pyvrcft_client_options(config.settings, "127.0.0.1");
        options.force_relevant = force;
        options.deps.load_avatar_config = golden_avatar;
        client = std::make_shared<VrcftClient>(options);
        sender.attach(client, limits);
        config.eye_display_id = EyeId::Both;
    }
    void eye(EyeId id, double lid, double x = 0, double squeeze = 0) {
        EyeInfo info;
        info.blink = lid;
        info.x = x;
        info.squeeze = squeeze;
        sender.output_eye_info(id, info, config);
    }
};

void check_same(const std::vector<ParsedOscMessage>& got, const std::vector<ParsedOscMessage>& expected) {
    REQUIRE(got.size() == expected.size());
    for (size_t i = 0; i < got.size(); ++i) {
        CAPTURE(expected[i].address);
        CHECK(got[i].address == expected[i].address);
        REQUIRE(got[i].args.size() == expected[i].args.size());
        for (size_t a = 0; a < got[i].args.size(); ++a) {
            const double *value = std::get_if<double>(&got[i].args[a]), *wanted = std::get_if<double>(&expected[i].args[a]);
            if (value && wanted) {
                CHECK(std::fabs(*value - *wanted) <= 1e-6 * std::max(1.0, std::fabs(*wanted)));
            } else {
                CHECK(got[i].args[a] == expected[i].args[a]);
            }
        }
    }
}

}  // namespace

TEST_CASE("a run of samples and avatars sends the bundles of the Python app") {
    for (const Json& session : osc_test::vrcft_golden()["sessions"]) {
        SenderTest t(session["force"], {session["limits"][0], session["limits"][1], session["limits"][2]});
        t.config.eye_display_id = static_cast<EyeId>(session["display"].get<int>());
        t.config.settings.osc_invert_eye_close = session["invert"];
        int number = 0;
        for (const Json& step : session["steps"]) {
            const std::string kind = step["kind"];
            CAPTURE(number++);
            CAPTURE(kind);
            if (kind == "eye") {
                EyeInfo info;
                info.x = step["nan"] ? kNaN : step["x"].get<double>();
                info.y = step["y"];
                info.blink = step["nan"] ? kNaN : step["blink"].get<double>();
                info.squeeze = step["squeeze"];
                info.pupil_dilation = step["pupil_dilation"];
                t.sender.output_eye_info(static_cast<EyeId>(step["eye"].get<int>()), info, t.config);
            } else if (kind == "brow") {
                t.sender.output_eyebrow_info(static_cast<EyeId>(step["eye"].get<int>()), step["brow"], t.config);
            } else if (kind == "face" || kind == "mouth_off") {
                FaceShapes shapes;
                for (const auto& [name, weight] : step["shapes"].items()) {
                    const auto shape = std::find(std::begin(vrcft::kShapeNames), std::end(vrcft::kShapeNames), name);
                    shapes[static_cast<Shape>(shape - std::begin(vrcft::kShapeNames))] = weight;
                }
                t.sender.output_face(shapes, kind == "face");
            } else if (kind == "full") {
                t.client->notify_full_face_tracking(true);
            } else {
                t.client->dispatch(kAvatarChangeAddress, {kind});
            }
            const std::vector<std::string> packets = t.client->collect_packets();
            REQUIRE(packets.size() == step["packets"].size());
            for (size_t i = 0; i < packets.size(); ++i) {
                const std::string expected = osc_test::base64_decode(step["packets"][i].get<std::string>());
                CHECK(packets[i].size() == expected.size());
                check_same(osc::parse(packets[i]), osc::parse(expected));
            }
        }
    }
}

TEST_CASE("one reporting eye drives both until the other shows up") {
    SenderTest t;
    t.eye(EyeId::Right, 0.75, 0.5);
    t.sender.output_eyebrow_info(EyeId::Right, 1.0, t.config);
    vrcft::UnifiedTrackingData data = t.sender.data();
    CHECK(data.left.gaze_x == 0.5);
    CHECK(data.right.gaze_x == 0.5);
    CHECK(data.shapes[Shape::BrowInnerUpLeft] == 1.0);
    t.eye(EyeId::Left, 0.75, -0.25);
    t.eye(EyeId::Right, 0.75, 0.75);
    data = t.sender.data();
    CHECK(data.left.gaze_x == -0.25);
    CHECK(data.right.gaze_x == 0.75);
}

TEST_CASE("values that are not numbers hold the last ones") {
    SenderTest t;
    t.config.settings.osc_invert_eye_close = true;
    t.eye(EyeId::Left, 0.1, 0.25, 0.375);
    t.sender.output_eyebrow_info(EyeId::Left, 0.25, t.config);
    const vrcft::UnifiedTrackingData before = t.sender.data();
    CHECK(before.left.openness == 1.0);
    CHECK(before.left.native_openness < 0.2);  // VRChat's own endpoints do not follow the invert setting
    EyeInfo bad;
    bad.x = bad.blink = bad.pupil_dilation = bad.squeeze = kNaN;
    bad.y = std::numeric_limits<double>::infinity();
    t.sender.output_eye_info(EyeId::Left, bad, t.config);
    t.sender.output_eyebrow_info(EyeId::Left, kNaN, t.config);
    const vrcft::UnifiedTrackingData after = t.sender.data();
    CHECK(after.left.gaze_x == before.left.gaze_x);
    CHECK(after.left.gaze_y == before.left.gaze_y);
    CHECK(after.left.openness == before.left.openness);
    CHECK(after.left.native_openness == before.left.native_openness);
    CHECK(after.left.pupil_diameter_mm == before.left.pupil_diameter_mm);
    for (const Shape shape : {Shape::EyeWideLeft, Shape::EyeSquintLeft, Shape::BrowLowererLeft}) {
        CHECK(after.shapes[shape] == before.shapes[shape]);
    }
}

TEST_CASE("the lid value of the v2 mode comes back from openness and widen") {
    for (const double lid : {0.0, 0.3, 0.75, 0.9}) {
        const UnifiedLid unified = lid_to_unified(lid);
        vrcft::UnifiedTrackingData data;
        data.left.openness = unified.openness;
        data.shapes[Shape::EyeWideLeft] = unified.wide;
        vrcft::PupilRange range;
        const auto outputs = compute_outputs(data, combine_eyes(data, range));
        const auto packed = std::find_if(outputs.begin(), outputs.end(), [](const auto& o) { return o.name == "v2/EyeLidLeft"; });
        CHECK(packed->value == doctest::Approx(lid <= 0.75 ? lid : 0.75 + (lid - 0.75) * 0.25 / 0.20));
    }
}

TEST_CASE("the client is set up from the settings") {
    Settings settings;
    settings.gui_osc_port = 9123;
    settings.gui_pyvrcft_native_face = false;
    const VrcftClientOptions options = pyvrcft_client_options(settings, "10.0.0.5");
    CHECK(options.send_host == "10.0.0.5");
    CHECK(options.send_port == 9123);
    CHECK_FALSE(options.native_face);
    CHECK_FALSE(options.send_eyes);  // until there is data
    CHECK_FALSE(options.send_face);
    CHECK(options.recv_port == 0);  // 9001 is VRCFaceTracking's too
    settings.gui_osc_oscquery = false;
    CHECK(pyvrcft_receive_port(settings) == 0);  // our own receiver has it
    settings.gui_ROSC = false;
    CHECK(pyvrcft_receive_port(settings) == 9001);
    settings.gui_osc_receiver_port = 70000;
    CHECK(pyvrcft_receive_port(settings) == 0);
}

TEST_CASE("samples before the start are ignored") {
    PyVrcftSender sender;
    Config config;
    EyeInfo info;
    info.blink = 0;
    sender.output_eye_info(EyeId::Left, info, config);
    sender.output_eyebrow_info(EyeId::Left, 1.0, config);
    sender.output_face({{Shape::JawOpen, 1.0}}, true);
    const vrcft::UnifiedTrackingData data = sender.data();
    CHECK(data.left.openness == 1.0);
    CHECK(data.shapes[Shape::BrowInnerUpLeft] == 0.0);
    CHECK(data.shapes[Shape::JawOpen] == 0.0);
}
