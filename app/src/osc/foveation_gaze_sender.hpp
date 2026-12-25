// Gaze for foveated rendering tools on this PC: UDP for PimaxMagic4All, and the shared memory (osc/foveation_gaze_sender.py)
#pragma once
#include <array>
#include <memory>
#include <span>
#include <string>

#include "core/config.hpp"
#include "core/eye.hpp"
#include "osc/gaze_shared_memory.hpp"
#include "osc/osc_client.hpp"

namespace etvr {

inline constexpr const char* kFoveationHost = "127.0.0.1";
inline constexpr int kFoveationPort = 9020;
inline constexpr const char* kFoveationAddress = "/tracking/eye/LeftRightPitchYaw";
// Windows named mutex, held while gaze is sent. PimaxMagic4All looks for it
inline constexpr const char* kFoveationMutex = "Local\\eyetrackvr-osc-gaze";
// Below this openness an eye's gaze is not used
inline constexpr double kFoveationMinOpenness = 0.25;

// Shifts added to the gaze sent to PimaxMagic4All, as tangents
struct Pm4aBias {
    double yaw_tan = 0;
    double up_tan = 0;
};
// These three hold process-wide state and may be called from any thread.
// GetProjectionRaw of the left eye: left, right, lower edge, upper edge. The vertical pair may be missing;
// unusable values keep the last good ones. Returns the sideways shift
double set_headset_projection(std::span<const double> left_eye_raw);
// The running game has PimaxMagic4All's "invert_y_axis" on
void set_vertical_flip(bool flipped);
Pm4aBias pm4a_bias();

// The angles (left pitch, left yaw, right pitch, right yaw, degrees) that make PimaxMagic4All end up with this gaze
std::array<double, 4> pm4a_wire_angles(double left_pitch, double left_yaw, double right_pitch, double right_yaw,
                                       const Pm4aBias& bias = pm4a_bias());

// Used by one thread
class FoveationGazeSender {
public:
    // Other names keep tests away from a running EyeTrackVR
    explicit FoveationGazeSender(std::string mutex_name = kFoveationMutex, std::string memory_name = gaze_shm::kName);
    ~FoveationGazeSender();  // stop()

    // client must stay valid until stop()
    void start(const Settings& settings, OscClient& client);
    void stop();
    // Uses the unsmoothed gaze (dfr_x / dfr_y) when there is one. Sends nothing over UDP while both eyes are closed
    void output_eye_info(EyeId eye, const EyeInfo& info, const Config& config);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
