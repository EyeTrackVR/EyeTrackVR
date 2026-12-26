// All OSC in and out: follows the settings and restarts what they change (OSCManager and OSCSender in osc/osc.py)
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/config.hpp"
#include "core/eye.hpp"
#include "osc/babble_input.hpp"
#include "osc/foveation_gaze_sender.hpp"
#include "osc/gaze_shared_memory.hpp"
#include "osc/mdns.hpp"
#include "osc/osc_client.hpp"
#include "osc/osc_message.hpp"
#include "osc/osc_receiver.hpp"
#include "osc/streaming_target.hpp"
#include "osc/vrcft_client.hpp"

namespace etvr {

// What OSC needs from modules above it. Any may be empty
struct OscHooks {
    // Every eye sample taken from the queue, before it is sent (the gaze preview). Sender thread: must not block
    std::function<void(EyeId eye, const EyeInfo& info, bool single_eye)> on_eye_info;
    // Foveated rendering can work on this machine (ovr/foveation_support.supported). Any thread, quick. Empty: yes
    std::function<bool()> foveation_supported;
    // Registers (or removes) the SteamVR driver and the OpenXR layer. Called at start and when gui_foveation_gaze
    // changes, on a thread of the manager, one call at a time and the newest value last. May block
    std::function<void(bool enabled)> sync_integrations;
    // App exit, after the last sync_integrations returned (LayerGuard.close). On the thread calling shutdown()
    std::function<void()> close_integrations;
};

// The outside world; tests replace it
struct OscDeps {
    OscClientFactory open_client = open_osc_client;  // VRChat, VRCFT module and foveation, in that order per sender start
    mdns::SocketFactory open_responder = mdns::open_responder_socket;
    std::function<streaming_target::Target(bool use_mdns, const Event* stop)> resolve_target =
        [](bool use_mdns, const Event* stop) { return streaming_target::resolve(use_mdns, stop); };
    double auto_check_interval_s = 5.0;  // how often the "auto" address is looked up again
    VrcftClientDeps vrcft;
    BabbleTiming babble;
    int foveation_port = kFoveationPort;
    std::string foveation_mutex = kFoveationMutex;
    std::string gaze_memory_name = gaze_shm::kName;
    MonotonicClock clock = now_s;
};

// Threads: sender (takes the queue, sends), receiver, the "auto" address watcher, integrations sync, and those of the
// VRCFT client and Babble input. Every method is thread-safe, but none may be called from an OscListener or a hook
class OscManager {
public:
    // config and queue must outlive this object
    OscManager(ConfigStore& config, OscQueue& queue, OscHooks hooks = {}, OscDeps deps = {});
    ~OscManager();  // shutdown()
    OscManager(const OscManager&) = delete;
    OscManager& operator=(const OscManager&) = delete;

    // Listens on the OSC address held in a setting ("gui_osc_recenter_address") and follows edits to it.
    // Before start(), so that the addresses are advertised to VRChat. Throws std::out_of_range for an unknown setting
    void add_setting_listeners(std::string_view setting, std::vector<OscListener> listeners);

    // Reads the Steam logs for an "auto" address and binds the receive port; does not wait on the network
    void start();
    // For ConfigStore::add_listener. Restarts the sender or receiver when a setting they use really changed, on the
    // calling thread: up to about 1 s then. Before start() it only follows listener addresses, after shutdown() it does
    // nothing
    void update(const Json& changes);
    // Stops everything, about 1 s. Idempotent; start() cannot follow
    void shutdown();

    // Where VRChat OSC goes: the address setting, or the streaming PC for "auto"
    std::string target_address();
    BabbleState babble_state() const;
    // A configured Babble input owns the mouth, even while it waits for packets.
    void output_camera_face(const FaceShapes& shapes, bool active);
    // Port VRChat's messages arrive on; nullopt when receiving is off or no port could be bound
    std::optional<int> receiver_port() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
