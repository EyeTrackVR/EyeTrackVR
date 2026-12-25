#include "osc/osc_client.hpp"

#include <fmt/ranges.h>

#include <exception>
#include <stdexcept>
#include <utility>
#include <vector>

#include "platform/net.hpp"

namespace etvr {
namespace {

const log::Logger logger("osc");

class UdpOscClient final : public OscClient {
public:
    explicit UdpOscClient(net::Endpoint to) : to_(std::move(to)), socket_(to_.address.find(':') != std::string::npos) {
        if (net::is_loopback(to_.address)) socket_.connect(to_);
    }

    bool send_message(const std::string& address, const OscArgs& args) override {
        if (address.empty()) throw std::invalid_argument("OSC addresses cannot be empty");
        packet_.clear();
        osc::append_message(packet_, address, args);
        socket_.send_to(to_, packet_);
        return true;
    }

private:
    net::Endpoint to_;
    net::UdpSocket socket_;
    std::string packet_;
};

std::string describe(const OscArgs& args) {
    std::vector<std::string> values;
    for (const OscArg& arg : args) {
        if (const double* number = std::get_if<double>(&arg)) values.push_back(fmt::format("{}", *number));
    }
    return fmt::format("{}", fmt::join(values, ", "));
}

}  // namespace

std::unique_ptr<OscClient> open_osc_client(const std::string& host, int port) {
    // VRChat and the tools listen on IPv4, but "localhost" alone may give ::1 first
    std::vector<std::string> addresses = net::resolve(host);
    if (addresses.empty()) addresses = net::resolve(host, true);
    if (addresses.empty()) throw std::runtime_error("unknown host");
    return std::make_unique<UdpOscClient>(net::Endpoint{addresses[0], static_cast<uint16_t>(port)});
}

std::string trimmed(std::string_view text) {
    constexpr std::string_view kSpace = " \t\r\n\v\f";
    const size_t start = text.find_first_not_of(kSpace);
    if (start == std::string_view::npos) return "";
    return std::string(text.substr(start, text.find_last_not_of(kSpace) - start + 1));
}

std::optional<OscEndpoint> validate_osc_endpoint(std::string_view label, std::string_view address, int port) {
    std::string host = trimmed(address);
    if (host.empty()) {
        logger.error("{} OSC output disabled: address is empty", label);
        return std::nullopt;
    }
    if (port < 1 || port > 65535) {
        logger.error("{} OSC output disabled: port {} is not in the range 1-65535", label, port);
        return std::nullopt;
    }
    return OscEndpoint{std::move(host), port};
}

ThrottledLog::ThrottledLog(const char* module, double interval_s, MonotonicClock clock)
    : module_(module), interval_s_(interval_s), clock_(std::move(clock)) {}

void ThrottledLog::write(log::Level level, const std::string& key, std::string message) {
    {
        std::lock_guard lock(mutex_);
        const double now = clock_();
        const auto [state, first] = state_.try_emplace(key);
        if (!first && now - state->second.last < interval_s_) {
            ++state->second.suppressed;
            return;
        }
        if (state->second.suppressed) message += fmt::format(" ({} similar suppressed)", state->second.suppressed);
        state->second = {now, 0};
    }
    log::write(level, module_, message);
}

SafeOscClient::SafeOscClient(OscClient* client, std::string label, ThrottledLog& log)
    : client_(client), label_(std::move(label)), log_(log) {}

bool SafeOscClient::send_message(const std::string& address, const OscArgs& args) {
    if (!client_) return false;
    if (!all_finite(args)) {
        log_.write(log::Level::Warning, "nonfinite:" + label_,
                   fmt::format("Dropped {} OSC message {} with non-finite value {}", label_, address, describe(args)));
        return false;
    }
    try {
        return client_->send_message(address, args);
    } catch (const std::exception& error) {
        log_.write(log::Level::Warning, "send:" + label_,
                   fmt::format("{} OSC send of {} failed: {}", label_, address, error.what()));
    } catch (...) {
        log_.write(log::Level::Warning, "send:" + label_, fmt::format("{} OSC send of {} failed", label_, address));
    }
    return false;
}

}  // namespace etvr
