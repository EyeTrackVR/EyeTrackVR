// The "auto" OSC address: on a Steam Frame, the PC being streamed from (osc/streaming_target.py)
#pragma once
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/config.hpp"
#include "core/paths.hpp"
#include "core/sync.hpp"
#include "osc/mdns.hpp"
#include "platform/net.hpp"

namespace etvr::streaming_target {

inline constexpr const char* kAuto = "auto";
bool is_auto(std::string_view address);  // trimmed, any case

// App start, once: on a Steam Frame (os::is_steam_frame) an address still on this PC becomes "auto". Stores and saves
// gui_osc_auto_on_frame, so an address typed later stays
void use_auto_on_frame(ConfigStore& store, bool on_steam_frame);

// The PC of the newest Steam Link VR session in vrlink.txt, while that session is live
std::optional<std::string> vrlink_peer(std::string_view log);
// The PC that broadcast most recently in remote_connections.txt
std::optional<std::string> remote_play_peer(std::string_view log);

paths::fs::path steam_logs_dir();
// The other machine VRChat's mDNS answer came from. Blocks for up to timeout_s; setting stop (may be null) ends it within
// 0.1 s. own gives this PC's addresses: it may block on DNS, so it is asked only once VRChat has answered
std::optional<std::string> mdns_vrchat_host(double timeout_s = 1.5, const Event* stop = nullptr,
                                            const mdns::SocketFactory& open = mdns::open_lookup_socket,
                                            const std::function<std::vector<std::string>()>& own = net::local_addresses);

struct Target {
    std::string address;
    std::string source;  // for the log
};
// Steam Link VR, then remote play, then (with use_mdns, which blocks) VRChat's mDNS answer, else 127.0.0.1
Target resolve(bool use_mdns, const Event* stop = nullptr, const paths::fs::path& logs_dir = steam_logs_dir(),
               const mdns::SocketFactory& open = mdns::open_lookup_socket);

}  // namespace etvr::streaming_target
