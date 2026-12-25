#include <cmath>
#include <cstring>

#include "../../../native/sdk/eyetrackvr_gaze.h"
#include "doctest.h"
#include "osc/foveation_gaze_sender.hpp"
#include "osc/gaze_shared_memory.hpp"
#include "osc_golden.hpp"
#include "osc_test_util.hpp"
#include "platform/named_mutex.hpp"
#include "platform/shared_memory.hpp"

using namespace etvr;
using namespace etvr::gaze_shm;

namespace {

GazeEye looking(double pitch, double yaw, double openness = 1.0) {
    return {direction_from_pitch_yaw(pitch, yaw), openness, 1.0, kFlagGazeValid | kFlagOpennessValid};
}
bool has_gaze(const GazeEye& eye) { return (eye.flags & kFlagGazeValid) != 0; }
void check_direction(const Direction& a, const Direction& b) {
    for (size_t i = 0; i < 3; ++i) CHECK(a[i] == doctest::Approx(b[i]).epsilon(1e-6).scale(1));
}
// The app's clock, or a stand-in so that the block is tested on every OS
uint32_t test_clock() { return clock_id().value_or(kClockMonotonicNs); }

std::unique_ptr<SharedMemory> reader(const std::string& name) {
    std::error_code error;
    auto memory = SharedMemory::open(name, kSize, error);
    REQUIRE(memory);
    return memory;
}

}  // namespace

TEST_CASE("the block has the bytes the Python app writes") {
    GazeSample sample;
    sample.clock = kClockMonotonicNs;
    sample.sample_count = 1;
    sample.pid = 4242;
    sample.publish_time_ns = 9876543210123;
    sample.sample_time_ns = 1234;
    sample.fov = {40.0, 15.0, 41.5};
    const GazeEye left = looking(-7.5, 12.25, 0.8);
    GazeEye right = looking(3.0, -89.5, 0.4);
    right.confidence = 0.5;
    sample.eyes = {left, right, combine(left, right)};
    const std::string hex = osc_test::golden().at("gaze_block");
    std::array<uint8_t, kSize> expected;
    REQUIRE(hex.size() == 2 * kSize);
    for (size_t i = 0; i < kSize; ++i) expected[i] = static_cast<uint8_t>(std::stoi(hex.substr(2 * i, 2), nullptr, 16));
    const auto python = read(expected.data()), ours = read(pack(sample, 2).data());
    REQUIRE(python);
    REQUIRE(ours);
    // The directions may differ in their last bit, and with them the checksum: the rest byte by byte
    for (size_t i = 0; i < 3; ++i) check_direction(ours->eyes[i].direction, python->eyes[i].direction);
    auto same_directions = *ours;
    for (size_t i = 0; i < 3; ++i) same_directions.eyes[i].direction = python->eyes[i].direction;
    CHECK(pack(same_directions, 2) == expected);
}

