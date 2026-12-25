// Sending single OSC messages over UDP, and the guard around it (osc/osc.py)
#pragma once
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "core/clock.hpp"
#include "core/log.hpp"
#include "osc/osc_codec.hpp"

namespace etvr {

// Seconds that only go up. Replaced in tests
using MonotonicClock = std::function<double()>;

// Used by one thread at a time
class OscClient {
public:
    virtual ~OscClient() = default;
    // One UDP packet with one message. False when it was not sent
    virtual bool send_message(const std::string& address, const OscArgs& args) = 0;
};

// Resolves host now (may block on DNS), to an IPv4 address when it has one.
// Throws std::exception when it cannot; the client's send_message() throws too
std::unique_ptr<OscClient> open_osc_client(const std::string& host, int port);
using OscClientFactory = std::function<std::unique_ptr<OscClient>(const std::string& host, int port)>;

// Without the white space around it (str.strip), as every typed address is read
std::string trimmed(std::string_view text);

struct OscEndpoint {
    std::string host;
    int port = 0;
};
// host trimmed. Logs why and returns nullopt when the host is empty or the port is not in 1..65535
std::optional<OscEndpoint> validate_osc_endpoint(std::string_view label, std::string_view address, int port);

// Logs a repeating failure at most once per interval and key, then says how many were held back. Thread-safe
class ThrottledLog {
public:
    static constexpr double kIntervalS = 5.0;

    // module: the name log lines carry; must outlive this object
    explicit ThrottledLog(const char* module, double interval_s = kIntervalS, MonotonicClock clock = now_s);
    void write(log::Level level, const std::string& key, std::string message);

private:
    struct State {
        double last = 0;
        int suppressed = 0;
    };
    const char* module_;
    double interval_s_;
    MonotonicClock clock_;
    std::mutex mutex_;
    std::unordered_map<std::string, State> state_;
};

// Drops messages with NaN or infinity and turns every send error into a throttled warning and false. Never throws
class SafeOscClient final : public OscClient {
public:
    // client may be null (nothing is sent). client and log must outlive this object
    SafeOscClient(OscClient* client, std::string label, ThrottledLog& log);
    bool send_message(const std::string& address, const OscArgs& args) override;

private:
    OscClient* client_;
    std::string label_;
    ThrottledLog& log_;
};

}  // namespace etvr
