// Capture: one camera of any kind, read on its own thread into queues, reopened whenever it goes away (camera.py)
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <opencv2/core.hpp>
#include <opencv2/videoio.hpp>

#include "camera/camera_enum.hpp"
#include "camera/frame_eye.hpp"
#include "camera/http_mjpeg.hpp"
#include "camera/http_open.hpp"
#include "camera/psvr2_toolkit.hpp"
#include "camera/quest_link.hpp"
#include "camera/quest_stream.hpp"
#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"
#include "core/sync.hpp"
#include "platform/os.hpp"
#include "platform/serial_port.hpp"

namespace etvr {

enum class CameraState { Connecting, Connected, Disconnected };

struct CameraFrame {
    cv::Mat image;            // CV_8UC3 BGR. The receiver's own: no other queue or thread shares its pixels
    int64_t number = 0;       // counts up from 1 after each change of source; the position in a video file
    double fps = 0.0;         // average over the last 60 frames, 0 at first
    double capture_ts = 0.0;  // now_s()
};
using FrameQueue = BoundedQueue<CameraFrame>;  // the camera uses push_latest: a slow reader loses the oldest frames

// ---- What kind of source an address is ----

// A port name or path, also a /dev link to one. port_key: serial_port_key, or a test's
bool is_serial_capture_source(const CaptureSource& source,
                              const std::function<std::string(std::string_view)>& port_key = serial_port_key);
bool is_http_capture_source(const CaptureSource& source);
bool is_local_file_video_capture_source(const CaptureSource& source);  // by its extension

// OpenCV's FOURCC number as text for logs: "MJPG", or the number when it is no text
std::string fourcc_name(double value);

// Which cameras deliver USB frames right now: a camera that won't open next to a running one may be short of USB bandwidth
class UvcStreams {
public:
    static constexpr double kFreshS = 2.0;  // a camera with no frame for this long does not count

    struct Stream {
        UvcDevice device;
        double since = 0.0;       // when it was opened
        double last_frame = 0.0;  // these three on the clock of CameraDeps::now
        cv::Size size;            // of its last frame, before any scaling
    };

    static UvcStreams& shared();  // the app's one

    // Any thread. owner: the camera object
    void set(const void* owner, Stream stream);
    // For each frame after that
    void update(const void* owner, double last_frame, cv::Size size);
    void remove(const void* owner);
    // Those of other owners with a fresh frame, except of the same device
    std::vector<Stream> others(const void* owner, const UvcDevice& device, double now) const;

private:
    mutable std::mutex mutex_;
    std::map<const void*, Stream> streams_;
};

// Everything the camera reads from. The defaults are the real ones. What the pointers point to must outlive the camera
struct CameraDeps {
    std::function<double()> now = now_s;
    // Every pause between tries. True once cancelled
    std::function<bool(const Event& cancelled, double seconds)> wait = [](const Event& cancelled, double seconds) {
        return cancelled.wait_for(seconds);
    };
    std::function<std::unique_ptr<cv::VideoCapture>()> new_capture = [] { return std::make_unique<cv::VideoCapture>(); };
    // Asked before OpenCV opens an http address while the other eye has another one
    std::function<bool(const std::string& address, const Event& cancelled)> http_answers = http_camera_answers;
    std::function<OpenedMjpeg(const std::string& url, const Event& cancelled)> open_mjpeg =
        [](const std::string& url, const Event& cancelled) { return etvr::open_mjpeg(url, &cancelled); };
    serial::PortLister list_ports = serial::list_ports;
    serial::PortOpener open_port = serial::open_port;
    UvcCameras* uvc = &UvcCameras::shared();
    UvcStreams* uvc_streams = &UvcStreams::shared();
    bool directshow = os::kIsWindows;  // USB cameras open by index through DirectShow
    FrameEyeService* frame_eyes = &FrameEyeService::shared();
    std::function<std::unique_ptr<Psvr2Reader>()> new_psvr2_reader = [] { return std::make_unique<Psvr2Reader>(); };
    std::function<std::optional<QuestPass>(std::optional<int32_t> after_seq, double timeout_s)> wait_quest_pass = quest_link::wait_pass;
    std::function<std::optional<QuestStreamPicture>(EyeId eye, std::optional<int64_t> after_count, double timeout_s)>
        wait_quest_picture = quest_stream::latest;
};

// Reads the capture_source of one eye's settings and follows its changes by itself, on the thread that calls run().
// It can run again after it ended. When both eyes use one source, one Camera runs and the other eye's queue is an extra one
class Camera {
public:
    // eye: Right or Left. store must outlive this. output usually holds 2 frames
    Camera(ConfigStore& store, EyeId eye, std::shared_ptr<FrameQueue> output, CameraDeps deps = {});
    ~Camera();  // closes the camera. run() must have returned
    Camera(const Camera&) = delete;

    // ---- The capture thread ----

    // Blocks until cancelled is set, then closes the camera. Ends within 0.3 s, except inside a driver call, which can take
    // 10 s and more, or while an open network stream is silent, up to 5 s. An open that OpenCV has begun ends by itself later
    void run(const Event& cancelled);
    // One pass of run(): opens the camera or waits for the next try when it is not open, else reads one picture. cancelled must
    // live until close()
    void step(const Event& cancelled);
    void close();

    // ---- Any thread. None of these blocks ----

    CameraState status() const;    // Connecting before the first run; keeps its last value after one
    bool usb_conflict() const;     // this USB camera keeps failing to open while the other one streams
    Psvr2Problem psvr2_problem() const;  // None for other sources
    // True once after the camera was found at a new address and frames arrive. Its capture_source is then changed already, but
    // not saved, and no listener was told: the caller shows and saves it
    bool take_uvc_rebind();

    // Queues that also get each frame, as a copy of their own. Adding one twice or removing an unknown one does nothing
    void add_extra_output(std::shared_ptr<FrameQueue> queue);
    void remove_extra_output(const std::shared_ptr<FrameQueue>& queue);
    std::vector<std::shared_ptr<FrameQueue>> extra_outputs() const;
    void set_extra_outputs(std::vector<std::shared_ptr<FrameQueue>> queues);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
