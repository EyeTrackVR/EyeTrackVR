#include "osc/vrcft_client.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cmath>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

#include "core/clock.hpp"
#include "core/log.hpp"
#include "osc/name_lookup.hpp"
#include "osc/osc_client.hpp"
#include "osc/params.hpp"

namespace etvr {
namespace {

using vrcft::AvatarInfo;
using vrcft::OutputSlot;
using vrcft::UnifiedTrackingData;

const log::Logger logger("pyvrcft");

constexpr const char* kFaceV1Address = "/tracking/face/v1";
constexpr const char* kPitchYawAddress = "/tracking/eye/LeftRightPitchYaw";
constexpr const char* kEyesClosedAddress = "/tracking/eye/EyesClosedAmount";
constexpr const char* kForceRelevantAddress = "/vrcft/settings/forceRelevant";

// With nothing new the send thread still ticks this often. What changes the output wakes it
constexpr double kIdleTickS = 1.0;
constexpr double kReceiveS = 3600;      // stop() ends it early
constexpr double kDiscoverIdleS = 1.0;  // between looks at a known server that need not be asked

// Writes messages straight into bundles of at most osc::kMaxBundleSize bytes, by the rules of osc::pack_bundles()
class BundleWriter {
public:
    void add(std::string_view address, const OscArgs& args) {
        if (bundles_.empty()) begin();
        std::string& bundle = bundles_.back();
        const size_t start = bundle.size();
        bundle.append(4, '\0');
        try {
            osc::append_message(bundle, address, args);
        } catch (...) {
            bundle.resize(start);
            throw;
        }
        const auto size = static_cast<uint32_t>(bundle.size() - start - 4);
        for (int i = 0; i < 4; ++i) bundle[start + i] = static_cast<char>(size >> (24 - 8 * i));
        if (bundle.size() > osc::kMaxBundleSize && start > kHeader.size()) {
            const std::string moved = bundle.substr(start);
            bundle.resize(start);
            begin();
            bundles_.back() += moved;
        }
    }
    std::vector<std::string> take() {
        if (!bundles_.empty() && bundles_.back().size() == kHeader.size()) bundles_.pop_back();
        return std::move(bundles_);
    }

private:
    static constexpr std::string_view kHeader{"#bundle\0\0\0\0\0\0\0\0\1", 16};

    void begin() {
        bundles_.emplace_back().reserve(osc::kMaxBundleSize);
        bundles_.back() = kHeader;
    }
    std::vector<std::string> bundles_;
};

// A logical parameter and where the avatar takes it
struct HeldValue {
    std::string_view name;
    double value = 0;
    std::optional<double> bits;  // what its bit parameters encode instead
    std::vector<OutputSlot> slots;
    std::optional<OutputSlot> forced;  // forceRelevant's default address
};
struct HeldFlag {
    std::string_view name;
    bool value = false;
    std::vector<OutputSlot> slots;
    std::optional<OutputSlot> forced;
};

std::string default_address(std::string_view name) { return std::string(vrcft::kDefaultPrefix).append(name); }

// The value a VRChat endpoint got last; sent when it changes
template <class T>
bool changed(std::optional<T>& last, const T& value) {
    if (last == value) return false;
    last = value;
    return true;
}

// One tracking frame's outputs
struct Frame {
    bool send_eyes = false;
    bool send_face = false;
    std::array<vrcft::NamedValue, vrcft::kOutputCount> params;
    std::array<vrcft::NamedValue, vrcft::kLegacyOutputCount> legacy;
    std::optional<vrcft::LegacyLids> lids;
    std::array<double, 4> pitch_yaw{};  // left pitch, left yaw, right pitch, right yaw
    double eyes_closed = 0;
    std::optional<std::array<uint8_t, vrcft::kFaceV1Size>> face;
    std::optional<bool> eye_tracking_active;
    std::optional<bool> expression_tracking_active;
};

}  // namespace

struct VrcftClient::Impl {
    explicit Impl(VrcftClientOptions chosen)
        : options(std::move(chosen)), send_eyes(options.send_eyes), send_face(options.send_face), force_relevant(options.force_relevant) {
        param_positions.fill(-1);
        legacy_positions.fill(-1);
        bit_positions.fill(-1);
    }

