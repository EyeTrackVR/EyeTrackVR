// Receives OSC from VRChat: the in-game recenter and recalibrate, and avatar changes (OSCReceiver in osc/osc.py)
#pragma once
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "core/config.hpp"
#include "osc/mdns.hpp"
#include "osc/osc_client.hpp"
#include "osc/osc_codec.hpp"

namespace etvr {

// Runs on the receive thread. Must return quickly and must not change OSC settings from there (post that elsewhere):
// restarting the receiver waits for this thread. Buttons check single_bool(args)
using OscListener = std::function<void(const OscArgs& args)>;

// OSC address to listeners. Thread-safe; changes apply from the next message on
class OscListeners {
public:
    // id names the group for move(), e.g. the setting that holds its address. Groups may share an address
    void add(std::string id, std::string address, std::vector<OscListener> listeners);
    // False when there is no such group or it is there already
    bool move(std::string_view id, std::string address);
    std::vector<OscListener> find(std::string_view address) const;
    std::vector<std::string> addresses() const;

private:
    struct Group {
        std::string id;
        std::string address;
        std::vector<OscListener> listeners;
    };
    mutable std::mutex mutex_;
    std::vector<Group> groups_;
};

// After an avatar change VRChat sends the new avatar's saved parameters; other messages are ignored for this long
inline constexpr double kAvatarLoadS = 3.0;

// Where the fixed port is bound: a loopback OSC address itself, else "0.0.0.0" (VRChat is on another PC)
std::string receiver_bind_address(std::string_view osc_address);

class OscReceiver {
public:
    // Binds at once: a free loopback port advertised over OSCQuery when that is on and VRChat is on this PC, else
    // gui_osc_receiver_port. Failures are logged, never thrown. listeners must outlive this object
    OscReceiver(const Settings& settings, const OscListeners& listeners,
                mdns::SocketFactory open_responder = mdns::open_responder_socket, MonotonicClock clock = now_s);
    ~OscReceiver();  // stop()

    bool bound() const;
    std::string address() const;  // "" unless bound
    int port() const;             // 0 unless bound
    int oscquery_port() const;    // the HTTP server's; 0 when not advertised

    void start();  // does nothing unless bound
    // Withdraws the advertisement, frees the port and joins. Blocks for up to about 0.6 s, plus a running listener
    void stop();

    // What the receive thread does with a message
    void handle(const std::string& address, const OscArgs& args);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
