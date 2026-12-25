#include <fmt/format.h>

#include <cmath>
#include <limits>

#include "doctest.h"
#include "osc/expressions.hpp"
#include "vrcft_golden.hpp"

using namespace etvr;
using namespace etvr::vrcft;
using osc_test::parameter;

namespace {

constexpr double kTolerance = 1e-12;

SingleEyeData eye_from(const Json& values) {
    SingleEyeData eye;
    eye.gaze_x = values[0];
    eye.gaze_y = values[1];
    eye.openness = values[2];
    if (!values[3].is_null()) eye.native_openness = values[3].get<double>();
    eye.pupil_diameter_mm = values[4];
    return eye;
}

template <class Outputs>
void check_outputs(const Outputs& outputs, const Json& names, const Json& expected) {
    REQUIRE(outputs.size() == expected.size());
    for (size_t i = 0; i < outputs.size(); ++i) {
        CAPTURE(outputs[i].name);
        CHECK(outputs[i].name == names[i].get<std::string>());
        CHECK(std::fabs(outputs[i].value - expected[i].get<double>()) <= kTolerance);
    }
}

}  // namespace

TEST_CASE("random faces give the parameters and native payloads of the Python app") {
    const Json& golden = osc_test::vrcft_golden()["expressions"];
    PupilRange range;  // one for the whole run: it remembers the pupils seen
    for (const Json& frame : golden["frames"]) {
        UnifiedTrackingData data;
        REQUIRE(frame["shapes"].size() == kShapeCount);
        for (size_t i = 0; i < kShapeCount; ++i) data.shapes[static_cast<Shape>(i)] = frame["shapes"][i];
        data.left = eye_from(frame["eyes"][0]);
        data.right = eye_from(frame["eyes"][1]);
        data.limits = {frame["limits"][0], frame["limits"][1], frame["limits"][2]};
        const SingleEyeData combined = combine_eyes(data, range);

        check_outputs(compute_outputs(data, combined), golden["output_names"], frame["outputs"]);
        check_outputs(compute_legacy_outputs(data, combined), golden["legacy_names"], frame["legacy"]);

        const auto lids = compute_legacy_lid_bits(data);
        REQUIRE(lids);
        CHECK(lids->bits.size() == frame["bits"].size());
        for (const NamedValue& bits : lids->bits) {
            CHECK(std::fabs(bits.value - frame["bits"][std::string(bits.name)].get<double>()) <= kTolerance);
        }
        CHECK(lids->toggles.size() == frame["toggles"].size());
        for (const NamedFlag& toggle : lids->toggles) CHECK(toggle.value == frame["toggles"][std::string(toggle.name)].get<bool>());

        const PitchYaw left = native_pitch_yaw(data.left, data.limits), right = native_pitch_yaw(data.right, data.limits);
        const double angles[] = {left.pitch, left.yaw, right.pitch, right.yaw};
        for (int i = 0; i < 4; ++i) CHECK(std::fabs(angles[i] - frame["pitch_yaw"][i].get<double>()) <= kTolerance * 100);
        CHECK(std::fabs(native_eyes_closed_amount(data) - frame["closed"].get<double>()) <= kTolerance);

        std::string face;
        for (const uint8_t byte : compute_face_v1(data, combined)) face += fmt::format("{:02x}", byte);
        CHECK(face == frame["face"].get<std::string>());
    }
}

TEST_CASE("the face payload has VRChat's order") {
    UnifiedTrackingData data;
    PupilRange range;
    data.shapes[Shape::JawOpen] = 1.0;
    const auto payload = compute_face_v1(data, combine_eyes(data, range));
    CHECK(payload[36] == 255);  // the worked example in VRChat's documentation
    CHECK(kShapeNames[kShapeCount - 1] == "NeckFlexLeft");
}

TEST_CASE("values that are not numbers become zero bytes and leave no legacy lids") {
    UnifiedTrackingData data;
    PupilRange range;
    data.right.gaze_x = std::numeric_limits<double>::quiet_NaN();
    data.right.gaze_y = std::numeric_limits<double>::infinity();
    data.right.openness = std::numeric_limits<double>::quiet_NaN();
    const auto payload = compute_face_v1(data, combine_eyes(data, range));
    for (const uint8_t byte : payload) CHECK(byte == 0);
    CHECK_FALSE(compute_legacy_lid_bits(data));
}

TEST_CASE("avatars with their own eye parameters get no native eye endpoints") {
    CHECK(native_gaze_relevant({parameter("v2/JawOpen")}));
    CHECK(native_eyelids_relevant({parameter("v2/JawOpen")}));
    CHECK_FALSE(native_gaze_relevant({parameter("v2/EyeLeftX")}));
    CHECK(native_eyelids_relevant({parameter("v2/EyeLeftX")}));
    CHECK_FALSE(native_eyelids_relevant({parameter("v2/EyeLidLeft")}));
    CHECK_FALSE(native_eyelids_relevant({parameter("v2/JawOpen"), parameter("v2/EyeOpenRight")}));
}