    const VrcftClientOptions options;
    std::atomic<bool> send_eyes;
    std::atomic<bool> send_face;
    std::atomic<bool> force_relevant;

    // The newest frame not sent yet. A lock of its own: tracking never waits while an avatar is resolved
    std::mutex pending_mutex;
    std::optional<UnifiedTrackingData> pending;
    Event wake;

    mutable std::mutex mutex;  // all of this
    std::vector<HeldValue> values;
    std::vector<HeldFlag> flags;
    // Where each output of the pipeline is in values; -1 until it has had a value
    std::array<int, vrcft::kOutputCount> param_positions;
    std::array<int, vrcft::kLegacyOutputCount> legacy_positions;
    std::array<int, 6> bit_positions;
    std::optional<std::array<double, 4>> last_pitch_yaw;
    std::optional<double> last_eyes_closed;
    std::optional<std::array<uint8_t, vrcft::kFaceV1Size>> last_face;
    std::optional<AvatarInfo> avatar;
    unsigned avatar_generation = 0;  // a newer avatar change makes the running lookups worthless
    std::optional<net::Endpoint> server;  // VRChat's OSCQuery
    bool native_gaze_ok = true;
    bool native_lids_ok = true;
    bool native_face_ok = false;             // closed until VRChat says the avatar takes it
    std::optional<bool> full_face_reported;  // by OSC, which beats what OSCQuery says

    // Forwarded avatar changes, resolved one at a time, the newest only
    struct AvatarChange {
        std::string id;
        unsigned generation = 0;
    };
    mutable std::mutex change_mutex;
    std::condition_variable change_cv;
    std::optional<AvatarChange> next_change;
    std::string resolving_id;
    bool changes_closed = false;
    Event change_cancel;
    std::thread change_thread;

    std::mutex lifecycle;  // start() and stop()
    std::atomic<bool> running{false};
    std::atomic<bool> polls{false};
    Event stop;
    std::optional<net::UdpSocket> send_socket;
    std::optional<net::UdpSocket> receive_socket;
    std::vector<std::thread> threads;
    OscArgs arg = OscArgs(1);  // used again for every message; under mutex
    ThrottledLog throttled{"pyvrcft"};

    // ------------------------------------------------------------ outputs

    // With mutex held, as everything up to collect()
    void resolve(HeldValue& held) const {
        held.slots.clear();
        if (!avatar) return;
        held.slots = vrcft::resolve_slots(held.name, avatar->parameters, options.bool_threshold);
        if (vrcft::legacy_without_bits(held.name)) {
            held.slots.erase(std::remove_if(held.slots.begin(), held.slots.end(), [](const OutputSlot& s) { return s.binary(); }),
                             held.slots.end());
        }
    }
    void resolve(HeldFlag& held) const {
        held.slots.clear();
        if (avatar) held.slots = vrcft::resolve_bool_slots(held.name, avatar->parameters);
    }

    void hold(int& position, const vrcft::NamedValue& output) {
        if (!std::isfinite(output.value)) return;  // the last good one stays
        if (position < 0) {
            position = static_cast<int>(values.size());
            values.push_back({output.name, output.value, std::nullopt, {}, std::nullopt});
            resolve(values.back());
        }
        values[position].value = output.value;
    }
    void hold_flag(std::string_view name, bool value) {
        auto held = std::find_if(flags.begin(), flags.end(), [name](const HeldFlag& f) { return f.name == name; });
        if (held == flags.end()) {
            flags.push_back({name, value, {}, std::nullopt});
            held = flags.end() - 1;
            resolve(*held);
        }
        held->value = value;
    }

