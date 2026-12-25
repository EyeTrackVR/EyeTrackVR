#include "osc/foveation_gaze_sender.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <numbers>
#include <optional>
#include <utility>

#include "core/log.hpp"
#include "osc/expressions.hpp"
#include "osc/vrchat_osc_sender.hpp"
#include "platform/named_mutex.hpp"

namespace etvr {
namespace {

const log::Logger logger("foveation_gaze_sender");

// With its "invert_y_axis" on, PimaxMagic4All 1.0 negates the gaze's vertical part and then takes this much off it
constexpr double kPm4aFlipOffsetTan = 0.5;
constexpr double kDegrees = 180.0 / std::numbers::pi;
const std::string kAddress = kFoveationAddress;

struct Headset {
    std::mutex mutex;
    Pm4aBias bias;
    bool flipped = false;
};
Headset& headset() {
    static Headset instance;
    return instance;
}

// Both edges of a view, as tangents. False when they cannot be real
bool usable(double a, double b) { return std::isfinite(a) && std::isfinite(b) && std::max(a, b) <= 20; }

}  // namespace

double set_headset_projection(std::span<const double> left_eye_raw) {
    Pm4aBias bias;
    {
        std::lock_guard lock(headset().mutex);
        Pm4aBias& current = headset().bias;
        if (left_eye_raw.size() < 2) return current.yaw_tan;
        const double outward = std::abs(left_eye_raw[0]), inward = std::abs(left_eye_raw[1]);
        if (!usable(outward, inward)) return current.yaw_tan;
        current.yaw_tan = -(outward - inward) / 4.0;
        if (left_eye_raw.size() >= 4) {
            const double down = std::abs(left_eye_raw[2]), up = std::abs(left_eye_raw[3]);
            if (usable(down, up)) current.up_tan = down - up;
        }
        bias = current;
    }
    logger.info("Foveation gaze: shifted {:.1f} degrees sideways and {:.1f} up for this headset's eye views",
                std::atan(bias.yaw_tan) * kDegrees, std::atan(bias.up_tan) * kDegrees);
    return bias.yaw_tan;
}

void set_vertical_flip(bool flipped) {
    std::lock_guard lock(headset().mutex);
    headset().flipped = flipped;
}

Pm4aBias pm4a_bias() {
    std::lock_guard lock(headset().mutex);
    return {headset().bias.yaw_tan, headset().flipped ? -kPm4aFlipOffsetTan : headset().bias.up_tan};
}

std::array<double, 4> pm4a_wire_angles(double left_pitch, double left_yaw, double right_pitch, double right_yaw, const Pm4aBias& bias) {
    const gaze_shm::Direction left = gaze_shm::direction_from_pitch_yaw(left_pitch, left_yaw);
    const gaze_shm::Direction right = gaze_shm::direction_from_pitch_yaw(right_pitch, right_yaw);
    const double x = (left[0] + right[0]) / 2.0, y = (left[1] + right[1]) / 2.0, z = (left[2] + right[2]) / 2.0;
    if (z > -0.05) return {left_pitch, left_yaw, right_pitch, right_yaw};  // not looking forward: nothing sensible to convert
    double tan_x = x / -z + bias.yaw_tan, tan_y = y / -z + bias.up_tan;
    // PimaxMagic4All decodes into a unit vector's x and y, which must stay inside the unit disk
    const double radius = std::hypot(tan_x, tan_y);
    if (radius > 0.97) {
        tan_x *= 0.97 / radius;
        tan_y *= 0.97 / radius;
    }
    const double up = std::asin(tan_y);
    const double yaw = std::asin(std::max(-1.0, std::min(1.0, tan_x / std::cos(up)))) * kDegrees;
    const double pitch = -(up * kDegrees);  // positive looking down
    return {pitch, yaw, pitch, yaw};
}

struct FoveationGazeSender::Impl {
    struct Eye {
        vrcft::SingleEyeData data;  // the last usable gaze
        gaze_shm::GazeEye shared;

        bool valid() const { return shared.flags & gaze_shm::kFlagGazeValid; }
    };

