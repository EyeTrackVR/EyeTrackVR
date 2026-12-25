#include "osc/expressions.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>

namespace etvr::vrcft {
namespace {

using enum Shape;

constexpr double kDegrees = 180.0 / 3.141592653589793;
constexpr double kRadians = 3.141592653589793 / 180.0;

constexpr NamedValue kV2Shapes[] = {
#define ETVR_SHAPE(name) {"v2/" #name, 0},
    ETVR_UNIFIED_EXPRESSIONS(ETVR_SHAPE)
#undef ETVR_SHAPE
};

// VRCFT's UnifiedSimplifier
struct SimpleShapes {
    double brow_up_right, brow_up_left, brow_down_right, brow_down_left;
    double smile_right, smile_left, sad_right, sad_left;

    explicit SimpleShapes(const ShapeWeights& w)
        : brow_up_right(w[BrowOuterUpRight] * 0.60 + w[BrowInnerUpRight] * 0.40),
          brow_up_left(w[BrowOuterUpLeft] * 0.60 + w[BrowInnerUpLeft] * 0.40),
          brow_down_right(w[BrowLowererRight] * 0.75 + w[BrowPinchRight] * 0.25),
          brow_down_left(w[BrowLowererLeft] * 0.75 + w[BrowPinchLeft] * 0.25),
          smile_right(w[MouthCornerPullRight] * 0.8 + w[MouthCornerSlantRight] * 0.2),
          smile_left(w[MouthCornerPullLeft] * 0.8 + w[MouthCornerSlantLeft] * 0.2),
          sad_right(std::max(w[MouthFrownRight], w[MouthStretchRight])),
          sad_left(std::max(w[MouthFrownLeft], w[MouthStretchLeft])) {}
};

// Fills an array in order
template <size_t N>
class Filler {
public:
    explicit Filler(std::array<NamedValue, N>& out) : out_(out) {}
    void operator()(std::string_view name, double value) {
        assert(next_ < N);
        out_[next_++] = {name, value};
    }
    bool full() const { return next_ == N; }

private:
    std::array<NamedValue, N>& out_;
    size_t next_ = 0;
};

// A packed v1 lid: openness and widen in one value. squeeze only bites as the eye closes
struct LegacyLid {
    double expanded, squeeze, widen, openness;

    LegacyLid(double wide, double squint, double open)
        : expanded(wide * 0.2 + open * 0.8), squeeze((1.0 - std::pow(std::max(open, 0.0), 0.15)) * squint), widen(wide), openness(open) {}
    LegacyLid(const LegacyLid& a, const LegacyLid& b)
        : expanded((a.expanded + b.expanded) / 2.0), squeeze((a.squeeze + b.squeeze) / 2.0), widen((a.widen + b.widen) / 2.0),
          openness((a.openness + b.openness) / 2.0) {}

