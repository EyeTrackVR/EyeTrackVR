// The classic output modes: VRCFT v1 and v2 avatar parameters and VRChat's native eye tracking (osc/vrchat_osc_sender.py)
#pragma once
#include <memory>
#include <optional>

#include "core/config.hpp"
#include "core/eye.hpp"
#include "osc/osc_client.hpp"

namespace etvr {

// A closed eye is resent as a burst of 5, at most once per this many seconds per eye
inline constexpr double kBlinkBurstIntervalS = 0.2;
// An unchanged avatar parameter is sent again after this long
inline constexpr double kResendIntervalS = 1.0;

// Lid values: 0 closed, kLidNormalOpen normally open, kLidFullWide wide open (the v2/EyeLid scale)
inline constexpr double kLidNormalOpen = 0.75;
inline constexpr double kLidFullWide = 0.95;

struct UnifiedLid {
    double openness = 0;  // 0..1
    double wide = 0;      // 0..1
};
UnifiedLid lid_to_unified(double lid);
// /tracking/eye/EyesClosedAmount for a lid value: 0 open, 1 closed
double native_eyes_closed(double lid);
// Tracker brow (0..1, 0.5 neutral) for the ETVR module, clamped. nullopt when not finite
std::optional<double> module_brow(double brow);
// The same as VRCFT's BrowExpression: -1..1, 0 neutral
std::optional<double> brow_expression(double brow);

// Config::eye_display_id is one eye: it drives both eyes of the avatar
constexpr bool is_single_eye(EyeId display) { return display == EyeId::Right || display == EyeId::Left; }

// Holds both eyes' last values between samples. Used by one thread
class VrchatOscSender {
public:
    explicit VrchatOscSender(MonotonicClock clock = now_s);
    ~VrchatOscSender();

    // Sends what the output mode in config.settings asks for (v2 wins over v1 over native; none sends nothing)
    void output_eye_info(EyeId eye, const EyeInfo& info, OscClient& client, const Config& config);
    // to_module: client is the ETVR module, which takes the tracker's 0..1 brow
    void output_eyebrow_info(EyeId eye, double brow, OscClient& client, const Config& config, bool to_module);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
