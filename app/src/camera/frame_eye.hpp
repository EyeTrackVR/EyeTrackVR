// The Steam Frame's built-in eye cameras: frame://left and frame://right (frame_eye.py)
// The app only reads the shared memory of dsp_service: SteamVR's eye tracker owns it
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"
#include "core/paths.hpp"
#include "core/sync.hpp"

namespace etvr {

inline constexpr const char* kFrameLeftSource = "frame://left";
inline constexpr const char* kFrameRightSource = "frame://right";

bool is_frame_capture_source(const CaptureSource& source);  // any frame:// address
// Left or Right; nullopt for anything else, also for frame:// with an unknown eye
std::optional<EyeId> frame_source_eye(const CaptureSource& source);

// Whether this is a Steam Frame: os::is_steam_frame()

// Set while data collection records on a Steam Frame, whose CPU can't track and record: EyeProcessor drops its frames meanwhile
Event& models_paused_for_recording();

// SteamVR's allowEyeTracking setting; nullopt when the file or the setting isn't there
std::optional<bool> steamvr_eye_tracking_allowed(const paths::fs::path& settings_file);
std::optional<bool> steamvr_eye_tracking_allowed();  // ~/.config/openvr/config/steamvr.vrsettings

// ---- The memory of dsp_service ----

inline constexpr size_t kFrameEyeRegionBytes = 0x1000000;  // each mapping
inline constexpr uint32_t kFrameEyeNotReady = 0xFFFFFFFF;  // an index word before the first frame

// Byte offsets, relative to ctrl_base. _l and _r are the service's names, not the wearer's eyes: see eye_ring
struct FrameEyeLayout {
    uint32_t ctrl_base = 0;
    uint32_t fps = 0x10;
    uint32_t enables = 0x48;
    uint32_t idx_l = 0x80;
    uint32_t locks_l = 0x84;
    uint32_t idx_r = 0x1001C0;
    uint32_t locks_r = 0x1001C4;
    uint32_t ring_l = 0xC0;
    uint32_t ring_r = 0x100200;
    uint32_t slot_stride = 0x40040;
    uint32_t frame_bytes = 0x40000;
    uint32_t slots = 8;
    int width = 512;
    int height = 512;
};
struct FrameEyeRing {
    uint32_t ring = 0;        // offset of its first slot
    uint32_t idx = 0;         // offset of the word with the newest slot's number
    bool upside_down = false;  // the camera is mounted turned by 180 degrees
};
FrameEyeRing eye_ring(const FrameEyeLayout& layout, EyeId wearers_eye);

// Why the words of a mapping do not hold a control block at layout.ctrl_base; "" when they do
std::string validate_layout(std::span<const uint32_t> words, const FrameEyeLayout& layout);
// The camera's picture inside a 512x512 slot (CV_8UC1), whose first row also holds metadata. nullopt for a blank slot
std::optional<cv::Rect> find_image_box(const cv::Mat& slot);

// dsp_service is up but SteamVR's eye tracker has not set up the cameras: not a fault, so it is retried quickly
class EyeCamerasNotReady : public std::runtime_error {
public:
    explicit EyeCamerasNotReady(bool turned_off)
        : std::runtime_error(turned_off ? "eye tracking is turned off in SteamVR settings"
                                        : "waiting for SteamVR to set up the eye cameras"),
          turned_off(turned_off) {}
    bool turned_off;  // in SteamVR's settings
};

// One connection to dsp_service. Used by one thread; the destructor disconnects
class FrameEyeClient {
public:
    virtual ~FrameEyeClient() = default;
    // Once, before the rest. Blocks up to about 2 s. Throws EyeCamerasNotReady, or std::runtime_error for any other failure
    virtual void connect() = 0;
    virtual const FrameEyeLayout& layout() const = 0;
    virtual double read_fps() const = 0;                  // set by SteamVR; 0 when unknown
    virtual uint32_t read_index(EyeId eye) const = 0;     // slot of the newest frame, or kFrameEyeNotReady
    virtual cv::Mat slot(EyeId eye, uint32_t idx) const = 0;  // CV_8UC1 view of live shared memory: copy it, don't keep or change it
    // Drops the service's messages without blocking. Throws std::runtime_error once the service is gone
    virtual void drain() = 0;
};
// Not connected yet. name: the abstract unix socket. connect() always fails on anything but Linux
std::unique_ptr<FrameEyeClient> make_dsp_client(std::string name = "dsp_service",
                                                std::vector<uint32_t> ctrl_base_candidates = {0x234000, 0x124000});

// ---- The reader both capture threads share ----

// Gives both eyes of one exposure the same capture time: they land within 5 ms of each other
class EyePairClock {
public:
    static constexpr double kPairWindowS = 0.005;
    // now: when this eye's new frame was seen. Returns its capture time
    double stamp(EyeId eye, double now);

private:
    std::optional<double> pair_at_;
    bool left_ = false;
    bool right_ = false;
};

// Seconds
struct FrameEyeTiming {
    double active_poll = 0.001;    // while frames are flowing
    double idle_poll = 0.02;       // after idle_after without a frame
    double idle_after = 0.5;
    double waiting_after = 1.0;    // State::waiting
    double wait_log_after = 3.0;
    double retry_min = 5.0;        // doubles with each failure
    double retry_max = 60.0;
    double not_ready_retry = 2.0;  // cameras not set up yet
    double check_interval = 0.5;   // connection and frame rate
};

struct FrameEyePicture {
    cv::Mat gray;  // CV_8UC1, upright, cut to the camera's picture. Shared with other callers: don't change it
    uint64_t seq = 0;  // counts up per eye, from 1
    double capture_ts = 0.0;  // now_s()
};

// Reads the cameras on its own thread while anyone is subscribed, and reconnects by itself. Any thread
class FrameEyeService {
public:
    using ClientFactory = std::function<std::unique_ptr<FrameEyeClient>()>;

    struct State {
        bool streaming = false;         // connected
        bool waiting = false;           // connected, but no frames lately (headset not worn?)
        bool not_ready = false;         // the service is up, SteamVR's eye tracker hasn't started
        bool eye_tracking_off = false;  // ...because it is turned off in SteamVR's settings
        double camera_fps = 0.0;
        std::string last_error;         // "" after a connect
    };

    explicit FrameEyeService(ClientFactory make_client = [] { return make_dsp_client(); }, FrameEyeTiming timing = {});
    ~FrameEyeService();  // stops the thread. No other thread may be in a call
    FrameEyeService(const FrameEyeService&) = delete;
    static FrameEyeService& shared();  // the app's one

    // The first one starts the thread
    void subscribe();
    // The last one stops it and waits for it to end
    void unsubscribe();
    // The newest picture with seq > after_seq (0: any). Blocks up to timeout_s for one, less when the service stops
    std::optional<FrameEyePicture> latest(EyeId eye, uint64_t after_seq, double timeout_s);
    State state() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
