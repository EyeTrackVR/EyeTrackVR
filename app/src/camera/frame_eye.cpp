#include "camera/frame_eye.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>

#include "camera/source_address.hpp"
#include "core/log.hpp"

namespace etvr {
namespace {

const log::Logger logger("frame_eye");

constexpr const char* kPrefix = "frame://";
constexpr int kMinImageSide = 128;    // a smaller nonzero box is not the camera's picture
constexpr int kMaxLayoutFaults = 3;   // index reads out of range in a row before reconnecting
constexpr std::array<EyeId, 2> kEyes = {EyeId::Left, EyeId::Right};

size_t slot_of(EyeId eye) { return eye == EyeId::Left ? 0 : 1; }
const char* name_of(EyeId eye) { return eye == EyeId::Left ? "left" : "right"; }

}  // namespace

bool is_frame_capture_source(const CaptureSource& source) { return source_address::after_scheme(source, kPrefix).has_value(); }
std::optional<EyeId> frame_source_eye(const CaptureSource& source) { return source_address::side(source, kPrefix); }

Event& models_paused_for_recording() {
    static auto* paused = new Event;  // never destroyed: tracking threads may still ask during exit
    return *paused;
}

std::optional<bool> steamvr_eye_tracking_allowed(const paths::fs::path& settings_file) {
    try {
        const Json settings = Json::parse(paths::read_file(settings_file));
        const Json& value = settings.at("steamvr").at("allowEyeTracking");
        return value.is_boolean() ? std::optional(value.get<bool>()) : std::nullopt;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<bool> steamvr_eye_tracking_allowed() {
    return steamvr_eye_tracking_allowed(paths::home_dir() / ".config" / "openvr" / "config" / "steamvr.vrsettings");
}

// ---- The memory of dsp_service

FrameEyeRing eye_ring(const FrameEyeLayout& layout, EyeId wearers_eye) {
    if (wearers_eye == EyeId::Left) return {layout.ring_r, layout.idx_r, true};
    return {layout.ring_l, layout.idx_l, false};
}

std::string validate_layout(std::span<const uint32_t> words, const FrameEyeLayout& layout) {
    const uint64_t base = layout.ctrl_base;
    if (base + std::max(layout.locks_l, layout.locks_r) + 4ull * layout.slots > words.size_bytes()) return "control words beyond mapping";
    const uint64_t ring_end =
        base + std::max(layout.ring_l, layout.ring_r) + (layout.slots - 1ull) * layout.slot_stride + layout.frame_bytes;
    if (ring_end > kFrameEyeRegionBytes) return "frame ring beyond mapping";

    const auto word = [&](uint32_t offset) { return words[(base + offset) / 4]; };
    for (const uint32_t offset : {layout.idx_l, layout.idx_r}) {
        const uint32_t value = word(offset);
        if (value >= layout.slots && value != kFrameEyeNotReady) return fmt::format("index word +0x{:x} is 0x{:x}", offset, value);
    }
    for (const uint32_t locks : {layout.locks_l, layout.locks_r}) {
        for (uint32_t i = 0; i < layout.slots; ++i) {
            const uint32_t value = word(locks + 4 * i);
            if (value > 0xFF) return fmt::format("lock word +0x{:x} is 0x{:x}", locks + 4 * i, value);
        }
    }
    for (uint32_t i = 0; i < 2; ++i) {
        const uint32_t value = word(layout.enables + 4 * i);
        if (value > 1) return fmt::format("enable word +0x{:x} is 0x{:x}", layout.enables + 4 * i, value);
    }
    const uint32_t fps_word = word(layout.fps);
    const float fps = std::bit_cast<float>(fps_word);
    if (!(fps > 0.0f && fps <= 240.0f)) return fmt::format("fps word is 0x{:x}", fps_word);
    return "";
}

std::optional<cv::Rect> find_image_box(const cv::Mat& slot) {
    std::vector<uint8_t> columns(static_cast<size_t>(slot.cols));
    int top = -1, bottom = -1;
    for (int y = 1; y < slot.rows; ++y) {
        const uint8_t* row = slot.ptr<uint8_t>(y);
        uint8_t any = 0;
        for (int x = 0; x < slot.cols; ++x) {
            columns[static_cast<size_t>(x)] |= row[x];
            any |= row[x];
        }
        if (!any) continue;
        if (top < 0) top = y;
        bottom = y + 1;
    }
    if (top < 0) return std::nullopt;
    if (top == 1) top = 0;  // the picture reaches the top row
    const auto used = [](uint8_t value) { return value != 0; };
    const auto left = static_cast<int>(std::find_if(columns.begin(), columns.end(), used) - columns.begin());
    const auto right = static_cast<int>(columns.rend() - std::find_if(columns.rbegin(), columns.rend(), used));
    const cv::Rect box(left, top, right - left, bottom - top);
    if (box.width < kMinImageSide || box.height < kMinImageSide) return std::nullopt;
    return box;
}

#ifndef __linux__
namespace {

class NoDspClient final : public FrameEyeClient {
public:
    void connect() override { throw std::runtime_error("only a Steam Frame has these cameras"); }
    const FrameEyeLayout& layout() const override { return layout_; }
    double read_fps() const override { return 0.0; }
    uint32_t read_index(EyeId) const override { return kFrameEyeNotReady; }
    cv::Mat slot(EyeId, uint32_t) const override { return {}; }
    void drain() override {}

private:
    FrameEyeLayout layout_;
};

}  // namespace

std::unique_ptr<FrameEyeClient> make_dsp_client(std::string, std::vector<uint32_t>) { return std::make_unique<NoDspClient>(); }
#endif

// ---- The reader both capture threads share

double EyePairClock::stamp(EyeId eye, double now) {
    bool& seen = eye == EyeId::Left ? left_ : right_;
    if (pair_at_ && now - *pair_at_ <= kPairWindowS && !seen) {
        seen = true;
        return *pair_at_;
    }
    left_ = right_ = false;
    seen = true;
    pair_at_ = now;
    return now;
}

struct FrameEyeService::Impl {
    const ClientFactory make_client;
    const FrameEyeTiming timing;

    std::mutex lifecycle;  // subscribers and thread
    int subscribers = 0;
    std::thread thread;
    Event stopping;

    mutable std::mutex mutex;  // the rest
    std::condition_variable changed;
    State state;
    bool stopped = false;  // stopping, for latest()
    std::array<std::optional<FrameEyePicture>, 2> newest;
    std::array<uint64_t, 2> seq{};

    // The reader thread only
    std::array<std::optional<cv::Rect>, 2> boxes;
    EyePairClock pair_clock;

    Impl(ClientFactory factory, FrameEyeTiming times) : make_client(std::move(factory)), timing(times) {}

    template <class F>
    void set_state(F&& change) {
        std::lock_guard lock(mutex);
        change(state);
    }

    void set_stopped(bool stop) {
        {
            std::lock_guard lock(mutex);
            stopped = stop;
        }
        if (stop) {
            stopping.set();
            changed.notify_all();
        } else {
            stopping.clear();
        }
    }

    void end_thread() {
        if (!thread.joinable()) return;
        set_stopped(true);
        thread.join();
    }

    void run() {
        double delay = timing.retry_min;
        while (!stopping.is_set()) {
            double retry = timing.retry_min;
            try {
                const auto client = make_client();
                client->connect();
                boxes = {};  // the picture's place can differ after a firmware update
                set_state([](State& s) {
                    s.last_error.clear();
                    s.not_ready = s.eye_tracking_off = false;
                    s.streaming = true;
                });
                delay = timing.retry_min;
                logger.info("Steam Frame eye cameras connected");
                stream(*client);
            } catch (const EyeCamerasNotReady& e) {
                // Not a fault: retry steadily so frames start soon after eye tracking comes on
                retry = timing.not_ready_retry;
                if (new_error(e.what(), true, e.turned_off)) logger.warning("Steam Frame eye cameras not ready: {}", e.what());
            } catch (const std::exception& e) {
                retry = delay;
                if (new_error(e.what(), false, false))
                    logger.warning("Steam Frame eye cameras unavailable: {}; retrying in {:.0f}s", e.what(), retry);
                delay = std::min(delay * 2.0, timing.retry_max);
            }
            set_state([](State& s) { s.streaming = s.waiting = false; });
            stopping.wait_for(retry);
        }
        std::lock_guard lock(mutex);
        newest = {};
    }

    // False when this error was the last one too
    bool new_error(const char* text, bool not_ready, bool turned_off) {
        std::lock_guard lock(mutex);
        state.not_ready = not_ready;
        state.eye_tracking_off = turned_off;
        if (state.last_error == text) return false;
        state.last_error = text;
        return true;
    }

    void stream(FrameEyeClient& client) {
        const uint32_t slots = client.layout().slots;
        // Slots already in the ring are old frames: start from the next new index
        std::array<uint32_t, 2> last{};
        for (const EyeId eye : kEyes) last[slot_of(eye)] = client.read_index(eye);
        double last_frame = now_s();
        double next_check = 0.0;
        double camera_fps = state_fps();
        int faults = 0;
        bool waiting = false;
        bool wait_logged = false;
        const auto set_waiting = [&](bool now_waiting) {
            if (now_waiting == waiting) return;
            waiting = now_waiting;
            set_state([&](State& s) { s.waiting = now_waiting; });
        };
        while (!stopping.is_set()) {
            const double now = now_s();
            if (now >= next_check) {
                // SteamVR sets the camera rate when the headset is put on and when a VR app starts or stops
                const double fps = client.read_fps();
                if (fps != camera_fps) {
                    if (fps > 0) logger.info("Steam Frame eye camera rate {:.0f} fps (set by SteamVR)", fps);
                    camera_fps = fps;
                    set_state([&](State& s) { s.camera_fps = fps; });
                }
                client.drain();  // throws once dsp_service is gone
                next_check = now + timing.check_interval;
            }
            bool got = false;
            for (const EyeId eye : kEyes) {
                const uint32_t index = client.read_index(eye);
                if (index == kFrameEyeNotReady || index == last[slot_of(eye)]) continue;
                if (index >= slots) {
                    if (++faults >= kMaxLayoutFaults)
                        throw std::runtime_error(fmt::format("dsp_service index out of range (0x{:x}); layout changed?", index));
                    continue;
                }
                faults = 0;
                last[slot_of(eye)] = index;
                publish(eye, client.slot(eye, index), client.layout());
                got = true;
            }
            if (got) {
                last_frame = now;
                if (wait_logged) logger.info("Steam Frame eye frames resumed");
                wait_logged = false;
                set_waiting(false);
                continue;
            }
            const double gap = now - last_frame;
            set_waiting(gap > timing.waiting_after);
            if (gap > timing.wait_log_after && !wait_logged) {
                logger.info("No Steam Frame eye frames for {:.0f}s (headset not worn?); waiting", gap);
                wait_logged = true;
            }
            stopping.wait_for(gap < timing.idle_after ? timing.active_poll : timing.idle_poll);
        }
    }

    double state_fps() const {
        std::lock_guard lock(mutex);
        return state.camera_fps;
    }

    void publish(EyeId eye, cv::Mat slot, const FrameEyeLayout& layout) {
        auto& box = boxes[slot_of(eye)];
        if (!box) {
            slot = slot.clone();  // the service must not write to it between the search and the cut
            box = find_image_box(slot);
            if (!box) return;  // a blank frame: look again on the next one
            logger.info("Steam Frame {} eye image at x={} y={}, {}x{}", name_of(eye), box->x, box->y, box->width, box->height);
        }
        FrameEyePicture picture;
        if (eye_ring(layout, eye).upside_down) {
            cv::rotate(slot(*box), picture.gray, cv::ROTATE_180);
        } else {
            slot(*box).copyTo(picture.gray);
        }
        picture.capture_ts = pair_clock.stamp(eye, now_s());
        {
            std::lock_guard lock(mutex);
            picture.seq = ++seq[slot_of(eye)];
            newest[slot_of(eye)] = std::move(picture);
        }
        changed.notify_all();
    }
};

FrameEyeService::FrameEyeService(ClientFactory make_client, FrameEyeTiming timing)
    : impl_(std::make_unique<Impl>(std::move(make_client), timing)) {}
FrameEyeService::~FrameEyeService() { impl_->end_thread(); }

FrameEyeService& FrameEyeService::shared() {
    static auto* service = new FrameEyeService;  // never destroyed: capture threads may still use it during exit
    return *service;
}

void FrameEyeService::subscribe() {
    std::lock_guard lock(impl_->lifecycle);
    ++impl_->subscribers;
    if (impl_->thread.joinable()) return;
    impl_->set_stopped(false);
    impl_->thread = std::thread([impl = impl_.get()] {
        log::set_thread_name("frame-eye");
        impl->run();
    });
}

void FrameEyeService::unsubscribe() {
    std::lock_guard lock(impl_->lifecycle);
    impl_->subscribers = std::max(0, impl_->subscribers - 1);
    if (impl_->subscribers == 0) impl_->end_thread();
}

std::optional<FrameEyePicture> FrameEyeService::latest(EyeId eye, uint64_t after_seq, double timeout_s) {
    if (eye != EyeId::Left && eye != EyeId::Right) return std::nullopt;
    const auto& picture = impl_->newest[slot_of(eye)];
    const auto is_new = [&] { return picture && picture->seq > after_seq; };
    std::unique_lock lock(impl_->mutex);
    impl_->changed.wait_for(lock, std::chrono::duration<double>(std::max(0.0, timeout_s)), [&] { return is_new() || impl_->stopped; });
    return is_new() ? picture : std::nullopt;
}

FrameEyeService::State FrameEyeService::state() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->state;
}

}  // namespace etvr