    void hold_frame(const Frame& frame) {
        for (size_t i = 0; i < frame.params.size(); ++i) {
            const bool wanted = frame.send_eyes == frame.send_face ? frame.send_eyes
                                : vrcft::is_eye_param(frame.params[i].name) ? frame.send_eyes
                                                                            : frame.send_face;
            if (wanted) hold(param_positions[i], frame.params[i]);
        }
        if (frame.send_eyes) {
            for (size_t i = 0; i < frame.legacy.size(); ++i) hold(legacy_positions[i], frame.legacy[i]);
        }
        if (frame.send_eyes && frame.lids) {
            for (size_t i = 0; i < frame.lids->bits.size(); ++i) {
                const vrcft::NamedValue& bits = frame.lids->bits[i];
                if (bit_positions[i] < 0) {
                    const auto held =
                        std::find_if(values.begin(), values.end(), [&bits](const HeldValue& v) { return v.name == bits.name; });
                    if (held == values.end()) continue;
                    bit_positions[i] = static_cast<int>(held - values.begin());
                }
                values[bit_positions[i]].bits = bits.value;
            }
            for (const vrcft::NamedFlag& toggle : frame.lids->toggles) hold_flag(toggle.name, toggle.value);
        }
        if (frame.send_eyes && frame.eye_tracking_active) hold_flag("EyeTrackingActive", *frame.eye_tracking_active);
        if (frame.expression_tracking_active) {
            hold_flag("ExpressionTrackingActive", *frame.expression_tracking_active);
            hold_flag("LipTrackingActive", *frame.expression_tracking_active);
        }
    }

    void emit(BundleWriter& out, OutputSlot& slot, double value) {
        try {
            std::optional<OscArg> wire = slot.update(value);
            if (!wire) return;
            arg[0] = std::move(*wire);
            out.add(slot.address(), arg);
        } catch (const std::exception& error) {
            throttled.write(log::Level::Error, "encode", fmt::format("Failed to encode {}={}: {}", slot.address(), value, error.what()));
        }
    }

    void emit_held(BundleWriter& out) {
        if (force_relevant) {
            for (HeldValue& held : values) {
                if (!held.forced) held.forced = OutputSlot::make_float(default_address(held.name));
                emit(out, *held.forced, held.value);
            }
            for (HeldFlag& held : flags) {
                if (!held.forced) held.forced = OutputSlot::make_raw_bool(default_address(held.name));
                emit(out, *held.forced, held.value);
            }
            return;
        }
        for (HeldValue& held : values) {
            for (OutputSlot& slot : held.slots) emit(out, slot, slot.binary() ? held.bits.value_or(held.value) : held.value);
        }
        for (HeldFlag& held : flags) {
            for (OutputSlot& slot : held.slots) emit(out, slot, held.value);
        }
    }

    void emit_native(BundleWriter& out, const Frame& frame) {
        if (frame.send_eyes && native_gaze_ok) {
            const auto& [left_pitch, left_yaw, right_pitch, right_yaw] = frame.pitch_yaw;
            const bool finite = std::isfinite(left_pitch + left_yaw + right_pitch + right_yaw);
            if (finite && changed(last_pitch_yaw, frame.pitch_yaw)) {
                out.add(kPitchYawAddress, {left_pitch, left_yaw, right_pitch, right_yaw});
            }
        }
        if (frame.send_eyes && native_lids_ok && std::isfinite(frame.eyes_closed) && changed(last_eyes_closed, frame.eyes_closed)) {
            arg[0] = frame.eyes_closed;
            out.add(kEyesClosedAddress, arg);
        }
        // The gate may have closed since the frame was computed
        if (native_face_ok && frame.face && changed(last_face, *frame.face)) {
            out.add(kFaceV1Address, {OscBytes(frame.face->begin(), frame.face->end())});
        }
    }

    vrcft::PupilRange pupil_range;  // the collecting thread's

    Frame compute(const UnifiedTrackingData& data, bool face_open) {
        Frame frame;
        frame.send_eyes = send_eyes;
        frame.send_face = send_face;
        const vrcft::SingleEyeData combined = vrcft::combine_eyes(data, pupil_range);
        frame.params = vrcft::compute_outputs(data, combined);
        if (frame.send_eyes) {
            frame.legacy = vrcft::compute_legacy_outputs(data, combined);
            frame.lids = vrcft::compute_legacy_lid_bits(data);
            const vrcft::PitchYaw left = vrcft::native_pitch_yaw(data.left, data.limits);
            const vrcft::PitchYaw right = vrcft::native_pitch_yaw(data.right, data.limits);
            frame.pitch_yaw = {left.pitch, left.yaw, right.pitch, right.yaw};
            frame.eyes_closed = vrcft::native_eyes_closed_amount(data);
        }
        if (face_open) frame.face = vrcft::compute_face_v1(data, combined);
        frame.eye_tracking_active = data.eye_tracking_active;
        frame.expression_tracking_active = data.expression_tracking_active;
        return frame;
    }