TEST_CASE("the C reader other programs use understands what the writer publishes") {
    const osc_test::TestConfig test;
    const std::string name = test.memory_name();
    GazeSharedMemory writer(name, test_clock());
    CHECK_FALSE(writer.is_open());
    REQUIRE(writer.open());
    writer.set_fov({40.0, 15.0, 41.0});
    const auto view = reader(name);
    etvr_gaze gaze;
    CHECK_FALSE(etvr_gaze_read(view->data(), &gaze));  // no sample yet
    CHECK_FALSE(read(view->data()));

    const int64_t before = now_ns();
    writer.publish(looking(-5, -10), looking(5, 10), 123456789);
    REQUIRE(etvr_gaze_read(view->data(), &gaze));
    CHECK(gaze.clock == test_clock());
    CHECK(gaze.sample_count == 1);
    CHECK(gaze.publisher_pid == static_cast<uint64_t>(process::current_pid()));
    CHECK(gaze.sample_time_ns == 123456789);
    CHECK(gaze.publish_time_ns >= before);
    CHECK(gaze.publish_time_ns <= now_ns());
    CHECK(gaze.fov_yaw_max_deg == 40.0f);
    CHECK(gaze.fov_pitch_up_deg == 15.0f);
    CHECK(gaze.fov_pitch_down_deg == 41.0f);
    CHECK(gaze.eyes[ETVR_GAZE_EYE_LEFT].direction[1] > 0);  // pitch is positive looking down
    CHECK(gaze.eyes[ETVR_GAZE_EYE_LEFT].direction[0] < 0);
    CHECK(gaze.eyes[ETVR_GAZE_EYE_COMBINED].direction[2] == doctest::Approx(-1.0));
    CHECK(etvr_gaze_usable(&gaze, now_ns()));

    // One eye closed: combined follows the open one. Without a capture time, the time of publishing
    writer.publish(looking(0, 0), {{0, 0, -1}, 0.1, 0.0, kFlagOpennessValid});
    const auto sample = read(view->data());
    REQUIRE(sample);
    CHECK(sample->sample_count == 2);
    CHECK(sample->sample_time_ns == sample->publish_time_ns);
    check_direction(sample->eyes[kCombined].direction, {0, 0, -1});
    CHECK(sample->eyes[kCombined].openness == doctest::Approx(0.55));

    // A reader that still holds the block sees that there is no gaze, not the last one
    writer.close();
    REQUIRE(etvr_gaze_read(view->data(), &gaze));
    CHECK(gaze.sample_count == 3);
    for (const etvr_gaze_eye& eye : gaze.eyes) CHECK(eye.flags == 0);
    if (!os::kIsWindows) {
        std::error_code error;
        CHECK_FALSE(SharedMemory::open(name, 0, error));
    }
}

TEST_CASE("readers reject a block that is being written, damaged or of another version") {
    GazeSample sample;
    sample.eyes[kLeft] = looking(1, 2);
    const auto good = pack(sample, 4);
    CHECK(read(good.data()));
    CHECK_FALSE(read(pack(sample, 5).data()));
    auto torn = good;
    torn[60] ^= 0xFF;
    CHECK_FALSE(read(torn.data()));
    auto newer = good;
    newer[4] = 2;
    CHECK_FALSE(read(newer.data()));
}

TEST_CASE("a writer that died in the middle of a sample does not lock readers out") {
    const osc_test::TestConfig test;
    const std::string name = test.memory_name();
    std::error_code error;
    const auto left_over = SharedMemory::create(name, kSize, error);
    REQUIRE(left_over);
    left_over->store_u32(8, 7);
    GazeSharedMemory writer(name, test_clock());
    REQUIRE(writer.open());
    CHECK(left_over->load_u32(8) == 8);
    writer.publish(looking(0, 0), looking(0, 0));
    CHECK(read(left_over->data()));
}

TEST_CASE("an unsupported system publishes nothing") {
    const osc_test::TestConfig test;
    const std::string name = test.memory_name();
    GazeSharedMemory writer(name, std::nullopt);
    CHECK_FALSE(writer.open());
    writer.publish(looking(0, 0), looking(0, 0));
    std::error_code error;
    CHECK_FALSE(SharedMemory::open(name, 0, error));
}

TEST_CASE("combined gaze needs a valid eye and a direction") {
    const GazeEye closed{{0, 0, -1}, 0.0, 0.0, kFlagOpennessValid};
    CHECK(combine(closed, closed).flags == kFlagOpennessValid);
    CHECK(combine({}, {}).flags == 0);
    CHECK_FALSE(has_gaze(combine(looking(0, 90), looking(0, -90))));  // they cancel out
}

TEST_CASE("sideways gaze does not stretch the vertical tangent") {
    const Direction d = direction_from_pitch_yaw(30, 40);
    CHECK(d[0] / -d[2] == doctest::Approx(std::tan(40 * 3.14159265358979 / 180)));
    CHECK(d[1] / -d[2] == doctest::Approx(-std::tan(30 * 3.14159265358979 / 180)));
}

