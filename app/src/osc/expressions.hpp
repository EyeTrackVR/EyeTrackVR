// VRCFT's Unified Expressions: tracking data in, avatar parameters and VRChat's native payloads out (pyvrcft/expressions.py)
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string_view>
#include <vector>

#include "core/config.hpp"
#include "osc/avatar.hpp"

// VRCFT's base shapes, in the order of VRChat's /tracking/face/v1 payload
// clang-format off
#define ETVR_UNIFIED_EXPRESSIONS(X)                                                                                                 \
    X(EyeSquintRight) X(EyeSquintLeft) X(EyeWideRight) X(EyeWideLeft) X(BrowPinchRight) X(BrowPinchLeft) X(BrowLowererRight)        \
    X(BrowLowererLeft) X(BrowInnerUpRight) X(BrowInnerUpLeft) X(BrowOuterUpRight) X(BrowOuterUpLeft) X(NasalDilationRight)          \
    X(NasalDilationLeft) X(NasalConstrictRight) X(NasalConstrictLeft) X(CheekSquintRight) X(CheekSquintLeft) X(CheekPuffRight)      \
    X(CheekPuffLeft) X(CheekSuckRight) X(CheekSuckLeft) X(JawOpen) X(JawRight) X(JawLeft) X(JawForward) X(JawBackward) X(JawClench) \
    X(JawMandibleRaise) X(MouthClosed) X(LipSuckUpperRight) X(LipSuckUpperLeft) X(LipSuckLowerRight) X(LipSuckLowerLeft)            \
    X(LipSuckCornerRight) X(LipSuckCornerLeft) X(LipFunnelUpperRight) X(LipFunnelUpperLeft) X(LipFunnelLowerRight)                  \
    X(LipFunnelLowerLeft) X(LipPuckerUpperRight) X(LipPuckerUpperLeft) X(LipPuckerLowerRight) X(LipPuckerLowerLeft)                 \
    X(MouthUpperUpRight) X(MouthUpperUpLeft) X(MouthUpperDeepenRight) X(MouthUpperDeepenLeft) X(NoseSneerRight) X(NoseSneerLeft)    \
    X(MouthLowerDownRight) X(MouthLowerDownLeft) X(MouthUpperRight) X(MouthUpperLeft) X(MouthLowerRight) X(MouthLowerLeft)          \
    X(MouthCornerPullRight) X(MouthCornerPullLeft) X(MouthCornerSlantRight) X(MouthCornerSlantLeft) X(MouthFrownRight)              \
    X(MouthFrownLeft) X(MouthStretchRight) X(MouthStretchLeft) X(MouthDimpleRight) X(MouthDimpleLeft) X(MouthRaiserUpper)           \
    X(MouthRaiserLower) X(MouthPressRight) X(MouthPressLeft) X(MouthTightenerRight) X(MouthTightenerLeft) X(TongueOut) X(TongueUp)  \
    X(TongueDown) X(TongueRight) X(TongueLeft) X(TongueRoll) X(TongueBendDown) X(TongueCurlUp) X(TongueSquish) X(TongueFlat)        \
    X(TongueTwistRight) X(TongueTwistLeft) X(SoftPalateClose) X(ThroatSwallow) X(NeckFlexRight) X(NeckFlexLeft)
// clang-format on

namespace etvr::vrcft {

enum class Shape : int {
#define ETVR_SHAPE(name) name,
    ETVR_UNIFIED_EXPRESSIONS(ETVR_SHAPE)
#undef ETVR_SHAPE
};
inline constexpr std::string_view kShapeNames[] = {
#define ETVR_SHAPE(name) #name,
    ETVR_UNIFIED_EXPRESSIONS(ETVR_SHAPE)
#undef ETVR_SHAPE
};
inline constexpr size_t kShapeCount = std::size(kShapeNames);

// 0..1 per shape, 0 is neutral
class ShapeWeights {
public:
    double& operator[](Shape shape) { return weights_[static_cast<size_t>(shape)]; }
    double operator[](Shape shape) const { return weights_[static_cast<size_t>(shape)]; }

private:
    std::array<double, kShapeCount> weights_{};
};

// One eye, or both combined (combine_eyes)
struct SingleEyeData {
    double gaze_x = 0;             // -1..1, right
    double gaze_y = 0;             // -1..1, up
    double pupil_diameter_mm = 0;  // of both eyes combined: normalized 0..1 instead
    double openness = 1;
    // Openness for VRChat's native endpoints, when it differs from openness
    std::optional<double> native_openness;