    std::vector<std::string> collect() {
        std::optional<UnifiedTrackingData> data;
        {
            std::lock_guard lock(pending_mutex);
            data.swap(pending);
        }
        std::optional<Frame> frame;
        if (data) {
            bool face_open = false;
            {
                std::lock_guard lock(mutex);
                face_open = options.native_face && native_face_ok;
            }
            frame = compute(*data, face_open);  // without the lock
        }
        BundleWriter out;
        std::lock_guard lock(mutex);
        if (frame) hold_frame(*frame);
        emit_held(out);
        if (frame) emit_native(out, *frame);
        return out.take();
    }

    // ------------------------------------------------------------- avatar

    unsigned next_generation() {
        std::lock_guard lock(mutex);
        return ++avatar_generation;
    }

    // With mutex held
    void set_full_face(bool accepted) {
        if (accepted != native_face_ok) last_face.reset();
        native_face_ok = accepted;
    }
    void reset_full_face() {
        std::lock_guard lock(mutex);
        full_face_reported.reset();
        set_full_face(false);
    }

    void forget_server(const net::Endpoint& endpoint) {
        std::lock_guard lock(mutex);
        if (server != endpoint) return;
        // VRChat quit or restarted on another port: discovery finds it again
        logger.info("VRChat OSCQuery at http://{}:{} stopped answering", endpoint.address, endpoint.port);
        server.reset();
    }
    std::optional<net::Endpoint> known_server() const {
        std::lock_guard lock(mutex);
        return server;
    }

    bool has_avatar() const {
        std::lock_guard lock(mutex);
        return avatar.has_value();
    }

    // Looks the avatar up and matches every held value against its parameters. avatar_id: "" for the one VRChat names.
    // retry: an avatar without parameters is looked up again. generation: nullopt for the current one
    void resolve_avatar(const std::string& avatar_id, bool retry, std::optional<unsigned> generation, const Event* cancel) {
        std::optional<net::Endpoint> endpoint;
        {
            std::lock_guard lock(mutex);
            if (!generation) generation = avatar_generation;
            endpoint = server;
        }
        std::optional<AvatarInfo> info;
        if (endpoint) {
            info = options.deps.fetch_avatar(*endpoint, cancel);
            if (cancel && cancel->is_set()) return;
            if (!info) forget_server(*endpoint);
        }
        // OSCQuery names the avatar even when it lists no parameters
        const std::string lookup_id = !avatar_id.empty() ? avatar_id : info ? info->id : "";
        if ((!info || info->parameters.empty()) && !lookup_id.empty()) {
            if (std::optional<AvatarInfo> disk = options.deps.load_avatar_config(lookup_id)) {
                if (info && !disk->full_face_tracking) disk->full_face_tracking = info->full_face_tracking;
                info = std::move(disk);
            }
        }
        if (!info) {
            logger.warning("Could not resolve avatar config for '{}' (no OSCQuery endpoint and no disk config). "
                           "Parameters stay unresolved.",
                           avatar_id.empty() ? "<unknown>" : avatar_id);
            return;
        }
        if (info->id.empty()) info->id = avatar_id;
        use_avatar(std::move(*info), retry, *generation);
    }

    void use_avatar(AvatarInfo info, bool retry, unsigned generation) {
        std::string summary;
        {
            std::lock_guard lock(mutex);
            if (generation != avatar_generation) return;
            if (retry && info.parameters.empty() && avatar && avatar->id == info.id) return;  // still nothing to match
            avatar = std::move(info);
            for (HeldValue& held : values) resolve(held);
            for (HeldFlag& held : flags) resolve(held);
            native_gaze_ok = vrcft::native_gaze_relevant(avatar->parameters);
            native_lids_ok = vrcft::native_eyelids_relevant(avatar->parameters);
            if (!full_face_reported && avatar->full_face_tracking) set_full_face(*avatar->full_face_tracking);
            summary = describe_avatar();
        }
        wake.set();
        logger.info("{}", summary);
    }

