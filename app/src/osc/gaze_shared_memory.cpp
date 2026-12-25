#include "osc/gaze_shared_memory.hpp"

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include <miniz.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <numbers>
#include <system_error>
#include <utility>

#include "core/clock.hpp"
#include "core/log.hpp"
#include "platform/os.hpp"
#include "platform/process.hpp"
#include "platform/shared_memory.hpp"

namespace etvr::gaze_shm {
namespace {

const log::Logger logger("gaze_shared_memory");

constexpr char kMagic[4] = {'E', 'T', 'V', 'G'};
constexpr size_t kSeqOffset = 8;
constexpr size_t kCrcOffset = 12;

// etvr_gaze and etvr_gaze_eye. Every supported CPU is little-endian, as the block is
struct EyeRecord {
    float direction[3];
    float openness;
    float confidence;
    uint32_t flags;
    float reserved[2];
};
struct Block {
    char magic[4];
    uint16_t version;
    uint16_t size;
    uint32_t seq;
    uint32_t crc32;
    uint32_t clock;
    uint32_t sample_count;
    uint64_t pid;
    int64_t publish_time_ns;
    int64_t sample_time_ns;
    EyeRecord eyes[3];
    float fov[3];
    uint8_t reserved[100];
};
static_assert(sizeof(Block) == kSize && offsetof(Block, seq) == kSeqOffset && offsetof(Block, crc32) == kCrcOffset);
static_assert(offsetof(Block, clock) == kCrcStart && offsetof(Block, eyes) == 48 && offsetof(Block, fov) == 144);

uint32_t checksum(const Block& block) {
    return static_cast<uint32_t>(mz_crc32(MZ_CRC32_INIT, reinterpret_cast<const uint8_t*>(&block) + kCrcStart, kSize - kCrcStart));
}

Block to_block(const GazeSample& sample, uint32_t seq) {
    Block block{};
    std::memcpy(block.magic, kMagic, sizeof(kMagic));
    block.version = kVersion;
    block.size = static_cast<uint16_t>(kSize);
    block.seq = seq;
    block.clock = sample.clock;
    block.sample_count = sample.sample_count;
    block.pid = sample.pid;
    block.publish_time_ns = sample.publish_time_ns;
    block.sample_time_ns = sample.sample_time_ns;
    for (size_t i = 0; i < sample.eyes.size(); ++i) {
        const GazeEye& eye = sample.eyes[i];
        EyeRecord& record = block.eyes[i];
        for (size_t axis = 0; axis < 3; ++axis) record.direction[axis] = static_cast<float>(eye.direction[axis]);
        record.openness = static_cast<float>(eye.openness);
        record.confidence = static_cast<float>(eye.confidence);
        record.flags = eye.flags;
    }
    for (size_t i = 0; i < 3; ++i) block.fov[i] = static_cast<float>(sample.fov[i]);
    block.crc32 = checksum(block);
    return block;
}

}  // namespace

std::optional<uint32_t> clock_id() {
    if constexpr (os::kIsWindows) return kClockQpcNs;
    if constexpr (os::kIsLinux) return kClockMonotonicNs;
    return std::nullopt;
}

Direction direction_from_pitch_yaw(double pitch_deg, double yaw_deg) {
    constexpr double kRadians = std::numbers::pi / 180.0;
    const double up = -pitch_deg * kRadians;
    const double yaw = yaw_deg * kRadians;
    if (std::abs(yaw_deg) >= 89.0 || std::abs(pitch_deg) >= 89.0) {
        return {std::sin(yaw) * std::cos(up), std::sin(up), -std::cos(yaw) * std::cos(up)};
    }
    const double x = std::tan(yaw);
    const double y = std::tan(up);
    const double inverse = 1.0 / std::sqrt(x * x + y * y + 1.0);
    return {x * inverse, y * inverse, -inverse};
}

GazeEye combine(const GazeEye& left, const GazeEye& right) {
    GazeEye out;
    Direction sum{};
    int valid = 0, open = 0;
    double confidence = 0;
    for (const GazeEye* eye : {&left, &right}) {
        if (eye->flags & kFlagGazeValid) {
            for (size_t axis = 0; axis < 3; ++axis) sum[axis] += eye->direction[axis];
            confidence = valid++ ? std::min(confidence, eye->confidence) : eye->confidence;
        }
        if (eye->flags & kFlagOpennessValid) {
            out.openness += eye->openness;
            ++open;
        }
    }
    if (open) {
        out.openness /= open;
        out.flags = kFlagOpennessValid;
    }
    const double norm = std::sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]);
    if (valid && norm > 1e-6) {
        out.direction = {sum[0] / norm, sum[1] / norm, sum[2] / norm};
        out.confidence = confidence;
        out.flags |= kFlagGazeValid;
    }
    return out;
}

