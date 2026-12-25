#include "osc/osc_receiver.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

#include "core/clock.hpp"
#include "core/log.hpp"
#include "core/sync.hpp"
#include "osc/oscquery.hpp"
#include "osc/vrcft_client.hpp"
#include "platform/net.hpp"

namespace etvr {
namespace {

const log::Logger logger("osc");

constexpr const char* kEveryAddress = "0.0.0.0";
constexpr double kReceiveWaitS = 3600;  // closing the socket ends it early

bool is_localhost(std::string_view address) {
    constexpr std::string_view kName = "localhost";
    return std::equal(address.begin(), address.end(), kName.begin(), kName.end(),
                      [](unsigned char a, char b) { return std::tolower(a) == b; });
}

// bool() of the value a listener got in Python
bool pressed(const OscArgs& args) {
    if (args.size() != 1) return !args.empty();
    return std::visit(
        [](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, OscBytes>) {
                return !value.empty();
            } else {
                return value != T{};
            }
        },
        args[0]);
}

}  // namespace

void OscListeners::add(std::string id, std::string address, std::vector<OscListener> listeners) {
    std::lock_guard lock(mutex_);
    groups_.push_back({std::move(id), std::move(address), std::move(listeners)});
}

bool OscListeners::move(std::string_view id, std::string address) {
    std::lock_guard lock(mutex_);
    const auto group = std::find_if(groups_.begin(), groups_.end(), [&](const Group& g) { return g.id == id; });
    if (group == groups_.end() || group->address == address) return false;
    group->address = std::move(address);
    std::rotate(group, group + 1, groups_.end());  // after the listeners already at the new address
    return true;
}

std::vector<OscListener> OscListeners::find(std::string_view address) const {
    std::lock_guard lock(mutex_);
    std::vector<OscListener> found;
    for (const Group& group : groups_) {
        if (group.address == address) found.insert(found.end(), group.listeners.begin(), group.listeners.end());
    }
    return found;
}

std::vector<std::string> OscListeners::addresses() const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> addresses;
    for (const Group& group : groups_) {
        if (std::find(addresses.begin(), addresses.end(), group.address) == addresses.end()) addresses.push_back(group.address);
    }
    return addresses;
}

std::string receiver_bind_address(std::string_view osc_address) {
    std::string address = trimmed(osc_address);
    if (is_localhost(address) || address == "::1") return address;
    if (address.rfind("127.", 0) == 0 && net::is_ipv4(address)) return address;
    return kEveryAddress;
}

struct OscReceiver::Impl {
    Impl(const OscListeners& osc_listeners, MonotonicClock monotonic) : listeners(osc_listeners), clock(std::move(monotonic)) {}

    const OscListeners& listeners;
    MonotonicClock clock;
    std::optional<net::UdpSocket> socket;
    std::optional<net::Endpoint> endpoint;  // unset: not bound
    std::unique_ptr<oscquery::Advertiser> advertiser;
    int http_port = 0;
    double avatar_changed_at = -std::numeric_limits<double>::infinity();
    std::atomic<bool> stopping{false};
    std::thread thread;

    // Any free loopback port, advertised to VRChat. False to fall back to the fixed port
    bool bind_oscquery(const mdns::SocketFactory& open_responder, int fixed_port) {
        try {
            net::UdpSocket free_port;
            free_port.bind(net::kLoopback, 0);
            const net::Endpoint bound = free_port.local();
            auto adverts = std::make_unique<oscquery::Advertiser>(open_responder);
            adverts->start(bound.port, endpoints());
            http_port = adverts->http_port();
            advertiser = std::move(adverts);
            socket = std::move(free_port);
            endpoint = bound;
            return true;
        } catch (const std::exception& error) {  // mDNS port, firewall or socket trouble
            logger.warning("OSCQuery unavailable ({}); falling back to fixed receiver port {}", error.what(), fixed_port);
            return false;
        }
    }