    // Which way the eyes go is the first thing to know when an avatar does not move
    std::string describe_avatar() const {
        const auto matched = std::count_if(values.begin(), values.end(), [](const HeldValue& v) { return !v.slots.empty(); });
        std::string native = "not sent: the avatar has its own eye parameters";
        if (native_gaze_ok || native_lids_ok) {
            native = fmt::format("sent for {}: the avatar has no parameters for them",
                                 native_gaze_ok && native_lids_ok ? "gaze and eyelids" : native_gaze_ok ? "gaze" : "eyelids");
        }
        return fmt::format("Avatar {} ({}): {} avatar params, {}/{} VRCFT params matched; VRChat native eye tracking (/tracking/eye/*) {}",
                           avatar->id.empty() ? "?" : avatar->id, avatar->name.empty() ? "?" : avatar->name, avatar->parameters.size(),
                           matched, values.size(), native);
    }

    void change_avatar(const std::string& avatar_id, const Event* cancel) {
        reset_full_face();
        resolve_avatar(avatar_id, false, next_generation(), cancel);
    }

    void dispatch(const std::string& address, const OscArgs& args, const Event* cancel) {
        if (args.empty()) return;
        if (address == kAvatarChangeAddress) {
            if (const auto* id = std::get_if<std::string>(&args[0])) change_avatar(*id, cancel);
        } else if (const bool* on = std::get_if<bool>(&args[0]); !on) {
            return;
        } else if (address == kFullFaceAddress) {
            {
                std::lock_guard lock(mutex);
                full_face_reported = *on;
                set_full_face(*on);
            }
            logger.info("Avatar native face tracking: {}", *on ? "True" : "False");
        } else if (address == kForceRelevantAddress) {
            force_relevant = *on;
            wake.set();
        }
    }

    // ------------------------------------------------- forwarded avatar changes

    void forward_change(const std::string& avatar_id) {
        reset_full_face();  // now, not on the other thread: a flag for the new avatar may follow at once
        std::lock_guard lock(change_mutex);
        if (changes_closed) return;
        next_change = AvatarChange{avatar_id, next_generation()};
        change_cancel.set();  // a lookup for the avatar before
        if (!change_thread.joinable()) change_thread = std::thread([this] { change_loop(); });
        change_cv.notify_one();
    }

    void change_loop() {
        log::set_thread_name("pyvrcft-avatar");
        std::unique_lock lock(change_mutex);
        for (;;) {
            change_cv.wait(lock, [this] { return changes_closed || next_change; });
            if (changes_closed) return;
            const AvatarChange change = std::move(*next_change);
            next_change.reset();
            resolving_id = change.id;
            change_cancel.clear();
            lock.unlock();
            try {
                resolve_avatar(change.id, false, change.generation, &change_cancel);
            } catch (const std::exception& error) {
                logger.error("Avatar lookup failed: {}", error.what());
            }
            lock.lock();
            resolving_id.clear();
        }
    }

    bool is_changing_to(const std::string& avatar_id) const {
        std::lock_guard lock(change_mutex);
        return next_change ? next_change->id == avatar_id : resolving_id == avatar_id;
    }

    void close_changes() {
        {
            std::lock_guard lock(change_mutex);
            changes_closed = true;
            next_change.reset();
            change_cancel.set();
        }
        change_cv.notify_one();
        if (change_thread.joinable()) change_thread.join();
    }

    // ------------------------------------------------------------ threads

