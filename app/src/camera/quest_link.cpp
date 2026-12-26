#include "camera/quest_link.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include "camera/byte_order.hpp"
#include "camera/quest_stream.hpp"
#include "camera/source_address.hpp"
#include "core/ascii.hpp"
#include "core/log.hpp"
#include "core/sync.hpp"
#include "platform/net.hpp"

namespace etvr {
namespace {

const log::Logger logger("quest_link");

constexpr double kProbeS = 2.0;
constexpr double kSubscribeS = 1.0;
constexpr double kDeviceTtlS = 6.0;
constexpr double kTrackingTtlS = 1.0;
constexpr double kAdaptersS = 30.0;  // how often the PC's own addresses are looked up again
constexpr size_t kNameCharacters = 40;
constexpr size_t kModelCharacters = 80;

constexpr double kNever = -std::numeric_limits<double>::infinity();

// ---- Text: UTF-8, limited in characters

bool is_utf8(std::string_view text) {
    for (size_t i = 0; i < text.size();) {
        const auto byte = [&](size_t at) { return at < text.size() ? static_cast<unsigned char>(text[at]) : 0u; };
        const unsigned lead = byte(i);
        const size_t size = lead < 0x80 ? 1 : lead < 0xC2 ? 0 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : lead < 0xF5 ? 4 : 0;
        if (size == 0) return false;
        for (size_t k = 1; k < size; ++k) {
            if ((byte(i + k) & 0xC0) != 0x80) return false;
        }
        // Overlong forms, surrogates, and beyond U+10FFFF
        if ((lead == 0xE0 && byte(i + 1) < 0xA0) || (lead == 0xED && byte(i + 1) > 0x9F) || (lead == 0xF0 && byte(i + 1) < 0x90) ||
            (lead == 0xF4 && byte(i + 1) > 0x8F))
            return false;
        i += size;
    }
    return true;
}

std::string_view first_characters(std::string_view text, size_t count) {
    for (size_t i = 0; i < text.size(); ++i) {
        const bool starts_one = (static_cast<unsigned char>(text[i]) & 0xC0) != 0x80;
        if (starts_one && count-- == 0) return text.substr(0, i);
    }
    return text;
}

// ---- Reading a reply

bool is_empty(const Json& value) {
    if (value.is_null()) return true;
    if (value.is_boolean()) return !value.get<bool>();
    if (value.is_number()) return value.get<double>() == 0.0;
    return value.is_string() ? value.get_ref<const std::string&>().empty() : value.empty();
}

std::string text_of(const Json& reply, const char* key, const char* fallback) {
    const auto found = reply.find(key);
    // A list or object is no text, and writing out a deeply nested one would run out of stack
    if (found == reply.end() || found->is_structured() || is_empty(*found)) return fallback;
    return found->is_string() ? found->get<std::string>() : found->dump();
}

// nullopt when it is no number. 0 for a port that can't exist
std::optional<int> port_of(const Json& reply, const char* key) {
    const auto found = reply.find(key);
    if (found == reply.end()) return 0;
    double port = 0;
    if (found->is_string()) {
        const std::string_view text = ascii::trimmed(found->get_ref<const std::string&>());
        int64_t number = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
        if (error == std::errc::invalid_argument || end != text.data() + text.size()) return std::nullopt;
        port = error == std::errc() ? static_cast<double>(number) : 0.0;
    } else if (found->is_number()) {
        port = std::trunc(found->get<double>());
    } else if (found->is_boolean()) {
        port = found->get<bool>() ? 1 : 0;
    } else {
        return std::nullopt;
    }
    return port > 0 && port <= 65535 ? static_cast<int>(port) : 0;
}

bool lists(const Json& eyes, const char* side) {
    if (eyes.is_string()) return eyes.get_ref<const std::string&>().find(side) != std::string::npos;
    if (eyes.is_object()) return eyes.contains(side);
    return std::any_of(eyes.begin(), eyes.end(), [&](const Json& eye) { return eye.is_string() && eye.get_ref<const std::string&>() == side; });
}

// ---- Reading a pass

// The string at the start of data, taken off together with its padding
std::optional<std::string_view> take_osc_string(std::string_view& data) {
    const size_t size = data.find('\0');
    if (size == std::string_view::npos || data.size() < (size / 4 + 1) * 4) return std::nullopt;
    const std::string_view text = data.substr(0, size);
    data.remove_prefix((size / 4 + 1) * 4);
    return text;
}

int32_t take_int(std::string_view& data) {
    const auto value = static_cast<int32_t>(byte_order::load_be<uint32_t>(data.data()));
    data.remove_prefix(4);
    return value;
}
float take_float(std::string_view& data) {
    const auto value = std::bit_cast<float>(byte_order::load_be<uint32_t>(data.data()));
    data.remove_prefix(4);
    return value;
}

}  // namespace

bool quest_tracks(const Config& config) {
    bool any = false;
    for (const CaptureSource* source : {&config.left_eye.capture_source, &config.right_eye.capture_source}) {
        if (!has_source(*source)) continue;
        if (!is_quest_source(*source)) return false;
        any = true;
    }
    return any;
}

bool is_quest_source(const CaptureSource& source) { return source_address::after_scheme(source, kQuestSourcePrefix).has_value(); }
std::optional<EyeId> quest_source_side(const CaptureSource& source) { return source_address::side(source, kQuestSourcePrefix); }

std::vector<std::string> QuestDevice::sources() const {
    const char* prefix = mode == kQuestModeStream ? kQuestStreamSourcePrefix : mode == kQuestModeTrack ? kQuestSourcePrefix : nullptr;
    std::vector<std::string> found;
    if (prefix && left) found.push_back(prefix + std::string("left"));
    if (prefix && right) found.push_back(prefix + std::string("right"));
    return found;
}

std::string quest_control_packet(std::string_view kind, std::string_view name) {
    const auto quoted = [](std::string_view text) { return Json(std::string(text)).dump(-1, ' ', true, Json::error_handler_t::replace); };
    return fmt::format(R"({{"etvr": {}, "name": {}, "v": {}}})", quoted(kind), quoted(name), kQuestProtocol);
}

std::optional<QuestDevice> parse_quest_reply(std::string_view datagram, const std::string& address) {
    const Json reply = Json::parse(datagram, nullptr, false);
    if (!reply.is_object()) return std::nullopt;
    const auto kind = reply.find("etvr");
    if (kind == reply.end() || *kind != "quest") return std::nullopt;
    const auto port = port_of(reply, "stream");
    if (!port) return std::nullopt;

    QuestDevice device;
    device.name = first_characters(text_of(reply, "name", "Quest"), kNameCharacters);
    device.address = address;
    device.mode = text_of(reply, "mode", "");
    device.stream_port = *port;
    device.pc = text_of(reply, "pc", "");
    if (const auto eyes = reply.find("eyes"); eyes != reply.end() && !is_empty(*eyes)) {
        if (!eyes->is_string() && !eyes->is_structured()) return std::nullopt;
        device.left = lists(*eyes, "left");
        device.right = lists(*eyes, "right");
    }
    return device;
}

std::optional<QuestPass> parse_quest_pass(std::string_view datagram, double now) {
    // int seq, int valid eyes, int frame age in ms, string model, the 12 outputs, 2 pupils
    constexpr std::string_view kTypes = ",iiisffffffffffffff";
    if (take_osc_string(datagram) != std::string_view(kQuestPassAddress) || take_osc_string(datagram) != kTypes) return std::nullopt;
    if (datagram.size() < 12) return std::nullopt;
    QuestPass pass;
    pass.seq = take_int(datagram);
    const int32_t valid = take_int(datagram);
    const int32_t age_ms = take_int(datagram);
    const auto model = take_osc_string(datagram);
    if (!model || !is_utf8(*model) || datagram.size() < 4 * (pass.raw.size() + 2)) return std::nullopt;
    pass.model = first_characters(*model, kModelCharacters);
    for (float& value : pass.raw) {
        value = take_float(datagram);
        if (!std::isfinite(value)) return std::nullopt;
    }
    const float left_pupil = take_float(datagram), right_pupil = take_float(datagram);
    if (std::isfinite(left_pupil) && std::isfinite(right_pupil)) pass.pupil = {left_pupil, right_pupil};
    pass.left_valid = valid & 1;
    pass.right_valid = valid & 2;
    pass.capture_ts = now - std::clamp(age_ms, 0, 1000) / 1000.0;
    return pass;
}

std::optional<QuestSwitchOffer> quest_switch_offer(const QuestDevice& device, std::string_view name, const CaptureSource& left,
                                                   const CaptureSource& right) {
    if (!device.left && !device.right) return std::nullopt;
    std::string prefix;
    if (device.mode == kQuestModeTrack) {
        if (device.pc.empty() || device.pc != first_characters(name, kNameCharacters)) return std::nullopt;
        prefix = kQuestSourcePrefix;
    } else if (device.mode == kQuestModeStream) {
        if (!is_quest_source(left) && !is_quest_source(right)) return std::nullopt;
        prefix = kQuestStreamSourcePrefix;
    } else {
        return std::nullopt;
    }
    const auto target = [&](bool offered, const char* side, const CaptureSource& current) -> CaptureSource {
        if (offered) return prefix + side;
        // An eye the Quest has no camera for keeps a camera of this PC, not a Quest one
        if (is_quest_source(current) || is_quest_stream_source(current)) return std::monostate{};
        return current;
    };
    const auto same = [](const CaptureSource& a, const CaptureSource& b) {
        const std::string first = source_text(a), second = source_text(b);
        return ascii::equals(ascii::trimmed(first), ascii::trimmed(second));
    };
    QuestSwitchOffer offer{device, target(device.left, "left", left), target(device.right, "right", right)};
    if (same(offer.left, left) && same(offer.right, right)) return std::nullopt;
    return offer;
}

// ---- The link

struct QuestLink::Impl {
    struct Heard {
        QuestDevice device;
        double seen = 0.0;
        std::optional<std::string> adapter;  // ours that heard it first
    };

