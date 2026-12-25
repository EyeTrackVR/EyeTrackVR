#include "osc/babble_input.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/clock.hpp"
#include "core/log.hpp"
#include "core/sync.hpp"
#include "osc/osc_codec.hpp"
#include "platform/net.hpp"

namespace etvr {
namespace {

using vrcft::Shape;

const log::Logger logger("babble_input");

constexpr const char* kProcessNames[] = {"Baballonia.Desktop", "Babble_App"};

// One camera frame is 45 packets: let them arrive, then take them together
constexpr double kBurstS = 0.003;
constexpr int kMaxBurst = 512;

// Babble's names, as its VRCFaceTracking module maps them
using ShapeTable = std::unordered_map<std::string, std::vector<Shape>>;
const ShapeTable& shape_table() {
    using enum Shape;
    static const ShapeTable table = [] {
        ShapeTable shapes = {
            {"mouthFunnel", {LipFunnelUpperLeft, LipFunnelUpperRight, LipFunnelLowerLeft, LipFunnelLowerRight}},
            {"mouthPucker", {LipPuckerUpperLeft, LipPuckerUpperRight, LipPuckerLowerLeft, LipPuckerLowerRight}},
            {"mouthLeft", {MouthUpperLeft, MouthLowerLeft}},
            {"mouthRight", {MouthUpperRight, MouthLowerRight}},
            {"mouthRollUpper", {LipSuckUpperLeft, LipSuckUpperRight}},
            {"mouthRollLower", {LipSuckLowerLeft, LipSuckLowerRight}},
            {"mouthShrugUpper", {MouthRaiserUpper}},
            {"mouthShrugLower", {MouthRaiserLower}},
            {"mouthClose", {MouthClosed}},
            {"mouthSmileLeft", {MouthCornerPullLeft}},
            {"mouthSmileRight", {MouthCornerPullRight}},
        };
        // The rest differ in their first letter only
        for (const Shape shape :
             {CheekPuffLeft, CheekPuffRight, CheekSuckLeft, CheekSuckRight, JawLeft, JawRight, NoseSneerLeft, NoseSneerRight,
              MouthFrownLeft, MouthFrownRight, MouthDimpleLeft, MouthDimpleRight, MouthUpperUpLeft, MouthUpperUpRight,
              MouthLowerDownLeft, MouthLowerDownRight, MouthPressLeft, MouthPressRight, MouthStretchLeft, MouthStretchRight,
              TongueLeft, TongueRight, TongueTwistLeft, TongueTwistRight, JawOpen, JawForward, TongueOut, TongueUp, TongueDown,
              TongueRoll, TongueBendDown, TongueCurlUp, TongueSquish, TongueFlat}) {
            std::string name(vrcft::kShapeNames[static_cast<size_t>(shape)]);
            name[0] = static_cast<char>(name[0] - 'A' + 'a');
            shapes[name] = {shape};
        }
        return shapes;
    }();
    return table;
}

void read_into(FaceShapes& out, std::string_view packet) {
    for (const ParsedOscMessage& message : osc::parse(packet)) {
        // Babble can put a prefix in front of the name
        const auto found = shape_table().find(message.address.substr(message.address.rfind('/') + 1));
        const double* value = message.args.empty() ? nullptr : std::get_if<double>(&message.args[0]);
        if (found == shape_table().end() || !value || !std::isfinite(*value)) continue;
        for (const Shape shape : found->second) out[shape] = std::clamp(*value, 0.0, 1.0);
    }
}

}  // namespace

namespace babble {

FaceShapes read_shapes(std::string_view packet) {
    FaceShapes shapes;
    read_into(shapes, packet);
    return shapes;
}

const FaceShapes& neutral_shapes() {
    static const FaceShapes neutral = [] {
        FaceShapes shapes;
        for (const auto& [name, targets] : shape_table()) {
            for (const Shape shape : targets) shapes[shape] = 0;
        }
        return shapes;
    }();
    return neutral;
}

bool app_running(const vrcft_app::ProcessCheck& running) {
    return std::any_of(std::begin(kProcessNames), std::end(kProcessNames), [&](const char* name) { return running(name); });
}

bool should_offer(const Settings& settings, const vrcft_app::ProcessCheck& running) {
    return settings.gui_pyvrcft && settings.gui_babble_offer && !settings.gui_babble && app_running(running) &&
           !running(vrcft_app::kProcessName);
}

}  // namespace babble

struct BabbleInput::Impl {
    const int port;
    const OnFace on_face;
    const BabbleTiming timing;
    std::atomic<BabbleState> state{BabbleState::Off};
    Event stop;
    std::thread thread;