// ---------------------------------------------------------------- the foveation sender

namespace {

struct Foveation {
    osc_test::TestConfig test;
    osc_test::RecordingClient client;
    std::string memory = test.memory_name();
    std::string mutex = "Local\\eyetrackvr-osc-gaze-test-" + std::to_string(process::current_pid());
    FoveationGazeSender sender{mutex, memory};
    Config config;

    Foveation() {
        config.eye_display_id = EyeId::Both;
        sender.start(config.settings, client);
    }
    static EyeInfo gaze(double x, double y, double blink = 1.0) {
        EyeInfo info;
        info.x = x;
        info.y = y;
        info.blink = blink;
        return info;
    }
};

}  // namespace

TEST_CASE("a closed eye borrows the open one, and a blink sends nothing") {
    Foveation f;
    f.sender.output_eye_info(EyeId::Left, f.gaze(0.4, 0.0), f.config);
    f.sender.output_eye_info(EyeId::Right, f.gaze(-0.9, 0.9, 0.1), f.config);
    REQUIRE(f.client.sent.size() == 2);
    CHECK(f.client.sent[0] == f.client.sent[1]);
    f.sender.output_eye_info(EyeId::Left, f.gaze(0.4, 0.0, 0.0), f.config);
    f.sender.output_eye_info(EyeId::Left, f.gaze(0.4, 0.0, NAN), f.config);
    f.sender.output_eye_info(EyeId::Both, f.gaze(0.4, 0.0), f.config);
    f.sender.output_eye_info(EyeId::Left, f.gaze(NAN, 0.0), f.config);
    CHECK(f.client.sent.size() == 2);
    f.sender.stop();
    f.sender.output_eye_info(EyeId::Left, f.gaze(0.4, 0.0), f.config);
    CHECK(f.client.sent.size() == 2);
}

TEST_CASE("the unfiltered gaze is used when there is one") {
    Foveation f;
    EyeInfo info = f.gaze(0.1, 0.1);
    info.dfr_x = 0.5;
    info.dfr_y = -0.25;
    f.sender.output_eye_info(EyeId::Left, info, f.config);
    f.sender.output_eye_info(EyeId::Left, f.gaze(0.5, -0.25), f.config);
    info = f.gaze(0.3, 0.2);
    info.dfr_x = NAN;
    info.dfr_y = 0.0;
    f.sender.output_eye_info(EyeId::Left, info, f.config);
    f.sender.output_eye_info(EyeId::Left, f.gaze(0.3, 0.2), f.config);
    REQUIRE(f.client.sent.size() == 4);
    CHECK(f.client.sent[0] == f.client.sent[1]);
    CHECK(f.client.sent[2] == f.client.sent[3]);
}

