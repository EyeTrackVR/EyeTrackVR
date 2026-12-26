// Link to the EyeTrackVR Quest app: finds Quests on the LAN and takes the model output of one that tracks (quest_link.py)
#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"

namespace etvr {

class QuestStream;

inline constexpr uint16_t kQuestPort = 28350;  // UDP, on the Quest
inline constexpr int kQuestProtocol = 1;
inline constexpr const char* kQuestSourcePrefix = "hmd://";           // the Quest tracks: hmd://left, hmd://right
inline constexpr const char* kQuestStreamSourcePrefix = "hmdcam://";  // its cameras, tracked here (quest_stream)
inline constexpr const char* kQuestPassAddress = "/etvr/quest/next";
inline constexpr const char* kQuestModeTrack = "pc";       // the Quest tracks and sends eye data
inline constexpr const char* kQuestModeStream = "stream";  // the Quest streams its cameras

bool is_quest_source(const CaptureSource& source);  // any hmd:// address
bool quest_tracks(const Config& config);  // all selected sources are model outputs
std::optional<EyeId> quest_source_side(const CaptureSource& source);  // Left or Right; nullopt for anything else

struct QuestDevice {
    std::string name;
    std::string address;  // IPv4
    std::string mode;     // kQuestMode..., or another the app has
    int stream_port = 0;  // TCP; 0 for none
    bool left = false;    // has a camera for this eye
    bool right = false;
    std::string pc;       // the PC its user confirmed for eye data (kQuestModeTrack)

    std::vector<std::string> sources() const;  // the capture sources it offers right now, left first
    bool operator==(const QuestDevice&) const = default;
};

// The model output of one frame on the Quest
struct QuestPass {
    int32_t seq = 0;                            // counts up; from 0 again when the Quest app restarts
    std::array<float, 12> raw{};                // the NEXT Hybrid output vector, exactly as the model returned it. All finite
    std::optional<std::array<float, 2>> pupil;  // raw pupil head (left, right), nullopt without one
    bool left_valid = false;                    // the eye had a fresh camera frame in this pass
    bool right_valid = false;
    double capture_ts = 0.0;                    // now_s() of the camera frames, as near as the PC can tell
    std::string model;                          // file name of the model the Quest ran
};

// What the capture sources should change to
struct QuestSwitchOffer {
    QuestDevice device;
    CaptureSource left, right;
};

// ---- The packets ----

std::string quest_control_packet(std::string_view kind, std::string_view name);  // kind: "probe" or "sub"
// A Quest's answer to a probe, or nullopt for anything else
std::optional<QuestDevice> parse_quest_reply(std::string_view datagram, const std::string& address);
// An OSC message at kQuestPassAddress, or nullopt for anything else. now: when it arrived
std::optional<QuestPass> parse_quest_pass(std::string_view datagram, double now = now_s());
// What the PC called name, with these sources, should change to now that the device is in its mode. nullopt for no change
std::optional<QuestSwitchOffer> quest_switch_offer(const QuestDevice& device, std::string_view name, const CaptureSource& left,
                                                   const CaptureSource& right);

// Any thread, unless noted
class QuestLink {
public:
    // name: what the Quest shows for this PC, "" for its host name. store must outlive this
    explicit QuestLink(ConfigStore& store, std::string name = "");
    ~QuestLink();  // stop()
    QuestLink(const QuestLink&) = delete;

    // Starts the thread of this link and that of its camera stream. start() and stop() from one thread; no restart after stop()
    void start();
    void stop();  // waits for both, up to about 2 s

    std::vector<QuestDevice> devices() const;  // heard from in the last 6 s
    bool tracking() const;                     // a pass came in the last second
    std::optional<QuestPass> latest_pass() const;
    // The newest pass once its seq is not after_seq (nullopt: any). Blocks up to timeout_s, then nullopt
    std::optional<QuestPass> wait_pass(std::optional<int32_t> after_seq, double timeout_s) const;
    // For the configured sources, by the first Quest that has one
    std::optional<QuestSwitchOffer> switch_offer() const;
    // Probes and returns every Quest's capture sources. Blocks for wait_s
    std::vector<std::string> scan(double wait_s = 1.0);
    QuestStream* stream() const;  // nullptr before start()

    bool wants_passes() const;  // an eye is set to its hmd:// source
    // One datagram from a Quest: a probe reply or a pass. Passes count only when wants_passes. adapter: the address of this PC
    // it came in on. The link's thread calls it; without start(), so may a test
    void handle(std::string_view datagram, const std::string& address, bool wants_passes,
                const std::optional<std::string>& adapter = std::nullopt);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The app's one link. Without it nothing is found and no pass comes
namespace quest_link {

void start(ConfigStore& store);  // does nothing when it runs, which it does until the process ends

// Any thread
std::optional<QuestPass> latest_pass();
std::optional<QuestPass> wait_pass(std::optional<int32_t> after_seq, double timeout_s);  // without a link sleeps for timeout_s
std::optional<QuestSwitchOffer> current_switch_offer();
std::vector<std::string> discover_quest_sources();  // blocks for 1 s; not at all without a link
std::shared_ptr<QuestLink> current();                 // nullptr without a link

}  // namespace quest_link

}  // namespace etvr