    Impl(std::string mutex_name, std::string memory_name) : mutex(std::move(mutex_name)), memory(std::move(memory_name)), args(4) {}

    OscClient* client = nullptr;
    vrcft::GazeLimits limits;
    NamedMutex mutex;
    gaze_shm::GazeSharedMemory memory;
    Eye left, right;
    std::optional<int64_t> sample_ns;
    OscArgs args;  // kept, so that sending allocates nothing

    void set_limits(const Settings& settings) {
        limits = vrcft::gaze_limits(settings);
        memory.set_fov({limits.yaw_max_deg, limits.pitch_up_deg, limits.pitch_down_deg});
    }

    void update(Eye& eye, const EyeInfo& info) {
        const double openness = info.blink;
        eye.shared.openness = std::min(std::max(openness, 0.0), 1.0);
        eye.shared.flags = gaze_shm::kFlagOpennessValid;
        // Unfiltered: the sharp region should follow a saccade at once
        double x = info.dfr_x.value_or(NAN), y = info.dfr_y.value_or(NAN);
        if (!std::isfinite(x) || !std::isfinite(y)) x = info.x, y = info.y;
        if (!std::isfinite(x) || !std::isfinite(y) || openness < kFoveationMinOpenness) {
            eye.shared.confidence = 0.0;
            return;
        }
        eye.data.gaze_x = x;
        eye.data.gaze_y = y;
        const vrcft::PitchYaw angles = vrcft::native_pitch_yaw(eye.data, limits);
        eye.shared.direction = gaze_shm::direction_from_pitch_yaw(angles.pitch, angles.yaw);
        eye.shared.confidence = 1.0;
        eye.shared.flags |= gaze_shm::kFlagGazeValid;
    }
};

FoveationGazeSender::FoveationGazeSender(std::string mutex_name, std::string memory_name)
    : impl_(std::make_unique<Impl>(std::move(mutex_name), std::move(memory_name))) {}
FoveationGazeSender::~FoveationGazeSender() { stop(); }

void FoveationGazeSender::start(const Settings& settings, OscClient& client) {
    impl_->client = &client;
    impl_->set_limits(settings);
    impl_->mutex.acquire();
    impl_->memory.open();
    logger.info("Foveation gaze sender started -> {}:{}", kFoveationHost, kFoveationPort);
}

void FoveationGazeSender::stop() {
    impl_->mutex.release();
    impl_->memory.close();
    if (std::exchange(impl_->client, nullptr)) logger.info("Foveation gaze sender stopped");
}

void FoveationGazeSender::output_eye_info(EyeId eye, const EyeInfo& info, const Config& config) {
    if (!impl_->client) return;
    impl_->set_limits(config.settings);
    if (!std::isfinite(info.blink)) return;
    const bool single = is_single_eye(config.eye_display_id);
    if (!single && eye != EyeId::Left && eye != EyeId::Right) return;
    Impl::Eye& left = impl_->left;
    Impl::Eye& right = impl_->right;
    if (single || eye == EyeId::Left) impl_->update(left, info);
    if (single || eye == EyeId::Right) impl_->update(right, info);

    if (info.capture_ts && std::isfinite(*info.capture_ts)) impl_->sample_ns = static_cast<int64_t>(*info.capture_ts * 1e9);
    // Published even in a blink: readers see at once that there is no gaze
    impl_->memory.publish(left.shared, right.shared, impl_->sample_ns);

    if (!left.valid() && !right.valid()) return;
    const vrcft::PitchYaw l = vrcft::native_pitch_yaw(left.valid() ? left.data : right.data, impl_->limits);
    const vrcft::PitchYaw r = vrcft::native_pitch_yaw(right.valid() ? right.data : left.data, impl_->limits);
    const std::array<double, 4> angles = pm4a_wire_angles(l.pitch, l.yaw, r.pitch, r.yaw);
    std::copy(angles.begin(), angles.end(), impl_->args.begin());
    impl_->client->send_message(kAddress, impl_->args);
}

}  // namespace etvr