    ConfigStore& store;
    const std::string name;
    Event stopping;
    Event probe_now;
    std::thread thread;
    std::unique_ptr<QuestStream> stream_owner;
    std::atomic<QuestStream*> stream{nullptr};

    mutable std::mutex devices_mutex;
    std::vector<Heard> heard;  // by first contact

    mutable std::mutex pass_mutex;
    mutable std::condition_variable new_pass;
    std::optional<QuestPass> pass;
    double pass_at = kNever;

    // The link's thread only
    std::map<std::string, net::UdpSocket> sockets;  // by the address of the adapter
    double next_adapters = 0.0;
    std::future<std::vector<std::string>> adapters;  // the lookup under way

    Impl(ConfigStore& config, std::string own_name) : store(config), name(own_name.empty() ? net::host_name() : std::move(own_name)) {}

    void sync_sockets(double now) {
        if (!adapters.valid()) {
            if (!sockets.empty() && now < next_adapters) return;
            // Looking up the host name can take seconds: neither passes nor stop() wait for it
            std::packaged_task<std::vector<std::string>()> lookup(net::local_addresses);
            adapters = lookup.get_future();
            std::thread(std::move(lookup)).detach();
        }
        const auto ready = [&](double seconds) {
            return adapters.wait_for(std::chrono::duration<double>(seconds)) == std::future_status::ready;
        };
        while (sockets.empty() && !stopping.is_set() && !ready(0.05)) {
        }
        if (!ready(0)) return;  // the next probe takes it
        next_adapters = now + kAdaptersS;
        std::vector<std::string> addresses = adapters.get();
        if (addresses.empty()) addresses.emplace_back();
        std::erase_if(sockets, [&](const auto& entry) { return std::find(addresses.begin(), addresses.end(), entry.first) == addresses.end(); });
        for (const std::string& address : addresses) {
            if (sockets.contains(address)) continue;
            try {
                net::UdpSocket socket;
                socket.set_broadcast(true);
                socket.bind(address, 0);
                sockets.emplace(address, std::move(socket));
            } catch (const std::system_error& e) {
                logger.debug("Quest link: cannot use {}: {}", address.empty() ? "the default adapter" : address, e.what());
            }
        }
    }

