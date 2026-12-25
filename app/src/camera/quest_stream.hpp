// The Quest app's camera stream ("PC VR, PC tracks"): hmdcam://left and hmdcam://right (quest_stream.py)
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "camera/quest_link.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"

namespace etvr {

bool is_quest_stream_source(const CaptureSource& source);  // any hmdcam:// address
std::optional<EyeId> quest_stream_side(const CaptureSource& source);  // Left or Right; nullopt for anything else

struct QuestStreamPicture {
    std::string jpeg;
    int64_t count = 0;        // of the pictures of both eyes together
    double capture_ts = 0.0;  // now_s() when it was taken, never later than its arrival. Both eyes keep their real spacing
};

// ---- The protocol: TCP, big-endian. The PC sends a hello, then an ack for each frame ----

inline constexpr size_t kQuestFrameHeaderBytes = 28;
inline constexpr uint8_t kQuestFrameType = 1;
inline constexpr uint8_t kQuestCodecJpeg = 1;
inline constexpr uint32_t kQuestMaxFrameBytes = 4 * 1024 * 1024;

struct QuestFrameHeader {
    uint8_t type = 0;   // kQuestFrameType
    uint8_t side = 0;   // 0 left, 1 right
    uint8_t codec = 0;  // kQuestCodecJpeg
    uint8_t flags = 0;
    uint32_t seq = 0;
    uint64_t captured_us = 0;  // on the Quest's clock
    uint64_t sent_us = 0;
    uint32_t length = 0;  // of the payload that follows
};
QuestFrameHeader parse_quest_frame_header(std::string_view raw);  // of kQuestFrameHeaderBytes
std::string quest_stream_hello(bool left, bool right);            // the eyes wanted
std::string quest_stream_ack(uint32_t seq);

// Quest time to now_s(): follows the quickest frame, whatever delay the network adds to the others
class QuestClockOffset {
public:
    // Returns the seconds to add to a time of the Quest
    double update(double sent_s, double arrived_s);

private:
    std::optional<double> offset_;
    double at_ = 0.0;
};

// One connection for both eyes, on its own thread. It is open while an eye is set to its hmdcam:// source and a Quest streams
class QuestStream {
public:
    // devices: QuestLink::devices, called on the stream's thread. store must outlive this
    QuestStream(ConfigStore& store, std::function<std::vector<QuestDevice>()> devices);
    ~QuestStream();  // stop()
    QuestStream(const QuestStream&) = delete;

    // From one thread; no restart after stop()
    void start();
    void stop();  // waits for the thread, up to about 2 s when it is connecting

    // Any thread. The eye's newest picture once its count is not after_count (nullopt: any). Blocks up to timeout_s, then nullopt
    std::optional<QuestStreamPicture> latest(EyeId eye, std::optional<int64_t> after_count, double timeout_s) const;
    bool connected() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

namespace quest_stream {

// From the app's one link. Without it sleeps for timeout_s
std::optional<QuestStreamPicture> latest(EyeId eye, std::optional<int64_t> after_count, double timeout_s);

}  // namespace quest_stream

}  // namespace etvr