TEST_CASE("the shared block carries the gaze and the capture time while the sender runs") {
    Foveation f;
    CHECK(NamedMutex::exists(f.mutex).value_or(true));
    if (clock_id()) {
        const auto view = reader(f.memory);
        EyeInfo info = f.gaze(0.5, 0.5);
        info.capture_ts = 12.5;
        f.sender.output_eye_info(EyeId::Left, info, f.config);
        auto sample = read(view->data());
        REQUIRE(sample);
        CHECK(sample->sample_time_ns == 12'500'000'000);
        CHECK(sample->fov[0] == 40.0);
        CHECK(sample->eyes[kLeft].flags == (kFlagGazeValid | kFlagOpennessValid));
        CHECK(sample->eyes[kLeft].direction[0] > 0);
        CHECK(sample->eyes[kLeft].direction[1] > 0);
        CHECK(sample->eyes[kRight].flags == 0);  // has not reported yet
        check_direction(sample->eyes[kCombined].direction, sample->eyes[kLeft].direction);
        // A blink shows at once
        f.sender.output_eye_info(EyeId::Left, f.gaze(0.5, 0.5, 0.0), f.config);
        sample = read(view->data());
        REQUIRE(sample);
        CHECK_FALSE(has_gaze(sample->eyes[kCombined]));
    }
    f.sender.stop();
    CHECK_FALSE(NamedMutex::exists(f.mutex).value_or(false));
}

// ---------------------------------------------------------------- PimaxMagic4All's view of the headset

namespace {

constexpr double kRadians = 3.14159265358979323846 / 180.0;

// How far below the true gaze PimaxMagic4All 1.0 puts the sharp region, as a tangent
double region_below_gaze(bool upside_down, double up, double down, double gaze_up_tan) {
    const double pitch = -std::atan(gaze_up_tan) / kRadians;
    double received = std::sin(-pm4a_wire_angles(pitch, 0, pitch, 0)[0] * kRadians);  // its tracker reads y as a tangent
    if (upside_down) received = -received - 0.5;  // "invert_y_axis"
    double row = down - received;
    if (upside_down) row = up + down - row;
    return row - (up - gaze_up_tan);
}

struct HeadsetReset {
    HeadsetReset() { reset(); }
    ~HeadsetReset() { reset(); }
    static void reset() {
        set_headset_projection(std::vector<double>{-1.0, 1.0, -1.0, 1.0});
        set_vertical_flip(false);
    }
};
const std::vector<double> kQuest3 = {-1.376, 0.839, -1.428, 0.966};

}  // namespace

TEST_CASE("PimaxMagic4All gets the true tangents") {
    for (const auto& [pitch, yaw] : {std::pair(0.0, 0.0), {0.0, 30.0}, {-20.0, 0.0}, {15.0, -25.0}, {-10.0, 35.0}}) {
        const auto wire = pm4a_wire_angles(pitch, yaw, pitch, yaw, {});
        CHECK(std::sin(wire[1] * kRadians) * std::cos(wire[0] * kRadians) == doctest::Approx(std::tan(yaw * kRadians)).epsilon(1e-6).scale(1));
        CHECK(std::sin(-wire[0] * kRadians) == doctest::Approx(std::tan(-pitch * kRadians)).epsilon(1e-6).scale(1));
    }
    // Not ahead of the viewer: passed on as it is
    CHECK(pm4a_wire_angles(0, 90, 0, 90, {}) == std::array<double, 4>{0, 90, 0, 90});
    // Outside the unit disk: shortened, not bent
    const auto wire = pm4a_wire_angles(-25, -30, -25, -30, {-0.12233, 0.40630});
    const double x = std::sin(wire[1] * kRadians) * std::cos(wire[0] * kRadians), y = std::sin(-wire[0] * kRadians);
    CHECK(std::hypot(x, y) == doctest::Approx(0.97));
    CHECK(x / y == doctest::Approx((std::tan(-30 * kRadians) - 0.12233) / (std::tan(25 * kRadians) + 0.40630)));
}

TEST_CASE("the gaze is shifted for headsets whose view is wider on one side") {
    const HeadsetReset reset;
    CHECK(pm4a_bias().yaw_tan == 0.0);
    const double bias = set_headset_projection(kQuest3);
    CHECK(bias == doctest::Approx(-(1.376 - 0.839) / 4));
    // Unusable values keep the last good ones
    CHECK(set_headset_projection({}) == bias);
    CHECK(set_headset_projection(std::vector<double>{NAN, 1.0}) == bias);
    CHECK(set_headset_projection(std::vector<double>{-21.0, 1.0}) == bias);
    set_headset_projection(std::vector<double>{-1.2, 0.9});
    CHECK(pm4a_bias().up_tan == doctest::Approx(1.428 - 0.966));

    for (const double gaze : {0.0, 0.25, -0.6}) CHECK(region_below_gaze(false, 0.966, 1.428, gaze) == doctest::Approx(0).scale(1));
    set_vertical_flip(true);
    for (const double gaze : {0.0, 0.2, -0.3}) CHECK(region_below_gaze(true, 0.966, 1.428, gaze) == doctest::Approx(0).scale(1));
}