    double native_open() const { return native_openness.value_or(openness); }
};

// The eye rotation in degrees that gaze 1 stands for. The default reads gaze as a tangent, like VRCFT
struct GazeLimits {
    double yaw_max_deg = 45;
    double pitch_up_deg = 45;
    double pitch_down_deg = 45;
};
GazeLimits gaze_limits(const Settings& settings);

struct UnifiedTrackingData {
    ShapeWeights shapes;
    SingleEyeData left;
    SingleEyeData right;
    GazeLimits limits;
    // Sent as EyeTrackingActive / ExpressionTrackingActive and LipTrackingActive; nullopt sends nothing
    std::optional<bool> eye_tracking_active;
    std::optional<bool> expression_tracking_active;
};

// The pupil sizes seen so far, which v2/PupilDilation is relative to. One per running client
struct PupilRange {
    double max_dilation = 0;
    double min_dilation = 999;
    double left_diameter = 0;
    double right_diameter = 0;
};
// Averages both eyes and updates the range. Calling it again with the same eyes gives the same result
SingleEyeData combine_eyes(const UnifiedTrackingData& data, PupilRange& range);

struct NamedValue {
    std::string_view name;  // static storage
    double value = 0;
};
struct NamedFlag {
    std::string_view name;
    bool value = false;
};

inline constexpr size_t kOutputCount = kShapeCount + 94;
inline constexpr size_t kLegacyOutputCount = 28;
// Every v2 parameter ("v2/JawOpen"), head pose included (not tracked: 0). combined is from combine_eyes().
// The same names in the same order every call, so callers may keep positions
std::array<NamedValue, kOutputCount> compute_outputs(const UnifiedTrackingData& data, const SingleEyeData& combined);
// The v1 eye parameters ("LeftEyeX") of avatars older than Unified Expressions. Fixed order too
std::array<NamedValue, kLegacyOutputCount> compute_legacy_outputs(const UnifiedTrackingData& data, const SingleEyeData& combined);

struct LegacyLids {
    std::array<NamedValue, 6> bits;    // what the bit parameters of these packed lids encode instead of the lid
    std::array<NamedFlag, 6> toggles;  // sent as plain bools
};
// Fixed order. nullopt when a lid is not finite
std::optional<LegacyLids> compute_legacy_lid_bits(const UnifiedTrackingData& data);
// VRCFT gives these no bit parameters
bool legacy_without_bits(std::string_view name);

struct PitchYaw {
    double pitch = 0;  // degrees, positive looking down
    double yaw = 0;    // degrees, positive looking right
};
PitchYaw native_pitch_yaw(const SingleEyeData& eye, const GazeLimits& limits);
// /tracking/eye/EyesClosedAmount: 0 open, 1 closed
double native_eyes_closed_amount(const UnifiedTrackingData& data);

inline constexpr size_t kFaceV1EyeKeys = 14;
inline constexpr size_t kFaceV1Size = kFaceV1EyeKeys + kShapeCount;
static_assert(kFaceV1Size == 102);
// The /tracking/face/v1 payload: 14 eye bytes, then one per Shape. 0..1 becomes 0..255, not finite becomes 0
std::array<uint8_t, kFaceV1Size> compute_face_v1(const UnifiedTrackingData& data, const SingleEyeData& combined);
constexpr size_t face_v1_index(Shape shape) { return kFaceV1EyeKeys + static_cast<size_t>(shape); }

// An eye tracker's parameter. False for the mouth, jaw, tongue, nose and head, which are a face tracker's
bool is_eye_param(std::string_view name);

// Whether to send VRChat's native gaze / eyelids: not when the avatar has parameters of its own for them
bool native_gaze_relevant(const std::vector<AvatarParameter>& parameters);
bool native_eyelids_relevant(const std::vector<AvatarParameter>& parameters);

}  // namespace etvr::vrcft