    static LegacyLid left(const UnifiedTrackingData& data) {
        return {data.shapes[EyeWideLeft], data.shapes[EyeSquintLeft], data.left.openness};
    }
    static LegacyLid right(const UnifiedTrackingData& data) {
        return {data.shapes[EyeWideRight], data.shapes[EyeSquintRight], data.right.openness};
    }
    bool finite() const { return std::isfinite(expanded) && std::isfinite(squeeze) && std::isfinite(widen) && std::isfinite(openness); }
    bool is_wide() const { return expanded > 0.8; }
    bool is_squeezed() const { return expanded - squeeze < 0.0; }
    double expanded_bits(bool show_widen) const { return show_widen ? widen : openness; }
    double squeeze_bits() const { return expanded - squeeze > 0.8 ? widen : is_squeezed() ? squeeze : openness; }
};

// 0..1 as a byte, half to even like Python's round()
uint8_t face_byte(double value) {
    if (!std::isfinite(value)) return 0;
    return static_cast<uint8_t>(std::nearbyint(std::clamp(value, 0.0, 1.0) * 255.0));
}

bool starts_with(std::string_view text, std::string_view start) { return text.substr(0, start.size()) == start; }
bool contains(std::string_view text, std::string_view part) { return text.find(part) != std::string_view::npos; }

}  // namespace

GazeLimits gaze_limits(const Settings& settings) {
    return {settings.gui_gaze_yaw_max_deg, settings.gui_gaze_pitch_up_deg, settings.gui_gaze_pitch_down_deg};
}

SingleEyeData combine_eyes(const UnifiedTrackingData& data, PupilRange& range) {
    const SingleEyeData &left = data.left, &right = data.right;
    const double average = (left.pupil_diameter_mm + right.pupil_diameter_mm) / 2.0;
    if (range.left_diameter != left.pupil_diameter_mm || range.right_diameter != right.pupil_diameter_mm) {
        if (average > range.max_dilation) {
            range.max_dilation = average;
        } else if (average < range.min_dilation) {
            range.min_dilation = average;
        }
        range.left_diameter = left.pupil_diameter_mm;
        range.right_diameter = right.pupil_diameter_mm;
    }
    const double span = range.max_dilation - range.min_dilation;

    SingleEyeData combined;
    combined.gaze_x = (left.gaze_x + right.gaze_x) / 2.0;
    combined.gaze_y = (left.gaze_y + right.gaze_y) / 2.0;
    combined.openness = (left.openness + right.openness) / 2.0;
    combined.pupil_diameter_mm = span > 0 ? (average - range.min_dilation) / span : 0.5;
    return combined;
}

std::array<NamedValue, kOutputCount> compute_outputs(const UnifiedTrackingData& data, const SingleEyeData& combined) {
    const ShapeWeights& w = data.shapes;
    const SimpleShapes simple(w);
    const SingleEyeData &left = data.left, &right = data.right;

    std::array<NamedValue, kOutputCount> outputs;
    Filler out(outputs);
    for (size_t i = 0; i < kShapeCount; ++i) out(kV2Shapes[i].name, w[static_cast<Shape>(i)]);
    out("v2/BrowUpRight", simple.brow_up_right);
    out("v2/BrowUpLeft", simple.brow_up_left);
    out("v2/BrowDownRight", simple.brow_down_right);
    out("v2/BrowDownLeft", simple.brow_down_left);
    out("v2/MouthSmileRight", simple.smile_right);
    out("v2/MouthSmileLeft", simple.smile_left);
    out("v2/MouthSadRight", simple.sad_right);
    out("v2/MouthSadLeft", simple.sad_left);

    // Gaze
    out("v2/EyeX", combined.gaze_x);
    out("v2/EyeY", combined.gaze_y);
    out("v2/EyeLeftX", left.gaze_x);
    out("v2/EyeLeftY", left.gaze_y);
    out("v2/EyeRightX", right.gaze_x);
    out("v2/EyeRightY", right.gaze_y);

    // Pupils
    out("v2/PupilDilation", combined.pupil_diameter_mm);
    out("v2/PupilDiameterLeft", left.pupil_diameter_mm * 0.1);
    out("v2/PupilDiameterRight", right.pupil_diameter_mm * 0.1);
    out("v2/PupilDiameter", (left.pupil_diameter_mm + right.pupil_diameter_mm) * 0.05);

    // Openness
    out("v2/EyeOpenLeft", left.openness);
    out("v2/EyeOpenRight", right.openness);
    out("v2/EyeOpen", combined.openness);
    out("v2/EyeClosedLeft", 1 - left.openness);
    out("v2/EyeClosedRight", 1 - right.openness);
    out("v2/EyeClosed", 1 - combined.openness);

    // Widen, lids and squint
    const double squint = std::max(w[EyeSquintLeft], w[EyeSquintRight]);
    out("v2/EyeWide", std::max(w[EyeWideLeft], w[EyeWideRight]));
    out("v2/EyeLidLeft", left.openness * 0.75 + w[EyeWideLeft] * 0.25);
    out("v2/EyeLidRight", right.openness * 0.75 + w[EyeWideRight] * 0.25);
    out("v2/EyeLid", combined.openness * 0.75 + (w[EyeWideRight] + w[EyeWideLeft]) / 2.0 * 0.25);
    out("v2/EyeSquint", squint);
    out("v2/EyesSquint", squint);

    // Brows. BrowExpression: -1 angry, 1 worried
    out("v2/BrowUp", (simple.brow_up_right + simple.brow_up_left) * 0.5);
    out("v2/BrowDown", (simple.brow_down_right + simple.brow_down_left) * 0.5);
    out("v2/BrowInnerUp", (w[BrowInnerUpLeft] + w[BrowInnerUpRight]) / 2.0);
    out("v2/BrowOuterUp", (w[BrowOuterUpLeft] + w[BrowOuterUpRight]) / 2.0);
    out("v2/BrowExpressionRight", std::min(1.0, w[BrowInnerUpRight] * 0.5 + w[BrowOuterUpRight] * 0.5) - simple.brow_down_right);
    out("v2/BrowExpressionLeft", std::min(1.0, w[BrowInnerUpLeft] * 0.5 + w[BrowOuterUpLeft] * 0.5) - simple.brow_down_left);
    out("v2/BrowExpression", (std::min(1.0, (w[BrowInnerUpRight] + w[BrowOuterUpRight]) * 0.5) - simple.brow_down_right +
                              std::min(1.0, (w[BrowInnerUpLeft] + w[BrowOuterUpLeft]) * 0.5) - simple.brow_down_left) *
                                 0.5);

    // Jaw
    out("v2/JawX", w[JawRight] - w[JawLeft]);
    out("v2/JawZ", w[JawForward] - w[JawBackward]);

    // Cheeks
    out("v2/CheekSquint", (w[CheekSquintLeft] + w[CheekSquintRight]) / 2.0);
    out("v2/CheekPuffSuckLeft", w[CheekPuffLeft] - w[CheekSuckLeft]);
    out("v2/CheekPuffSuckRight", w[CheekPuffRight] - w[CheekSuckRight]);
    out("v2/CheekPuffSuck", (w[CheekPuffRight] + w[CheekPuffLeft]) / 2.0 - (w[CheekSuckRight] + w[CheekSuckLeft]) / 2.0);
    out("v2/CheekSuck", (w[CheekSuckLeft] + w[CheekSuckRight]) / 2.0);

    // Mouth direction
    out("v2/MouthUpperX", w[MouthUpperRight] - w[MouthUpperLeft]);
    out("v2/MouthLowerX", w[MouthLowerRight] - w[MouthLowerLeft]);
    out("v2/MouthX", (w[MouthUpperRight] + w[MouthLowerRight]) / 2.0 - (w[MouthUpperLeft] + w[MouthLowerLeft]) / 2.0);

    // Lips
    const double suck_upper = (w[LipSuckUpperRight] + w[LipSuckUpperLeft]) / 2.0;
    const double suck_lower = (w[LipSuckLowerRight] + w[LipSuckLowerLeft]) / 2.0;
    const double funnel_upper = (w[LipFunnelUpperRight] + w[LipFunnelUpperLeft]) / 2.0;
    const double funnel_lower = (w[LipFunnelLowerRight] + w[LipFunnelLowerLeft]) / 2.0;
    out("v2/LipSuckUpper", suck_upper);
    out("v2/LipSuckLower", suck_lower);
    out("v2/LipSuck", (suck_upper + suck_lower) / 2.0);
    out("v2/LipFunnelUpper", funnel_upper);
    out("v2/LipFunnelLower", funnel_lower);
    out("v2/LipFunnel", (funnel_upper + funnel_lower) / 2.0);
    out("v2/LipPuckerUpper", (w[LipPuckerUpperRight] + w[LipPuckerUpperLeft]) / 2.0);
    out("v2/LipPuckerLower", (w[LipPuckerLowerRight] + w[LipPuckerLowerLeft]) / 2.0);
    out("v2/LipPuckerRight", (w[LipPuckerUpperRight] + w[LipPuckerLowerRight]) / 2.0);
    out("v2/LipPuckerLeft", (w[LipPuckerUpperLeft] + w[LipPuckerLowerLeft]) / 2.0);
    out("v2/LipPucker", (w[LipPuckerUpperRight] + w[LipPuckerUpperLeft] + w[LipPuckerLowerRight] + w[LipPuckerLowerLeft]) / 4.0);
    out("v2/LipSuckFunnelUpper", suck_upper - funnel_upper);
    out("v2/LipSuckFunnelLower", suck_lower - funnel_lower);
    out("v2/LipSuckFunnelLowerLeft", w[LipSuckLowerLeft] - w[LipFunnelLowerLeft]);
    out("v2/LipSuckFunnelLowerRight", w[LipSuckLowerRight] - w[LipFunnelLowerRight]);
    out("v2/LipSuckFunnelUpperLeft", w[LipSuckUpperLeft] - w[LipFunnelUpperLeft]);
    out("v2/LipSuckFunnelUpperRight", w[LipSuckUpperRight] - w[LipFunnelUpperRight]);

    // Mouth
    const double stretch = (w[MouthStretchRight] + w[MouthStretchLeft]) / 2.0;
    const double tightener = (w[MouthTightenerRight] + w[MouthTightenerLeft]) / 2.0;
    out("v2/MouthUpperUp", w[MouthUpperUpRight] * 0.5 + w[MouthUpperUpLeft] * 0.5);
    out("v2/MouthLowerDown", w[MouthLowerDownRight] * 0.5 + w[MouthLowerDownLeft] * 0.5);
    out("v2/MouthOpen", w[MouthUpperUpRight] * 0.25 + w[MouthUpperUpLeft] * 0.25 + w[MouthLowerDownRight] * 0.25 +
                            w[MouthLowerDownLeft] * 0.25);
    out("v2/MouthStretch", stretch);
    out("v2/MouthTightener", tightener);
    out("v2/MouthPress", (w[MouthPressRight] + w[MouthPressLeft]) / 2.0);
    out("v2/MouthDimple", (w[MouthDimpleRight] + w[MouthDimpleLeft]) / 2.0);
    out("v2/NoseSneer", (w[NoseSneerRight] + w[NoseSneerLeft]) / 2.0);
    out("v2/MouthTightenerStretch", tightener - stretch);
    out("v2/MouthTightenerStretchLeft", w[MouthTightenerLeft] - w[MouthStretchLeft]);
    out("v2/MouthTightenerStretchRight", w[MouthTightenerRight] - w[MouthStretchRight]);

    // Lip corners
    out("v2/MouthCornerYLeft", w[MouthCornerSlantLeft] - w[MouthFrownLeft]);
    out("v2/MouthCornerYRight", w[MouthCornerSlantRight] - w[MouthFrownRight]);
    out("v2/MouthCornerY", (w[MouthCornerSlantLeft] - w[MouthFrownLeft] + w[MouthCornerSlantRight] - w[MouthFrownRight]) * 0.5);
    out("v2/SmileFrownRight", simple.smile_right - w[MouthFrownRight]);
    out("v2/SmileFrownLeft", simple.smile_left - w[MouthFrownLeft]);
    out("v2/SmileFrown",
        simple.smile_right * 0.5 + simple.smile_left * 0.5 - w[MouthFrownRight] * 0.5 - w[MouthFrownLeft] * 0.5);
    out("v2/SmileSadRight", simple.smile_right - simple.sad_right);
    out("v2/SmileSadLeft", simple.smile_left - simple.sad_left);
    out("v2/SmileSad", (simple.smile_left + simple.smile_right) / 2.0 - (simple.sad_left + simple.sad_right) / 2.0);

    // Tongue
    out("v2/TongueX", w[TongueRight] - w[TongueLeft]);
    out("v2/TongueY", w[TongueUp] - w[TongueDown]);
    out("v2/TongueArchY", w[TongueCurlUp] - w[TongueBendDown]);
    out("v2/TongueShape", w[TongueFlat] - w[TongueSquish]);

    // Head: nothing here tracks it
    for (const char* name : {"v2/Head/Yaw", "v2/Head/Pitch", "v2/Head/Roll", "v2/Head/PosX", "v2/Head/PosY", "v2/Head/PosZ"}) out(name, 0);
    assert(out.full());
    return outputs;
}

std::array<NamedValue, kLegacyOutputCount> compute_legacy_outputs(const UnifiedTrackingData& data, const SingleEyeData& combined) {
    const ShapeWeights& w = data.shapes;
    const SingleEyeData &left = data.left, &right = data.right;
    const LegacyLid left_lid = LegacyLid::left(data), right_lid = LegacyLid::right(data);
    const double expanded = (left_lid.expanded + right_lid.expanded) / 2.0;
    const double expanded_squeeze = (left_lid.expanded - left_lid.squeeze + right_lid.expanded - right_lid.squeeze) / 2.0;

    std::array<NamedValue, kLegacyOutputCount> outputs;
    Filler out(outputs);
    out("EyesX", combined.gaze_x);
    out("EyesY", combined.gaze_y);
    out("CombinedEyeX", combined.gaze_x);
    out("CombinedEyeY", combined.gaze_y);
    out("LeftEyeX", left.gaze_x);
    out("LeftEyeY", left.gaze_y);
    out("RightEyeX", right.gaze_x);
    out("RightEyeY", right.gaze_y);
    out("LeftEyeLid", left.openness);
    out("RightEyeLid", right.openness);
    out("CombinedEyeLid", combined.openness);
    // VRCFT renamed three both-eye parameters in 2023; avatars use either name
    out("LeftEyeLidExpanded", left_lid.expanded);
    out("RightEyeLidExpanded", right_lid.expanded);
    out("CombinedEyeLidExpanded", expanded);
    out("EyeLidExpanded", expanded);
    out("LeftEyeLidExpandedSqueeze", left_lid.expanded - left_lid.squeeze);
    out("RightEyeLidExpandedSqueeze", right_lid.expanded - right_lid.squeeze);
    out("CombinedEyeLidExpandedSqueeze", expanded_squeeze);
    out("EyeLidExpandedSqueeze", expanded_squeeze);
    out("LeftEyeWiden", w[EyeWideLeft]);
    out("RightEyeWiden", w[EyeWideRight]);
    out("EyesWiden", std::max(w[EyeWideLeft], w[EyeWideRight]));
    out("EyeWiden", (w[EyeWideLeft] + w[EyeWideRight]) / 2.0);
    out("LeftEyeSqueeze", w[EyeSquintLeft]);
    out("RightEyeSqueeze", w[EyeSquintRight]);
    out("EyesSqueeze", (w[EyeSquintLeft] + w[EyeSquintRight]) / 2.0);
    out("EyesDilation", combined.pupil_diameter_mm);
    out("EyesPupilDiameter", combined.pupil_diameter_mm);
    assert(out.full());
    return outputs;
}

std::optional<LegacyLids> compute_legacy_lid_bits(const UnifiedTrackingData& data) {
    const LegacyLid left = LegacyLid::left(data), right = LegacyLid::right(data);
    if (!left.finite() || !right.finite()) return std::nullopt;
    const LegacyLid both(left, right);
    return LegacyLids{{{
                          {"LeftEyeLidExpanded", left.expanded_bits(left.is_wide())},
                          {"LeftEyeLidExpandedSqueeze", left.squeeze_bits()},
                          {"RightEyeLidExpanded", right.expanded_bits(right.is_wide())},
                          {"RightEyeLidExpandedSqueeze", right.squeeze_bits()},
                          // VRCFT tests this one on the widen alone, not on the packed lid
                          {"CombinedEyeLidExpanded", both.expanded_bits(both.widen > 0.0)},
                          {"CombinedEyeLidExpandedSqueeze", both.squeeze_bits()},
                      }},
                      {{
                          {"LeftEyeWidenToggle", left.is_wide()},
                          {"LeftEyeSqueezeToggle", left.is_squeezed()},
                          {"RightEyeWidenToggle", right.is_wide()},
                          {"RightEyeSqueezeToggle", right.is_squeezed()},
                          {"EyesWidenToggle", both.is_wide()},
                          {"EyesSqueezeToggle", both.is_squeezed()},
                      }}};
}

bool legacy_without_bits(std::string_view name) { return name == "EyeLidExpanded" || name == "EyeLidExpandedSqueeze"; }

PitchYaw native_pitch_yaw(const SingleEyeData& eye, const GazeLimits& limits) {
    const auto degrees = [](double gaze, double max_deg) { return kDegrees * std::atan(gaze * std::tan(max_deg * kRadians)); };
    return {-degrees(eye.gaze_y, eye.gaze_y >= 0.0 ? limits.pitch_up_deg : limits.pitch_down_deg), degrees(eye.gaze_x, limits.yaw_max_deg)};
}

double native_eyes_closed_amount(const UnifiedTrackingData& data) { return 1 - (data.left.native_open() + data.right.native_open()) / 2.0; }

std::array<uint8_t, kFaceV1Size> compute_face_v1(const UnifiedTrackingData& data, const SingleEyeData& combined) {
    const SingleEyeData &left = data.left, &right = data.right;
    const double dilation = (combined.pupil_diameter_mm - 0.5) * 2.0;
    const double eyes[kFaceV1EyeKeys] = {
        right.gaze_x,               // EyeLookOutRight
        -right.gaze_x,              // EyeLookInRight
        right.gaze_y,               // EyeLookUpRight
        -right.gaze_y,              // EyeLookDownRight
        -left.gaze_x,               // EyeLookOutLeft
        left.gaze_x,                // EyeLookInLeft
        left.gaze_y,                // EyeLookUpLeft
        -left.gaze_y,               // EyeLookDownLeft
        1.0 - right.native_open(),  // EyeClosedRight
        1.0 - left.native_open(),   // EyeClosedLeft
        dilation,                   // EyeDilationRight
        dilation,                   // EyeDilationLeft
        -dilation,                  // EyeConstrictRight
        -dilation,                  // EyeConstrictLeft
    };
    std::array<uint8_t, kFaceV1Size> payload;
    std::transform(std::begin(eyes), std::end(eyes), payload.begin(), face_byte);
    for (size_t i = 0; i < kShapeCount; ++i) payload[kFaceV1EyeKeys + i] = face_byte(data.shapes[static_cast<Shape>(i)]);
    return payload;
}

bool is_eye_param(std::string_view name) {
    if (!starts_with(name, "v2/")) return true;
    name.remove_prefix(3);
    return starts_with(name, "Eye") || starts_with(name, "Pupil") || starts_with(name, "Brow") || starts_with(name, "CheekSquint");
}

bool native_gaze_relevant(const std::vector<AvatarParameter>& parameters) {
    return std::none_of(parameters.begin(), parameters.end(), [](const AvatarParameter& p) {
        return contains(p.name, "Eye") && (contains(p.name, "X") || contains(p.name, "Y"));
    });
}

bool native_eyelids_relevant(const std::vector<AvatarParameter>& parameters) {
    return std::none_of(parameters.begin(), parameters.end(), [](const AvatarParameter& p) {
        return contains(p.name, "Eye") && (contains(p.name, "Open") || contains(p.name, "Lid"));
    });
}

}  // namespace etvr::vrcft