    void bind_fixed(const std::string& address, int port) {
        try {
            if (port < 0 || port > 65535) throw std::out_of_range("port must be 0-65535");
            net::UdpSocket fixed(address.find(':') != std::string::npos);
            fixed.bind(address, static_cast<uint16_t>(port));
            endpoint = fixed.local();
            socket = std::move(fixed);
        } catch (const std::exception& error) {
            logger.error("Failed to start OSC receiver on {}:{}: {}", address, port, error.what());
        }
    }

    // What VRChat may send us: write-only nodes
    oscquery::Endpoints endpoints() const {
        oscquery::Endpoints nodes = {{kAvatarChangeAddress, {"s", 2, "Avatar change"}}};
        for (const std::string& address : listeners.addresses()) nodes.try_emplace(address, oscquery::Endpoint{"T", 2, "EyeTrackVR control"});
        return nodes;
    }

    static void deliver(OscReceiver& receiver, const ParsedOscMessage& message) {
        try {
            receiver.handle(message.address, message.args);
        } catch (const std::exception& error) {
            logger.error("Handling OSC {} failed: {}", message.address, error.what());
        }
    }
    void run(OscReceiver& receiver) {
        log::set_thread_name("osc-receiver");
        while (!stopping) {
            try {
                const std::optional<net::Datagram> packet = socket->receive(kReceiveWaitS);
                if (!packet) continue;
                for (const ParsedOscMessage& message : osc::parse(packet->data)) deliver(receiver, message);
            } catch (const std::exception& error) {
                if (stopping) return;
                logger.error("OSC receive failed: {}", error.what());
                sleep_s(0.05);
            }
        }
    }
};

OscReceiver::OscReceiver(const Settings& settings, const OscListeners& listeners, mdns::SocketFactory open_responder, MonotonicClock clock)
    : impl_(std::make_unique<Impl>(listeners, std::move(clock))) {
    const std::string address = receiver_bind_address(settings.gui_osc_address);
    // VRChat on this PC finds the receiver itself; OSCQuery listens on loopback, which another PC can't reach
    if (settings.gui_osc_oscquery && address != kEveryAddress &&
        impl_->bind_oscquery(open_responder, settings.gui_osc_receiver_port)) {
        return;
    }
    impl_->bind_fixed(address, settings.gui_osc_receiver_port);
}
OscReceiver::~OscReceiver() { stop(); }

bool OscReceiver::bound() const { return impl_->endpoint.has_value(); }
std::string OscReceiver::address() const { return impl_->endpoint ? impl_->endpoint->address : ""; }
int OscReceiver::port() const { return impl_->endpoint ? impl_->endpoint->port : 0; }
int OscReceiver::oscquery_port() const { return impl_->http_port; }

void OscReceiver::start() {
    if (!bound() || impl_->stopping || impl_->thread.joinable()) return;
    logger.info("OSC listening on {}:{}", address(), port());
    impl_->thread = std::thread([this] { impl_->run(*this); });
}

void OscReceiver::stop() {
    if (impl_->stopping.exchange(true) || !bound()) return;
    logger.info("Exiting OSC receiver");
    // Say goodbye over mDNS before the port closes, so that VRChat stops sending
    if (impl_->advertiser) impl_->advertiser->stop();
    impl_->socket->close();
    if (impl_->thread.joinable()) impl_->thread.join();
}

void OscReceiver::handle(const std::string& address, const OscArgs& args) {
    if (address == kAvatarChangeAddress) {
        impl_->avatar_changed_at = impl_->clock();
    } else if (address != kFullFaceAddress && impl_->clock() - impl_->avatar_changed_at < kAvatarLoadS) {
        if (pressed(args)) logger.info("OSC {} ignored: sent by the avatar that just loaded", address);
        return;
    }
    for (const OscListener& listener : impl_->listeners.find(address)) listener(args);
}

}  // namespace etvr