std::array<uint8_t, kSize> pack(const GazeSample& sample, uint32_t seq) {
    const Block block = to_block(sample, seq);
    std::array<uint8_t, kSize> bytes;
    std::memcpy(bytes.data(), &block, kSize);
    return bytes;
}

std::optional<GazeSample> read(const void* memory) {
    const auto* live_seq = reinterpret_cast<const volatile uint32_t*>(static_cast<const uint8_t*>(memory) + kSeqOffset);
    const uint32_t seq = *live_seq;
    std::atomic_thread_fence(std::memory_order_acquire);
    if (seq & 1) return std::nullopt;
    Block block;
    std::memcpy(&block, memory, kSize);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (*live_seq != seq) return std::nullopt;
    if (std::memcmp(block.magic, kMagic, sizeof(kMagic)) != 0 || block.version != kVersion || block.size != kSize ||
        block.crc32 != checksum(block)) {
        return std::nullopt;
    }
    GazeSample sample;
    sample.clock = block.clock;
    sample.sample_count = block.sample_count;
    sample.pid = block.pid;
    sample.publish_time_ns = block.publish_time_ns;
    sample.sample_time_ns = block.sample_time_ns;
    for (size_t i = 0; i < sample.eyes.size(); ++i) {
        const EyeRecord& record = block.eyes[i];
        sample.eyes[i] = {{record.direction[0], record.direction[1], record.direction[2]},
                          record.openness, record.confidence, record.flags};
    }
    for (size_t i = 0; i < 3; ++i) sample.fov[i] = block.fov[i];
    return sample;
}

struct GazeSharedMemory::Impl {
    std::string name;
    std::optional<uint32_t> clock;
    std::unique_ptr<SharedMemory> memory;
    uint32_t seq = 0;
    GazeSample sample;  // pid, clock and fov stay from one to the next
};

GazeSharedMemory::GazeSharedMemory(std::string name, std::optional<uint32_t> clock) : impl_(std::make_unique<Impl>()) {
    impl_->name = std::move(name);
    impl_->clock = clock;
}
GazeSharedMemory::~GazeSharedMemory() { close(); }

bool GazeSharedMemory::open() {
    if (impl_->memory) return true;
    if (!impl_->clock) {
        logger.info("Gaze shared memory: not supported on {}", os::platform_name());
        return false;
    }
    std::error_code error;
    impl_->memory = SharedMemory::create(impl_->name, kSize, error);
    if (!impl_->memory) {
        logger.warning("Gaze shared memory: could not create ({})", error.message());
        return false;
    }
    // Memory a reader kept open from an earlier run may hold an odd seq
    impl_->seq = (impl_->memory->load_u32(kSeqOffset) + 1) & ~1u;
    impl_->sample.clock = *impl_->clock;
    impl_->sample.pid = static_cast<uint64_t>(process::current_pid());
    impl_->sample.sample_count = 0;
    Block header{};
    std::memcpy(header.magic, kMagic, sizeof(kMagic));
    header.version = kVersion;
    header.size = static_cast<uint16_t>(kSize);
    header.seq = impl_->seq;
    std::memcpy(impl_->memory->writable_data(), &header, kCrcStart);
    logger.info("Gaze shared memory published at {}", impl_->name);
    return true;
}

bool GazeSharedMemory::is_open() const { return impl_->memory != nullptr; }

void GazeSharedMemory::set_fov(const std::array<double, 3>& fov_deg) { impl_->sample.fov = fov_deg; }

void GazeSharedMemory::publish(const GazeEye& left, const GazeEye& right, std::optional<int64_t> sample_time_ns) {
    if (!impl_->memory) return;
    GazeSample& sample = impl_->sample;
    sample.publish_time_ns = now_ns();
    sample.sample_time_ns = sample_time_ns.value_or(sample.publish_time_ns);
    if (++sample.sample_count == 0) sample.sample_count = 1;  // 0 means nothing published yet
    sample.eyes = {left, right, combine(left, right)};
    const Block block = to_block(sample, 0);

    impl_->memory->store_u32(kSeqOffset, ++impl_->seq);  // odd: readers back off
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(impl_->memory->writable_data() + kCrcOffset, &block.crc32, kSize - kCrcOffset);
    impl_->memory->store_u32(kSeqOffset, ++impl_->seq);
}

void GazeSharedMemory::close() {
    if (!impl_->memory) return;
    publish({}, {});
    impl_->memory.reset();
    SharedMemory::remove(impl_->name);
}

}  // namespace etvr::gaze_shm
