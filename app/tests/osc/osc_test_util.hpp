// Shared by the OSC tests: settings in a temporary folder, and stand-ins for what sends and receives
#pragma once
#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/log.hpp"
#include "osc/mdns.hpp"
#include "osc/osc_client.hpp"
#include "platform/net.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/process.hpp"

namespace etvr::osc_test {

inline bool wait_for(const std::function<bool()>& done, double timeout_s = 5.0) {
    const double end = now_s() + timeout_s;
    while (!done()) {
        if (now_s() > end) return false;
        sleep_s(0.002);
    }
    return true;
}

inline int free_udp_port() {
    net::UdpSocket socket;
    socket.bind(net::kLoopback, 0);
    return socket.local().port;
}

struct TestConfig {
    private_files::TempDir dir{"etvr-osc-"};
    ConfigStore store{dir.path()};

    TestConfig() {
        set([](Settings& s) {
            s.gui_pyvrcft = false;
            s.gui_foveation_gaze = false;
            s.gui_ROSC = false;
            s.gui_osc_port = 9100;  // recorded, never sent to
            s.gui_VRCFTModulePort = 9101;
            s.gui_osc_receiver_port = free_udp_port();
        });
    }
    void set(const std::function<void(Settings&)>& change) {
        store.edit([&](Config& config) { change(config.settings); });
    }
    void display(EyeId eye) {
        store.edit([&](Config& config) { config.eye_display_id = eye; });
    }
    // A memory name no running EyeTrackVR uses
    std::string memory_name() const {
        static std::atomic<int> count{0};
        const std::string tag = "eyetrackvr_gaze_test_" + std::to_string(process::current_pid()) + "_" + std::to_string(++count);
        return os::kIsWindows ? "Local\\" + tag : paths::to_utf8(dir.path() / tag);
    }
};

using Sent = std::pair<std::string, OscArgs>;

struct RecordingClient final : OscClient {
    std::vector<Sent> sent;
    bool send_message(const std::string& address, const OscArgs& args) override {
        sent.emplace_back(address, args);
        return true;
    }
};

// Every client the manager opens, with what went through it
class FakeNetwork {
public:
    OscClientFactory factory() {
        return [this](const std::string& host, int port) -> std::unique_ptr<OscClient> {
            std::lock_guard lock(mutex_);
            opened_.push_back(host + ":" + std::to_string(port));
            return std::make_unique<Client>(*this, port);
        };
    }
    std::vector<Sent> sent(int port) const {
        std::lock_guard lock(mutex_);
        const auto found = sent_.find(port);
        return found == sent_.end() ? std::vector<Sent>{} : found->second;
    }
    size_t count(int port, const std::string& address) const {
        size_t n = 0;
        for (const Sent& message : sent(port)) n += message.first == address;
        return n;
    }
    std::vector<std::string> opened() const {
        std::lock_guard lock(mutex_);
        return opened_;
    }

private:
    struct Client final : OscClient {
        Client(FakeNetwork& owner, int to) : network(owner), port(to) {}
        bool send_message(const std::string& address, const OscArgs& args) override {
            std::lock_guard lock(network.mutex_);
            network.sent_[port].emplace_back(address, args);
            return true;
        }
        FakeNetwork& network;
        int port;
    };
    mutable std::mutex mutex_;
    std::vector<std::string> opened_;
    std::map<int, std::vector<Sent>> sent_;
};

// An mDNS socket that hears the given packets, then nothing
class FakeMdns final : public mdns::Socket {
public:
    explicit FakeMdns(std::vector<net::Datagram> packets = {}) : packets_(std::move(packets)) {}
    bool join(const std::string&) override { return true; }
    bool send_multicast(std::string_view, const std::string&) override { return true; }
    bool send_to(const net::Endpoint&, std::string_view) override { return true; }
    Received receive(net::Datagram& packet, double timeout_s) override {
        if (next_ < packets_.size()) {
            packet = packets_[next_++];
            return Received::Packet;
        }
        sleep_s(std::min(timeout_s, 0.02));
        return Received::Timeout;
    }

private:
    std::vector<net::Datagram> packets_;
    size_t next_ = 0;
};
inline std::unique_ptr<mdns::Socket> quiet_mdns() { return std::make_unique<FakeMdns>(); }

// Collects the log while it lives
class LogCapture {
public:
    LogCapture() {
        log::set_sink([this](log::Level, std::string_view, std::string_view message) {
            std::lock_guard lock(mutex_);
            text_.append(message).append("\n");
        });
    }
    ~LogCapture() { log::set_sink(nullptr); }
    std::string text() const {
        std::lock_guard lock(mutex_);
        return text_;
    }
    bool has(std::string_view part) const { return text().find(part) != std::string::npos; }

private:
    mutable std::mutex mutex_;
    std::string text_;
};

}  // namespace etvr::osc_test
