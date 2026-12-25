// The gaze block other programs read, version 1; layout in native/sdk/eyetrackvr_gaze.h (osc/gaze_shared_memory.py)
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace etvr::gaze_shm {

inline constexpr uint16_t kVersion = 1;
inline constexpr size_t kSize = 256;
inline constexpr size_t kCrcStart = 16;
inline constexpr const char* kWin32Name = "Local\\EyeTrackVR.Gaze.v1";
inline constexpr const char* kPosixPath = "/dev/shm/eyetrackvr_gaze_v1";
// The one for this OS
#ifdef _WIN32
inline constexpr const char* kName = kWin32Name;
#else
inline constexpr const char* kName = kPosixPath;
#endif

inline constexpr uint32_t kClockQpcNs = 1;
inline constexpr uint32_t kClockMonotonicNs = 2;
// The clock now_ns() reads, or nullopt where the block is not supported (macOS)
std::optional<uint32_t> clock_id();

inline constexpr size_t kLeft = 0, kRight = 1, kCombined = 2;
inline constexpr uint32_t kFlagGazeValid = 0x1;
inline constexpr uint32_t kFlagOpennessValid = 0x2;

using Direction = std::array<double, 3>;  // unit vector in head space: x right, y up, -z forward

struct GazeEye {
    Direction direction{0, 0, -1};
    double openness = 0;  // 0..1
    double confidence = 0;
    uint32_t flags = 0;
};

struct GazeSample {
    uint32_t clock = 0;
    uint32_t sample_count = 0;
    uint64_t pid = 0;
    int64_t publish_time_ns = 0;
    int64_t sample_time_ns = 0;  // when the camera frame was captured
    std::array<GazeEye, 3> eyes;  // kLeft, kRight, kCombined
    std::array<double, 3> fov{};  // degrees at gaze 1: yaw, pitch up, pitch down
};

// Degrees; pitch positive looking down, yaw positive looking right
Direction direction_from_pitch_yaw(double pitch_deg, double yaw_deg);
// The normalized average of the valid eyes
GazeEye combine(const GazeEye& left, const GazeEye& right);

// The whole block with its checksum, as a reader sees it once seq is written
std::array<uint8_t, kSize> pack(const GazeSample& sample, uint32_t seq);
// A consistent sample, or nullopt while it is being written or when it is not ours. block: kSize bytes, which another program
// may be writing
std::optional<GazeSample> read(const void* block);

// The writer. Used by one thread
class GazeSharedMemory {
public:
    // name: a Windows mapping name or a POSIX file path. Without a clock open() fails
    explicit GazeSharedMemory(std::string name = kName, std::optional<uint32_t> clock = clock_id());
    ~GazeSharedMemory();  // close()

    // False, with the reason logged, when not supported or refused
    bool open();
    bool is_open() const;
    // Degrees at gaze 1: yaw, pitch up, pitch down. Sent with the next sample
    void set_fov(const std::array<double, 3>& fov_deg);
    // Does nothing unless open. sample_time_ns is on now_ns()'s clock; the time of publishing when missing
    void publish(const GazeEye& left, const GazeEye& right, std::optional<int64_t> sample_time_ns = std::nullopt);
    // Publishes "no gaze" for readers that still hold the block, then removes it. Idempotent
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr::gaze_shm