    Impl(int chosen_port, OnFace callback, BabbleTiming chosen) : port(chosen_port), on_face(std::move(callback)), timing(chosen) {}

    void run() {
        log::set_thread_name("babble-input");
        while (!stop.is_set()) {
            try {
                if (port < 0 || port > 65535) {
                    throw std::system_error(std::make_error_code(std::errc::invalid_argument), "port must be 0-65535");
                }
                net::UdpSocket socket;
                socket.bind(net::kLoopback, static_cast<uint16_t>(port));
                state = BabbleState::Waiting;
                logger.info("Babble input: listening on port {}", port);
                listen(socket);
            } catch (const std::system_error& error) {
                if (state.exchange(BabbleState::Blocked) != BabbleState::Blocked) {
                    logger.warning("Babble input: cannot use port {} (is VRCFaceTracking running?): {}", port, error.what());
                }
                stop.wait_for(timing.retry_s);
            } catch (const std::exception& error) {
                logger.error("Babble input failed; trying again: {}", error.what());
                stop.wait_for(timing.retry_s);
            }
        }
    }

    void listen(net::UdpSocket& socket) {
        const Event::Watch stopped(&stop, [&socket] { socket.wake(); });
        double last = 0;
        while (!stop.is_set()) {
            const FaceShapes shapes = next_burst(socket);
            if (shapes.empty()) {
                if (state == BabbleState::Receiving && now_s() - last > timing.silence_s) {
                    state = BabbleState::Waiting;
                    logger.info("Babble input: Babble stopped sending");
                    on_face(babble::neutral_shapes(), false);
                }
                continue;
            }
            last = now_s();
            if (state.exchange(BabbleState::Receiving) != BabbleState::Receiving) logger.info("Babble input: receiving mouth tracking");
            on_face(shapes, true);
        }
        // Turned off in the middle of an expression: don't leave the avatar's mouth that way
        if (state == BabbleState::Receiving) on_face(babble::neutral_shapes(), false);
    }

    FaceShapes next_burst(net::UdpSocket& socket) const {
        FaceShapes shapes;
        const std::optional<net::Datagram> first = socket.receive(timing.poll_s);
        if (!first) return shapes;
        sleep_s(kBurstS);
        read_into(shapes, first->data);
        for (int i = 0; i < kMaxBurst; ++i) {
            const std::optional<net::Datagram> packet = socket.receive(0);
            if (!packet) break;
            read_into(shapes, packet->data);
        }
        return shapes;
    }
};

BabbleInput::BabbleInput(int port, OnFace on_face, BabbleTiming timing) : impl_(std::make_unique<Impl>(port, std::move(on_face), timing)) {}
BabbleInput::~BabbleInput() { stop(); }

void BabbleInput::start() {
    if (impl_->thread.joinable() || impl_->stop.is_set()) return;
    impl_->state = BabbleState::Waiting;
    impl_->thread = std::thread([this] { impl_->run(); });
}

void BabbleInput::stop() {
    impl_->stop.set();
    if (impl_->thread.joinable()) impl_->thread.join();
    impl_->state = BabbleState::Off;
}

BabbleState BabbleInput::state() const { return impl_->state; }

}  // namespace etvr