    static void send(net::UdpSocket& socket, const std::string& target, std::string_view packet) {
        try {
            socket.send_to({target, kQuestPort}, packet);
        } catch (const std::system_error&) {  // that adapter is offline
        }
    }

    void subscribe(double now) {
        std::vector<std::pair<std::string, std::optional<std::string>>> targets;
        {
            std::lock_guard lock(devices_mutex);
            for (const Heard& entry : heard) {
                if (now - entry.seen <= kDeviceTtlS && entry.device.mode == kQuestModeTrack)
                    targets.emplace_back(entry.device.address, entry.adapter);
            }
        }
        if (targets.empty()) return;
        const std::string packet = quest_control_packet("sub", name);
        for (const auto& [address, adapter] : targets) {
            // One adapter only: two would mean every pass twice
            if (const auto known = adapter ? sockets.find(*adapter) : sockets.end(); known != sockets.end()) {
                send(known->second, address, packet);
            } else {
                for (auto& [own, socket] : sockets) send(socket, address, packet);
            }
        }
    }

    void run(QuestLink& link) {
        double next_probe = 0.0, next_subscribe = 0.0;
        std::vector<std::pair<const std::string*, net::UdpSocket*>> open;
        std::vector<const net::UdpSocket*> waiting;
        while (!stopping.is_set()) {
            const double now = now_s();
            const bool wanted = link.wants_passes();
            if (now >= next_probe || probe_now.is_set()) {
                probe_now.clear();
                next_probe = now + kProbeS;
                sync_sockets(now);
                const std::string packet = quest_control_packet("probe", name);
                for (auto& [own, socket] : sockets) send(socket, "255.255.255.255", packet);
            }
            if (wanted && now >= next_subscribe) {
                next_subscribe = now + kSubscribeS;
                subscribe(now);
            }
            if (sockets.empty()) {
                stopping.wait_for(0.5);
                continue;
            }
            open.clear();
            waiting.clear();
            for (auto& [own, socket] : sockets) {
                open.emplace_back(&own, &socket);
                waiting.push_back(&socket);
            }
            std::vector<size_t> readable;
            try {
                readable = net::wait_readable(waiting, 0.1);
            } catch (const std::system_error&) {
                stopping.wait_for(0.1);
                continue;
            }
            for (const size_t index : readable) {
                try {
                    if (const auto datagram = open[index].second->receive(0))
                        link.handle(datagram->data, datagram->from.address, wanted, *open[index].first);
                } catch (const std::system_error&) {  // e.g. an adapter that went away
                }
            }
        }
    }
};

QuestLink::QuestLink(ConfigStore& store, std::string name) : impl_(std::make_unique<Impl>(store, std::move(name))) {}
QuestLink::~QuestLink() { stop(); }

void QuestLink::start() {
    if (impl_->stream_owner || impl_->stopping.is_set()) return;
    impl_->thread = std::thread([this] {
        log::set_thread_name("QuestLink");
        try {
            impl_->run(*this);
        } catch (const std::exception& e) {
            logger.error("The Quest link stopped: {}", e.what());
        }
        impl_->sockets.clear();
    });
    impl_->stream_owner = std::make_unique<QuestStream>(impl_->store, [this] { return devices(); });
    impl_->stream_owner->start();
    impl_->stream = impl_->stream_owner.get();
}

void QuestLink::stop() {
    impl_->stopping.set();
    if (impl_->stream_owner) impl_->stream_owner->stop();
    if (impl_->thread.joinable()) impl_->thread.join();
}

std::vector<QuestDevice> QuestLink::devices() const {
    const double now = now_s();
    std::vector<QuestDevice> found;
    std::lock_guard lock(impl_->devices_mutex);
    for (const Impl::Heard& entry : impl_->heard) {
        if (now - entry.seen <= kDeviceTtlS) found.push_back(entry.device);
    }
    return found;
}

bool QuestLink::tracking() const {
    std::lock_guard lock(impl_->pass_mutex);
    return now_s() - impl_->pass_at <= kTrackingTtlS;
}

std::optional<QuestPass> QuestLink::latest_pass() const {
    std::lock_guard lock(impl_->pass_mutex);
    return impl_->pass;
}

std::optional<QuestPass> QuestLink::wait_pass(std::optional<int32_t> after_seq, double timeout_s) const {
    std::unique_lock lock(impl_->pass_mutex);
    const bool is_new = impl_->new_pass.wait_for(lock, std::chrono::duration<double>(std::max(0.0, timeout_s)),
                                                 [&] { return impl_->pass && impl_->pass->seq != after_seq; });
    return is_new ? impl_->pass : std::nullopt;
}

std::optional<QuestSwitchOffer> QuestLink::switch_offer() const {
    const auto config = impl_->store.get();
    for (const QuestDevice& device : devices()) {
        if (auto offer = quest_switch_offer(device, impl_->name, config->left_eye.capture_source, config->right_eye.capture_source))
            return offer;
    }
    return std::nullopt;
}

std::vector<std::string> QuestLink::scan(double wait_s) {
    impl_->probe_now.set();
    impl_->stopping.wait_for(wait_s);
    std::vector<std::string> found;
    for (const QuestDevice& device : devices()) {
        for (std::string& source : device.sources()) found.push_back(std::move(source));
    }
    return found;
}

QuestStream* QuestLink::stream() const { return impl_->stream; }

bool QuestLink::wants_passes() const {
    const auto config = impl_->store.get();
    return quest_source_side(config->left_eye.capture_source) == EyeId::Left ||
           quest_source_side(config->right_eye.capture_source) == EyeId::Right;
}

void QuestLink::handle(std::string_view datagram, const std::string& address, bool wants_passes, const std::optional<std::string>& adapter) {
    const double now = now_s();
    if (!datagram.empty() && datagram.front() == '{') {
        auto device = parse_quest_reply(datagram, address);
        if (!device) return;
        std::lock_guard lock(impl_->devices_mutex);
        auto& heard = impl_->heard;
        auto entry = std::find_if(heard.begin(), heard.end(), [&](const Impl::Heard& known) { return known.device.address == address; });
        if (entry == heard.end()) entry = heard.insert(heard.end(), Impl::Heard{});
        entry->device = std::move(*device);
        entry->seen = now;
        if (!entry->adapter) entry->adapter = adapter;
        return;
    }
    if (!wants_passes) return;
    auto pass = parse_quest_pass(datagram, now);
    if (!pass) return;
    {
        std::lock_guard lock(impl_->pass_mutex);
        // UDP may reorder; a Quest app restart counts from 0 again
        const int64_t behind = impl_->pass ? int64_t{impl_->pass->seq} - pass->seq : 0;
        if (behind > 0 && behind < 1000 && now - impl_->pass_at < kTrackingTtlS) return;
        impl_->pass = std::move(pass);
        impl_->pass_at = now;
    }
    impl_->new_pass.notify_all();
}

// ---- The app's one link

namespace quest_link {
namespace {

struct Shared {
    std::mutex mutex;
    std::shared_ptr<QuestLink> link;
};
Shared& shared() {
    static auto* s = new Shared;  // never destroyed: capture threads may still ask during exit
    return *s;
}

}  // namespace

std::shared_ptr<QuestLink> current() {
    std::lock_guard lock(shared().mutex);
    return shared().link;
}

void start(ConfigStore& store) {
    std::lock_guard lock(shared().mutex);
    if (shared().link) return;
    auto link = std::make_shared<QuestLink>(store);
    link->start();
    shared().link = std::move(link);
}

std::optional<QuestPass> latest_pass() {
    const auto link = current();
    return link ? link->latest_pass() : std::nullopt;
}

std::optional<QuestPass> wait_pass(std::optional<int32_t> after_seq, double timeout_s) {
    if (const auto link = current()) return link->wait_pass(after_seq, timeout_s);
    sleep_s(timeout_s);
    return std::nullopt;
}

std::optional<QuestSwitchOffer> current_switch_offer() {
    const auto link = current();
    return link ? link->switch_offer() : std::nullopt;
}

std::vector<std::string> discover_quest_sources() {
    const auto link = current();
    return link ? link->scan() : std::vector<std::string>();
}

}  // namespace quest_link

}  // namespace etvr