    void send_loop() {
        log::set_thread_name("pyvrcft-send");
        const double interval = 1.0 / options.rate;
        double last_tick = -std::numeric_limits<double>::infinity();
        std::optional<net::Endpoint> target;
        while (!stop.is_set()) {
            // As soon as a frame arrives, not on a fixed timer
            const bool woke = wake.wait_for(kIdleTickS);
            if (const double delay = last_tick + interval - now_s(); delay > 0) stop.wait_for(delay);
            if (stop.is_set()) break;
            wake.clear();  // before collecting: a frame that arrives meanwhile wakes the next tick
            if (woke) last_tick = now_s();
            send_new(target, last_tick);
        }
        const bool unsent = [this] {
            std::lock_guard lock(pending_mutex);
            return pending.has_value();
        }();
        if (unsent) send_new(target, last_tick);  // such as a mouth that went back to neutral
    }

    void send_new(std::optional<net::Endpoint>& target, double& sent_at) {
        try {
            const std::vector<std::string> packets = collect();
            if (packets.empty()) return;
            sent_at = now_s();
            send(packets, target);
        } catch (const std::exception& error) {  // one bad frame must not end the output
            throttled.write(log::Level::Error, "send-loop", fmt::format("pyvrcft send loop error: {}", error.what()));
        }
    }

    // target: the resolved send_host, kept between calls
    void send(const std::vector<std::string>& packets, std::optional<net::Endpoint>& target) {
        try {
            if (!target) {
                std::optional addresses(std::vector<std::string>{options.send_host});
                if (!net::is_ipv4(options.send_host)) {
                    addresses = look_up_unless_stopped([host = options.send_host] { return net::resolve(host); }, &stop);
                }
                if (!addresses) return;  // stopping
                if (addresses->empty()) throw std::runtime_error("unknown host");
                const net::Endpoint found{addresses->front(), static_cast<uint16_t>(options.send_port)};
                send_socket.emplace();  // the last one may be connected to another address
                if (net::is_loopback(found.address)) send_socket->connect(found);
                target = found;
            }
            for (const std::string& packet : packets) send_socket->send_to(*target, packet);
        } catch (const std::exception& error) {
            target.reset();
            throttled.write(log::Level::Error, "sendto",
                            fmt::format("OSC send to {}:{} failed: {}", options.send_host, options.send_port, error.what()));
        }
    }

    void receive_loop() {
        log::set_thread_name("pyvrcft-recv");
        while (!stop.is_set()) {
            std::optional<net::Datagram> packet;
            try {
                packet = receive_socket->receive(kReceiveS);
            } catch (const std::exception&) {  // closed by stop()
                return;
            }
            if (!packet) continue;
            try {
                for (const ParsedOscMessage& message : osc::parse(packet->data)) dispatch(message.address, message.args, &stop);
            } catch (const std::exception& error) {
                throttled.write(log::Level::Error, "recv", fmt::format("Failed to handle OSC packet: {}", error.what()));
            }
        }
    }

    // Finds VRChat's OSCQuery server, so that an avatar loaded before we started is known too
    void discover_loop() {
        log::set_thread_name("pyvrcft-mdns");
        std::string polled_id;
        bool reported_missing = false;
        while (!stop.is_set()) {
            double pause = options.deps.discover_retry_s;
            try {
                pause = discover_step(polled_id, reported_missing);
            } catch (const std::exception& error) {
                throttled.write(log::Level::Error, "discover", fmt::format("VRChat discovery failed: {}", error.what()));
            }
            stop.wait_for(pause);
        }
    }

    // Returns the seconds to wait before the next step
    double discover_step(std::string& polled_id, bool& reported_missing) {
        if (const std::optional<net::Endpoint> endpoint = known_server()) {
            bool incomplete = false;
            {
                std::lock_guard lock(mutex);
                incomplete = !avatar || avatar->parameters.empty();
            }
            if (incomplete) {
                resolve_avatar("", true, std::nullopt, &stop);
            } else if (polls) {
                poll_avatar(*endpoint, polled_id);
            } else {
                return kDiscoverIdleS;
            }
            return options.deps.avatar_poll_s;
        }
        const std::optional<net::Endpoint> found = options.deps.discover(&stop);
        if (stop.is_set()) return 0;
        if (found) {
            {
                std::lock_guard lock(mutex);
                server = found;
            }
            logger.info("Found VRChat OSCQuery at http://{}:{}", found->address, found->port);
            if (!has_avatar()) resolve_avatar("", false, std::nullopt, &stop);
            if (known_server()) return 0;
        }
        if (!reported_missing && !has_avatar()) {
            reported_missing = true;
            logger.warning(
                "VRChat OSCQuery not found over mDNS (VRChat not running yet, OSC off, or mDNS blocked). Avatar parameters stay "
                "unknown until it is found or VRChat reports an avatar change; until then only VRChat native eye tracking "
                "(/tracking/eye/*) is sent, no face tracking parameters.");
        }
        return options.deps.discover_retry_s;
    }

