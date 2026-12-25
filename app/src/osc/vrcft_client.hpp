// Sends face and eye tracking straight to VRChat with VRCFT's Unified Expressions parameters (pyvrcft/client.py)
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/sync.hpp"
#include "osc/avatar.hpp"
#include "osc/expressions.hpp"
#include "osc/mdns.hpp"
#include "osc/osc_codec.hpp"
#include "platform/net.hpp"

namespace etvr {

inline constexpr const char* kAvatarChangeAddress = "/avatar/change";
inline constexpr const char* kFullFaceAddress = "/avatar/avatarfullfacetracking";

// How the client finds the avatar; tests replace these. Called on the client's threads. They may block but must return
// soon after stop is set (it is null when called through dispatch() on a client that is not running)
struct VrcftClientDeps {
    std::function<std::optional<net::Endpoint>(const Event* stop)> discover = [](const Event* stop) {
        return mdns::discover_vrchat_oscquery(3.0, stop);
    };
    std::function<std::optional<vrcft::AvatarInfo>(const net::Endpoint&, const Event* stop)> fetch_avatar =
        [](const net::Endpoint& server, const Event* stop) {
            return vrcft::fetch_avatar_oscquery(server.address, server.port, 3.0, stop);
        };
    std::function<std::optional<std::string>(const net::Endpoint&, const Event* stop)> fetch_avatar_id =
        [](const net::Endpoint& server, const Event* stop) {
            return vrcft::fetch_avatar_id_oscquery(server.address, server.port, 1.0, stop);
        };
    std::function<std::optional<vrcft::AvatarInfo>(const std::string& avatar_id)> load_avatar_config =
        [](const std::string& avatar_id) { return vrcft::load_avatar_config(avatar_id); };
    double avatar_poll_s = 3.0;      // how often VRChat is asked for the avatar when nothing tells us
    double discover_retry_s = 10.0;  // pause after VRChat was not found
};

struct VrcftClientOptions {
    std::string send_host = "127.0.0.1";
    int send_port = 9000;
    // On 127.0.0.1, for /avatar/change. 0: none, and VRChat is polled instead. The same when it cannot be bound
    int recv_port = 9001;
    double rate = 100.0;  // most sends per second
    bool use_oscquery = true;
    bool force_relevant = false;  // send every value to its default address, whatever the avatar declares
    double bool_threshold = 0.5;
    bool native_face = true;  // /tracking/face/v1, for avatars that accept it
    bool send_eyes = true;    // eyes and brows
    bool send_face = true;    // the rest of the face
    VrcftClientDeps deps;
};

// Every method is thread-safe and quick unless it says otherwise.
// Threads: send (one bundle set per tick, only what changed), receive, discovery, and one resolving forwarded avatar changes
class VrcftClient {
public:
    explicit VrcftClient(VrcftClientOptions options = {});
    ~VrcftClient();  // stop()
    VrcftClient(const VrcftClient&) = delete;
    VrcftClient& operator=(const VrcftClient&) = delete;

    // Throws std::exception when no send socket can be opened. A receive port that cannot be bound is only logged
    void start();
    // Joins every thread, normally within 0.5 s. Idempotent
    void stop();

    // The newest frame. Computed and sent by the send thread's next tick; older frames not sent yet are dropped
    void update_tracking(const vrcft::UnifiedTrackingData& data);
    void set_send_eyes(bool on);
    void set_send_face(bool on);

    // /avatar/change and /avatar/avatarfullfacetracking when EyeTrackVR's own receiver got them.
    // The first resolves the avatar on another thread, also before start()
    void notify_avatar_change(const std::string& avatar_id);
    void notify_full_face_tracking(bool accepted);

    // Handles one received message on the calling thread: the two above and /vrcft/settings/forceRelevant.
    // /avatar/change blocks while the avatar is looked up (up to a few seconds)
    void dispatch(const std::string& address, const OscArgs& args);
    // What the next tick sends, as OSC bundles. The send thread's work; tests call it on a client not started
    std::vector<std::string> collect_packets();

    // nullopt until one was resolved
    std::optional<vrcft::AvatarInfo> avatar() const;
    // A running client has no receive port of its own that VRChat could send to, and polls
    bool polls_avatar() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
