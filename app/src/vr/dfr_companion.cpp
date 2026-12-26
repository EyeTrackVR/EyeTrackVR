// The app's end of the connection to the companion process (dfr_monitor.hpp)
#include <atomic>
#include <mutex>
#include <system_error>
#include <thread>

#include <nlohmann/json.hpp>

#include "core/log.hpp"
#include "platform/net.hpp"
#include "vr/dfr.hpp"
#include "vr/dfr_monitor.hpp"

namespace etvr::dfr {
namespace {

const log::Logger logger("dfr");

constexpr double kRetryS = 5.0;    // it just ended (SteamVR starting or quitting): don't spin
constexpr double kConnectS = 10.0;
constexpr double kEndS = 2.0;

class ProcessCompanion final : public Companion {
public:
    ProcessCompanion(OnMessage on_message, process::Spawner spawner) : on_message_(std::move(on_message)), spawner_(std::move(spawner)) {}
    ~ProcessCompanion() override { stop(); }

    void ensure(bool wanted) override {
        if (!wanted) {
            disconnect();
            if (child_ && !child_->wait(kEndS)) child_->kill();
            child_.reset();
            return;
        }
        if (child_ && !child_->poll()) return;
        const double now = now_s();
        if (now < next_start_) return;
        next_start_ = now + kRetryS;
        disconnect();
        child_.reset();
        try {
            net::TcpListener listener;
            process::SpawnOptions options;
            options.args = process::self_command({dfr_monitor::kArgument, std::to_string(listener.port())});
            child_ = spawner_(options);
            ending_ = false;
            reader_ = std::thread([this, listener = std::move(listener)]() mutable { read(std::move(listener)); });
        } catch (const std::system_error& e) {
            logger.warning("DFR: could not start the SteamVR game monitor ({})", e.what());
        }
    }

    void stop() override {
        disconnect();
        child_.reset();
    }

    uint64_t connection() const override {
        std::lock_guard lock(mutex_);
        return socket_ ? connections_ : 0;
    }

    bool send(const Json& message) override {
        const std::shared_ptr<net::TcpSocket> socket = current();
        if (!socket) return false;
        try {
            socket->send_all(message.dump(-1, ' ', false, Json::error_handler_t::replace) + "\n");
            return true;
        } catch (const std::system_error&) {
            return false;  // it is going away; the reader notices
        }
    }

private:
    std::shared_ptr<net::TcpSocket> current() const {
        std::lock_guard lock(mutex_);
        return socket_;
    }

    void disconnect() {
        {
            std::lock_guard lock(mutex_);
            ending_ = true;
            if (socket_) socket_->shutdown();  // the companion ends when it sees this
        }
        if (reader_.joinable()) reader_.join();
    }

    void read(net::TcpListener listener) {
        log::set_thread_name("DfrMonitorReader");
        const std::shared_ptr<net::TcpSocket> socket = accept(std::move(listener));
        if (!socket) return;
        try {
            std::string line;
            while (socket->read_line(line, -1)) {
                Json message = Json::parse(line, nullptr, false);
                if (message.is_object() && !ending_) on_message_(std::move(message));
            }
        } catch (const std::system_error&) {
            // it broke off
        }
        {
            std::lock_guard lock(mutex_);
            socket_.reset();
        }
        if (!ending_) on_message_({{"type", "scene"}, {"pid", 0}});
    }

    // The listener closes with this call: nobody else gets in
    std::shared_ptr<net::TcpSocket> accept(net::TcpListener listener) {
        try {
            for (const double end = now_s() + kConnectS; !ending_ && now_s() < end;) {
                std::optional<net::TcpSocket> accepted = listener.accept(0.1);
                if (!accepted) continue;
                std::lock_guard lock(mutex_);
                if (ending_) return nullptr;
                socket_ = std::make_shared<net::TcpSocket>(std::move(*accepted));
                ++connections_;
                return socket_;
            }
        } catch (const std::system_error& e) {
            logger.warning("DFR: the SteamVR game monitor could not connect ({})", e.what());
        }
        return nullptr;
    }

    const OnMessage on_message_;
    const process::Spawner spawner_;
    std::shared_ptr<process::Child> child_;
    std::thread reader_;
    double next_start_ = 0;
    std::atomic<bool> ending_{false};  // set under mutex_
    mutable std::mutex mutex_;         // the two below
    std::shared_ptr<net::TcpSocket> socket_;
    uint64_t connections_ = 0;
};

}  // namespace

std::unique_ptr<Companion> make_companion(Companion::OnMessage on_message, process::Spawner spawner) {
    return std::make_unique<ProcessCompanion>(std::move(on_message), std::move(spawner));
}

}  // namespace etvr::dfr