    // Asks for the avatar's id only, and looks the avatar up when it changed. polled_id: the last answer
    void poll_avatar(const net::Endpoint& endpoint, std::string& polled_id) {
        const std::optional<std::string> id = options.deps.fetch_avatar_id(endpoint, &stop);
        if (stop.is_set()) return;
        if (!id) {
            forget_server(endpoint);
            polled_id.clear();
            return;
        }
        // One that a forwarded change is looking up is left alone; the next poll looks again in case that fails
        if (id->empty() || *id == polled_id || is_changing_to(*id)) return;
        bool known = false;
        {
            std::lock_guard lock(mutex);
            known = avatar && avatar->id == *id;
        }
        if (!known) change_avatar(*id, &stop);
        polled_id = *id;
    }

    void bind_receive_port() {
        if (options.recv_port == 0) return;
        try {
            if (options.recv_port < 0 || options.recv_port > 65535) throw std::out_of_range("port must be 0-65535");
            net::UdpSocket socket;
            socket.bind(net::kLoopback, static_cast<uint16_t>(options.recv_port));
            receive_socket = std::move(socket);
        } catch (const std::exception&) {
            logger.warning(
                "Could not bind OSC receive port {} (is VRCFT or another OSC app running?). Avatar-change detection is disabled; relying "
                "on OSCQuery polling / force_relevant.",
                options.recv_port);
        }
    }

    void start() {
        std::lock_guard lock(lifecycle);
        if (running) return;
        send_socket.emplace();
        bind_receive_port();
        polls = !receive_socket;
        stop.clear();
        {
            std::lock_guard changes(change_mutex);
            changes_closed = false;
        }
        running = true;
        threads.emplace_back([this] { send_loop(); });
        if (receive_socket) threads.emplace_back([this] { receive_loop(); });
        if (options.use_oscquery) threads.emplace_back([this] { discover_loop(); });
    }

    void finish() {
        std::lock_guard lock(lifecycle);
        running = false;
        stop.set();
        wake.set();
        if (receive_socket) receive_socket->close();
        close_changes();
        for (std::thread& thread : threads) thread.join();
        threads.clear();
        send_socket.reset();
        receive_socket.reset();
    }
};

VrcftClient::VrcftClient(VrcftClientOptions options) : impl_(std::make_unique<Impl>(std::move(options))) {}
VrcftClient::~VrcftClient() { stop(); }

void VrcftClient::start() { impl_->start(); }
void VrcftClient::stop() { impl_->finish(); }

void VrcftClient::update_tracking(const UnifiedTrackingData& data) {
    {
        std::lock_guard lock(impl_->pending_mutex);
        impl_->pending = data;
    }
    impl_->wake.set();
}
void VrcftClient::set_send_eyes(bool on) { impl_->send_eyes = on; }
void VrcftClient::set_send_face(bool on) { impl_->send_face = on; }

void VrcftClient::notify_avatar_change(const std::string& avatar_id) { impl_->forward_change(avatar_id); }
void VrcftClient::notify_full_face_tracking(bool accepted) { impl_->dispatch(kFullFaceAddress, {accepted}, nullptr); }

void VrcftClient::dispatch(const std::string& address, const OscArgs& args) {
    impl_->dispatch(address, args, impl_->running ? &impl_->stop : nullptr);
}
std::vector<std::string> VrcftClient::collect_packets() { return impl_->collect(); }

std::optional<AvatarInfo> VrcftClient::avatar() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->avatar;
}
bool VrcftClient::polls_avatar() const { return impl_->running && impl_->polls; }

}  // namespace etvr
