#include "camera/camera.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <exception>
#include <stdexcept>
#include <utility>

#include <opencv2/imgproc.hpp>

#include "camera/http_open.hpp"
#include "camera/jpeg.hpp"
#include "camera/source_address.hpp"
#include "core/ascii.hpp"
#include "core/log.hpp"

namespace etvr {

namespace {

const log::Logger logger("camera");

constexpr double kWaitS = 0.1;           // between tries
constexpr double kPictureWaitS = 0.25;   // for a picture from a shared reader
constexpr double kLogEveryS = 5.0;       // for what would repeat on every try or frame
constexpr double kUvcNotFoundWaitS = 3.0;
constexpr double kOpenPollS = 0.02;  // how often a waiting open looks whether it is still wanted
constexpr double kNetworkRetryMinS = 0.5, kNetworkRetryMaxS = 5.0;
// Failed HTTP opens in a row before open_mjpeg tries the address, and how often after
constexpr int kHttpFallbackAfter = 2, kHttpFallbackEvery = 6;
// A USB camera "won't open next to the other one" only after this many failed opens in a row over this long
constexpr int kUsbConflictFailures = 3;
constexpr double kUsbConflictS = 10.0;
constexpr double kFileFrameIntervalS = 1.0 / 120.0;  // video files must not run faster than a camera
constexpr int kMaxWidth = 680;                       // wider pictures are scaled down
constexpr int kQuestBlankSize = 192;

constexpr double kSerialReadTimeoutS = 0.25;
constexpr int kSerialDriverBytes = 32768;
constexpr size_t kSerialStaleBytes = 16384;        // this many waiting: the pictures are old
constexpr size_t kSerialMaxBuffer = 256 * 1024;    // about 6 pictures. With no whole one in it the stream is out of step
constexpr double kSerialFrameTimeoutS = 2.0;

const int kMjpg = cv::VideoWriter::fourcc('M', 'J', 'P', 'G');

bool is_serial_path(std::string_view address) {
    for (const std::string_view prefix : {"COM", "/dev/cu", "/dev/tty", "/dev/serial/"})  // Windows, macOS, Linux
        if (address.starts_with(prefix)) return true;
    return false;
}

// Pictures handed to the queues, used again once every receiver has dropped them
class FramePool {
public:
    // Not in use by anyone else. Valid until the next call
    cv::Mat& take() {
        for (cv::Mat& frame : frames_)
            if (!frame.u || CV_XADD(&frame.u->refcount, 0) == 1) return frame;
        // All are held: leave one to its receivers
        next_ = (next_ + 1) % frames_.size();
        frames_[next_].release();
        return frames_[next_];
    }
    void clear() {
        for (cv::Mat& frame : frames_) frame.release();
    }

private:
    std::array<cv::Mat, 8> frames_;
    size_t next_ = 0;
};

// Mean of the rate between frames, over the last 60
class FrameRate {
public:
    void add(double now) {
        if (last_ > 0.0 && now > last_) {
            rates_[count_++ % rates_.size()] = 1.0 / (now - last_);
            const size_t used = std::min(count_, rates_.size());
            double sum = 0.0;
            for (size_t i = 0; i < used; ++i) sum += rates_[i];
            fps_ = sum / static_cast<double>(used);
        }
        last_ = now;
    }
    void forget_last() { last_ = 0.0; }
    double fps() const { return fps_; }
    double last() const { return last_; }

private:
    std::array<double, 60> rates_{};
    size_t count_ = 0;
    double fps_ = 0.0;
    double last_ = 0.0;  // 0: no frame yet
};

enum class SourceKind { Psvr2, Quest, QuestStream, Frame, Serial, Capture };

SourceKind kind_of(const CaptureSource& source) {
    if (is_psvr2_source(source)) return SourceKind::Psvr2;
    if (is_quest_source(source)) return SourceKind::Quest;
    if (is_quest_stream_source(source)) return SourceKind::QuestStream;
    if (is_frame_capture_source(source)) return SourceKind::Frame;
    if (is_serial_capture_source(source)) return SourceKind::Serial;
    return SourceKind::Capture;
}

}  // namespace

bool is_serial_capture_source(const CaptureSource& source, const std::function<std::string(std::string_view)>& port_key) {
    const auto* address = std::get_if<std::string>(&source);
    if (!address) return false;
    return is_serial_path(*address) || (address->starts_with("/dev/") && is_serial_path(port_key(*address)));
}

bool is_http_capture_source(const CaptureSource& source) {
    return source_address::after_scheme(source, "http://") || source_address::after_scheme(source, "https://");
}

bool is_local_file_video_capture_source(const CaptureSource& source) {
    const auto* address = std::get_if<std::string>(&source);
    if (!address) return false;
    const std::string_view path = ascii::trimmed(*address);
    for (const std::string_view extension :
         {".mp4", ".avi", ".mkv", ".mov", ".webm", ".m4v", ".wmv", ".flv", ".mpeg", ".mpg", ".m2v", ".3gp"}) {
        if (path.size() >= extension.size() && ascii::equals(path.substr(path.size() - extension.size()), extension)) return true;
    }
    return false;
}

std::string fourcc_name(double value) {
    if (!(std::abs(value) < 9e18)) return fmt::format("{}", value);
    const auto code = static_cast<int64_t>(value);
    std::string name;
    for (int shift = 0; shift < 32; shift += 8) name += static_cast<char>((code >> shift) & 0xFF);
    const bool text = std::all_of(name.begin(), name.end(), [](char c) { return c >= 32 && c < 127; });
    return text ? name : std::to_string(code);
}

// ---- UvcStreams

UvcStreams& UvcStreams::shared() {
    static UvcStreams streams;
    return streams;
}

void UvcStreams::set(const void* owner, Stream stream) {
    std::lock_guard lock(mutex_);
    streams_[owner] = std::move(stream);
}

void UvcStreams::update(const void* owner, double last_frame, cv::Size size) {
    std::lock_guard lock(mutex_);
    const auto found = streams_.find(owner);
    if (found == streams_.end()) return;
    found->second.last_frame = last_frame;
    found->second.size = size;
}

void UvcStreams::remove(const void* owner) {
    std::lock_guard lock(mutex_);
    streams_.erase(owner);
}

std::vector<UvcStreams::Stream> UvcStreams::others(const void* owner, const UvcDevice& device, double now) const {
    std::vector<Stream> found;
    std::lock_guard lock(mutex_);
    for (const auto& [key, stream] : streams_)
        if (key != owner && stream.device != device && now - stream.last_frame < kFreshS) found.push_back(stream);
    return found;
}

// ---- Camera

struct Camera::Impl {
    using Outputs = std::vector<std::shared_ptr<FrameQueue>>;

    ConfigStore& store;
    const std::optional<EyeId> eye;
    const std::shared_ptr<FrameQueue> output;
    const CameraDeps deps;

    // ---- Read by any thread
    std::atomic<CameraState> status{CameraState::Connecting};
    std::atomic<bool> usb_conflict{false};
    std::atomic<bool> uvc_rebound{false};
    std::atomic<Psvr2Problem> psvr2_problem{Psvr2Problem::None};
    mutable std::mutex extra_mutex;
    std::shared_ptr<const Outputs> extra = std::make_shared<Outputs>();  // replaced, never changed

    // ---- The rest belongs to the capture thread
    CaptureSource current;
    std::optional<SourceKind> kind;  // of current; nullopt: look again
    bool is_http = false;
    bool is_file = false;
    int64_t frame_number = 0;
    FrameRate rate;
    FramePool pool;
    cv::Mat scratch;  // a picture before scaling or conversion
    bool scaling = false;
    double retry_log_at = 0.0;
    double backpressure_log_at = 0.0;
    int backpressure_frames = 0;

    // OpenCV sources
    std::unique_ptr<HttpOpening> http_opening;  // keeps the stream's cancellation event alive
    std::unique_ptr<cv::VideoCapture> capture;
    bool tried_before = false;
    double file_frame_at = 0.0;
    double network_retry_at = 0.0;
    double network_retry_delay = 0.0;
    int http_failures = 0;          // attempts in a row that gave no picture
    bool http_asked = false;        // before the last open
    bool http_direct = false;       // give OpenCV the next connection
    bool http_awaiting_first = false;

    // USB cameras
    double uvc_search_at = 0.0;  // no search before this
    bool uvc_claimed = false;
    bool uvc_rebinding = false;  // found at a new address, no frame from there yet
    std::optional<double> uvc_attempt_started;
    UvcDevice uvc_device;
    int uvc_failures = 0;
    double uvc_failing_since = 0.0;
    cv::Size uvc_size;  // of the last frame, before scaling
    bool uvc_try_mjpg = false;
    bool uvc_streaming = false;  // listed in deps.uvc_streams

    // Serial trackers
    std::unique_ptr<serial::Port> port;
    std::string buffer;
    double serial_log_at = 0.0;

    // Shared readers
    std::unique_ptr<Psvr2Reader> psvr2;
    std::optional<EyeId> frame_eye;  // subscribed to deps.frame_eyes for this one
    uint64_t frame_eye_seq = 0;
    std::optional<int32_t> quest_seq;
    std::optional<int64_t> quest_count;

    Impl(ConfigStore& store, std::optional<EyeId> eye, std::shared_ptr<FrameQueue> output, CameraDeps deps)
        : store(store), eye(eye), output(std::move(output)), deps(std::move(deps)), current(configured()) {}

    CaptureSource configured() const { return store.get()->camera(eye).capture_source; }
    bool source_changed() const { return store.get()->camera(eye).capture_source != current; }

    // ---- The loop

    void step(const Event& cancelled) {
        const ConfigPtr config = store.get();
        const CaptureSource& source = config->camera(eye).capture_source;
        if (!has_source(source)) {
            close();
            current = {};
            kind.reset();
            status = CameraState::Disconnected;
            deps.wait(cancelled, kWaitS);
            return;
        }
        if (source != current) begin(source);
        // A /dev link may lead to a serial port only once the device is plugged in
        if (!kind || status == CameraState::Disconnected) {
            const SourceKind now_kind = kind_of(source);
            if (kind && *kind != now_kind) close();
            kind = now_kind;
            is_http = is_http_capture_source(source);
            is_file = is_local_file_video_capture_source(source);
        }
        switch (*kind) {
            case SourceKind::Psvr2: return step_psvr2(cancelled);
            case SourceKind::Quest: return step_quest();
            case SourceKind::QuestStream: return step_quest_stream(cancelled);
            case SourceKind::Frame: return step_frame_eye(cancelled);
            case SourceKind::Serial: return step_serial(cancelled);
            case SourceKind::Capture: return step_capture(cancelled);
        }
    }

    void begin(const CaptureSource& source) {
        close();
        current = source;
        kind.reset();
        status = CameraState::Connecting;
        frame_number = 0;
        rate = {};
        uvc_size = {};
        uvc_rebinding = false;
        http_failures = 0;
        http_direct = false;
        retry_log_at = 0.0;
        network_retry_at = network_retry_delay = 0.0;
        quest_seq.reset();
        quest_count.reset();
    }

    void close() {
        release_capture();
        close_serial();
        close_frame_eye();
        psvr2.reset();
        psvr2_problem = Psvr2Problem::None;
        reset_usb_conflict();
        pool.clear();
        scratch.release();
    }

    // ---- Frames

    // image may come from the pool
    void deliver(cv::Mat image, int64_t number, double capture_ts) {
        if (uvc_rebinding) {
            uvc_rebinding = false;
            uvc_rebound = true;
        }
        note_backpressure();
        std::shared_ptr<const Outputs> extras;
        {
            std::lock_guard lock(extra_mutex);
            extras = extra;
        }
        // Before the tracker gets the picture: it draws on it
        for (const auto& queue : *extras) {
            cv::Mat& copy = pool.take();
            image.copyTo(copy);
            queue->push_latest({copy, number, rate.fps(), capture_ts});
        }
        output->push_latest({std::move(image), number, rate.fps(), capture_ts});
    }

    void deliver_gray(const cv::Mat& gray, double capture_ts) {
        cv::Mat& image = pool.take();
        cv::cvtColor(gray, image, cv::COLOR_GRAY2BGR);
        deliver_next(image, capture_ts);
    }

    void deliver_next(const cv::Mat& image, double capture_ts) {
        status = CameraState::Connected;
        rate.add(deps.now());
        deliver(image, ++frame_number, capture_ts);
    }

    // This holds on every frame while the tracker waits for a crop
    void note_backpressure() {
        const size_t waiting = output->size();
        if (waiting <= 1) return;
        ++backpressure_frames;
        const double now = deps.now();
        if (now < backpressure_log_at) return;
        logger.warning("Capture queue backpressure of {} ({} frames since last report). Check for crash or timing issues in algorithm.",
                       waiting, backpressure_frames);
        backpressure_log_at = now + kLogEveryS;
        backpressure_frames = 0;
    }

    // ---- PSVR2, Quest, Steam Frame

    void step_psvr2(const Event& cancelled) {
        if (!psvr2) {
            status = CameraState::Connecting;
            psvr2 = deps.new_psvr2_reader();
        }
        // One picture with both eyes; Bigscreen mode gives each eye its half
        const auto picture = psvr2->read(kPictureWaitS, cancelled);
        psvr2_problem = psvr2->problem();
        if (picture) return deliver_gray(picture->gray, picture->capture_ts);
        if (psvr2_problem != Psvr2Problem::None) {
            status = CameraState::Disconnected;
            rate.forget_last();
        }
    }

    // The Quest runs the model: a blank frame per pass only wakes the tracker, which takes the pass itself
    void step_quest() {
        const auto pass = deps.wait_quest_pass(quest_seq, kPictureWaitS);
        if (!pass) {
            status = CameraState::Connecting;
            return;
        }
        quest_seq = pass->seq;
        cv::Mat& blank = pool.take();
        blank.create(kQuestBlankSize, kQuestBlankSize, CV_8UC3);
        blank.setTo(cv::Scalar::all(0));
        deliver_next(blank, pass->capture_ts);
    }

    void step_quest_stream(const Event& cancelled) {
        const auto side = quest_stream_side(current);
        if (!side) {
            status = CameraState::Connecting;
            deps.wait(cancelled, kPictureWaitS);
            return;
        }
        const auto picture = deps.wait_quest_picture(*side, quest_count, kPictureWaitS);
        if (!picture) {
            status = CameraState::Connecting;
            return;
        }
        quest_count = picture->count;
        const cv::Mat gray = decode_jpeg(picture->jpeg, cv::IMREAD_GRAYSCALE, scratch);
        if (!gray.empty()) deliver_gray(gray, picture->capture_ts);
    }

    void step_frame_eye(const Event& cancelled) {
        if (!frame_eye) {
            frame_eye = frame_source_eye(current);
            if (!frame_eye) {
                if (status != CameraState::Disconnected)
                    logger.warning("Unknown Steam Frame eye camera source '{}' (use frame://left or frame://right)", source_text(current));
                status = CameraState::Disconnected;
                deps.wait(cancelled, kWaitS);
                return;
            }
            deps.frame_eyes->subscribe();
            frame_eye_seq = 0;
            status = CameraState::Connecting;
        }
        const auto picture = deps.frame_eyes->latest(*frame_eye, frame_eye_seq, kPictureWaitS);
        if (picture) {
            frame_eye_seq = picture->seq;
            return deliver_gray(picture->gray, picture->capture_ts);
        }
        // Connected but quiet is normal while the headset is off the face
        const FrameEyeService::State state = deps.frame_eyes->state();
        if (!state.streaming)
            status = CameraState::Disconnected;
        else if (state.waiting)
            status = CameraState::Connecting;
    }

    void close_frame_eye() {
        if (!frame_eye) return;
        frame_eye.reset();
        deps.frame_eyes->unsubscribe();
    }

    // ---- Serial trackers: JPEGs one after the other

    void step_serial(const Event& cancelled) {
        if (!port || status == CameraState::Disconnected) {
            open_serial();
            if (!port) {
                // Absent or busy: a pause, or this would list the ports thousands of times a second
                deps.wait(cancelled, kWaitS);
                return;
            }
        }
        try {
            read_serial(cancelled);
            status = CameraState::Connected;
        } catch (const std::exception& e) {
            logger.warning("Serial capture source problem, assuming camera disconnected and waiting for reconnect.");
            logger.debug("Serial problem: {}", e.what());
            close_serial();
            status = CameraState::Disconnected;
        }
    }

    void open_serial() {
        close_serial();
        status = CameraState::Disconnected;
        const std::string device = source_text(current);
        const std::string key = serial_port_key(device);
        const std::vector<serial::PortInfo> ports = deps.list_ports();
        if (std::none_of(ports.begin(), ports.end(), [&](const serial::PortInfo& p) { return serial_port_key(p.device) == key; })) return;
        serial::PortOptions options;
        options.baud = kSerialBaud;
        options.read_timeout_s = kSerialReadTimeoutS;
        options.buffer_bytes = kSerialDriverBytes;
        try {
            auto opened = deps.open_port(device, options);
            opened->discard_input();  // from before
            port = std::move(opened);
            status = CameraState::Connected;
            logger.info("ETVR Serial Tracker device connected on {}", device);
        } catch (const std::exception& e) {
            const double now = deps.now();
            if (now < serial_log_at) return;
            logger.info("Failed to connect on {}", device);
            logger.debug("Opening {}: {}", device, e.what());
            serial_log_at = now + kLogEveryS;
        }
    }

    void close_serial() {
        port.reset();
        buffer.clear();
    }

    void read_serial(const Event& cancelled) {
        const size_t waiting = port->available();
        if (waiting >= kSerialStaleBytes) {
            // Before the system's buffer overflows in the middle of a picture
            logger.info("Discarding the serial buffer ({} bytes)", waiting);
            port->discard_input();
            buffer.clear();
            return;
        }
        if (waiting) fill(waiting);
        const size_t end = buffer.empty() ? 0 : next_jpeg_end(cancelled);
        if (!end) {
            if (!port->available()) deps.wait(cancelled, 0.001);
            return;
        }
        const cv::Mat image = decode_jpeg(std::string_view(buffer).substr(0, end), cv::IMREAD_COLOR, pool.take());
        if (image.empty()) {
            logger.warning("Frame drop. Corrupted JPEG.");
            buffer.clear();
            return;
        }
        buffer.erase(0, end);
        deliver_next(image, deps.now());
    }

    void fill(size_t size) {
        const size_t before = buffer.size();
        buffer.resize(before + size);
        size_t got = 0;
        try {
            got = port->read(buffer.data() + before, size);
        } catch (...) {
            buffer.resize(before);
            throw;
        }
        buffer.resize(before + got);
    }

    // Moves the next picture to the front of the buffer, waiting for its end once it has begun. Its size, 0 when there is none
    size_t next_jpeg_end(const Event& cancelled) {
        const size_t begin = buffer.find(kJpegStart);
        if (begin == std::string::npos) {
            if (buffer.size() > kSerialMaxBuffer) {
                logger.warning("Serial buffer overrun without JPEG SOI; discarding.");
                buffer.clear();
            }
            return 0;
        }
        buffer.erase(0, begin);
        const double deadline = deps.now() + kSerialFrameTimeoutS;
        size_t end = buffer.find(kJpegEnd);
        while (end == std::string::npos) {
            if (cancelled.is_set() || source_changed()) return 0;
            if (deps.now() > deadline) {
                logger.warning("Serial: timed out waiting for JPEG EOI; resyncing.");
                buffer.clear();
                return 0;
            }
            const size_t before = buffer.size();
            fill(std::clamp<size_t>(port->available(), 1, kSerialStaleBytes));
            end = buffer.find(kJpegEnd, before - 1);
            if (buffer.size() > kSerialMaxBuffer) {
                logger.warning("Serial buffer overrun without JPEG EOI; discarding.");
                buffer.clear();
                return 0;
            }
        }
        return end + kJpegEnd.size();
    }

    // ---- What OpenCV reads: USB cameras, addresses and video files

    void step_capture(const Event& cancelled) {
        if (!capture || status == CameraState::Disconnected || !capture->isOpened()) {
            if (!open_capture(cancelled)) return;
        }
        read_capture(cancelled);
        track_uvc_attempt(cancelled);
        if (status == CameraState::Disconnected) return;
        status = CameraState::Connected;
        retry_log_at = 0.0;
        network_retry_at = network_retry_delay = 0.0;
    }

    // Ends an attempt that gave no camera
    bool failed(const Event& cancelled) {
        status = CameraState::Disconnected;
        deps.wait(cancelled, kWaitS);
        return false;
    }

    // False when the camera is no longer wanted. Otherwise capture is open, or not when that failed
    bool open_http(const std::string& address, const Event& cancelled) {
        // A one-client tracker may still have been serving the probe when OpenCV tried to connect.
        http_asked = !http_direct && deps.probe_http;
        auto opening = std::make_unique<HttpOpening>(std::move(capture), source_address::http_url(address), deps.now,
                                                     http_asked ? deps.probe_http : ProbeHttp{}, cancelled);
        while (!opening->wait_for(kOpenPollS))
            if (cancelled.is_set() || source_changed()) return false;
        if (cancelled.is_set() || source_changed()) return false;
        http_direct = opening->failed_fast();
        capture = opening->take();
        http_opening = std::move(opening);
        return true;
    }

    // False: try again in the next step. True also when a camera on this computer did not open
    bool open_capture(const Event& cancelled) {
        double now = deps.now();
        if (is_http && now < network_retry_at) return failed(cancelled);
        if (now >= retry_log_at) {
            logger.info("Capture source {} not found, retrying...", source_text(current));
            retry_log_at = now + kLogEveryS;
        }
        // Lets the firmware of a camera settle after the last try
        if (std::exchange(tried_before, true) && deps.wait(cancelled, kWaitS)) return false;
        release_capture();

        CaptureSource target = current;
        if (is_uvc_named_source(current)) {
            const auto found = find_uvc();
            if (!found) return failed(cancelled);
            if (os::kIsLinux && found->address.starts_with("/dev/"))
                target = found->address;
            else
                target = found->index;
        }
        const int* index = std::get_if<int>(&target);
        const std::string* address = std::get_if<std::string>(&target);
        const bool device_path = os::kIsLinux && address && address->starts_with("/dev/");
        const bool is_uvc = index || device_path;
        const int backend = index && deps.directshow ? cv::CAP_DSHOW : device_path ? cv::CAP_V4L2 : cv::CAP_ANY;
        const bool as_mjpg = index && deps.directshow && uvc_try_mjpg;
        capture = deps.new_capture();
        const double started = deps.now();
        if (index) uvc_device = *index;
        if (device_path) uvc_device = *address;
        if (is_uvc) uvc_attempt_started = started;
        try {
            if (as_mjpg) {
                open_uvc_as_mjpg(*index);
            } else if (index) {
                capture->open(*index, backend);
            } else if (is_http) {
                http_awaiting_first = true;
                if (!open_http(*address, cancelled)) return false;
            } else {
                capture->open(*address, backend);
            }
        } catch (const cv::Exception& e) {
            logger.warning("Failed to open capture source {}: {}", source_text(current), e.what());
            release_capture();
            if (is_http) delay_network_retry();
            return failed(cancelled);
        }
        if (is_uvc && !as_mjpg && capture->isOpened()) request_mjpg();
        if (is_http && !capture->isOpened()) {
            const bool refused = http_asked && http_direct;  // no failure yet: tried again at once, without asking
            if (refused || !try_http_fallback(cancelled)) {
                release_capture();
                if (!refused) delay_network_retry();
                return failed(cancelled);
            }
        }
        if (capture->isOpened())
            status = CameraState::Connecting;
        else
            deps.uvc->invalidate();  // the camera may have moved
        return true;
    }

    void read_capture(const Event& cancelled) {
        if (!capture || !capture->isOpened()) {
            status = CameraState::Disconnected;
            return;
        }
        try {
            if (is_file && file_frame_at > 0.0) {
                const double wait = kFileFrameIntervalS - (deps.now() - file_frame_at);
                if (wait > 0) cancelled.wait_for(wait);
            }
            cv::Mat& target = scaling ? scratch : pool.take();
            if (!capture->read(target) || target.empty()) throw std::runtime_error("Problem while getting frame");
            cv::Mat image = target;
            uvc_size = image.size();
            http_failures = 0;
            http_direct = false;
            http_awaiting_first = false;
            const bool scaled = scaling;
            scaling = image.cols > kMaxWidth;
            if (scaling) {
                const double aspect = static_cast<double>(image.cols) / static_cast<double>(image.rows);
                cv::Mat& small = pool.take();
                cv::resize(image, small, cv::Size(kMaxWidth, static_cast<int>(kMaxWidth / aspect)));
                image = small;
            } else if (scaled) {
                scratch.release();  // the receiver's now
            }
            if (image.channels() == 1) {
                cv::Mat& colored = pool.take();
                cv::cvtColor(image, colored, cv::COLOR_GRAY2BGR);
                image = colored;
            }
            if (is_file) file_frame_at = deps.now();
            // The address of a stream may end in ".mp4" too, but has no position
            const int64_t number = is_file && !is_http ? static_cast<int64_t>(capture->get(cv::CAP_PROP_POS_FRAMES)) : ++frame_number;
            rate.add(deps.now());
            if (uvc_streaming) deps.uvc_streams->update(this, rate.last(), uvc_size);
            deliver(std::move(image), number, deps.now());
        } catch (const std::exception& e) {
            status = CameraState::Disconnected;
            if (is_http && cancelled.is_set()) return;  // that ended the read
            if (is_http && !capture->isOpened()) http_direct = true;  // a monochrome stream switched to colour
            if (is_http)
                logger.warning("HTTP capture source problem; reconnecting: {}", e.what());
            else
                logger.warning("Capture source problem, assuming camera disconnected and waiting for reconnect: {}", e.what());
            if (is_http && http_awaiting_first && try_http_fallback(cancelled)) return;
            uvc_search_at = 0.0;  // look for it at once
            file_frame_at = 0.0;
        }
    }

    void release_capture() {
        deps.uvc_streams->remove(this);
        uvc_streaming = false;
        if (capture) {
            try {
                capture->release();
            } catch (const std::exception& e) {
                logger.debug("Releasing the camera failed: {}", e.what());
            }
            capture.reset();
        }
        http_opening.reset();
        if (uvc_claimed) deps.uvc->release(this);
        uvc_claimed = false;
    }

    void delay_network_retry() {
        network_retry_delay = network_retry_delay <= 0.0 ? kNetworkRetryMinS : std::min(network_retry_delay * 2.0, kNetworkRetryMaxS);
        network_retry_at = deps.now() + network_retry_delay;
    }

    // Counts a failed HTTP attempt; some of them try the plain reader. True when that one reads the address
    bool try_http_fallback(const Event& cancelled) {
        const int since = ++http_failures - kHttpFallbackAfter;
        if (since < 0 || since % kHttpFallbackEvery || cancelled.is_set()) return false;
        // A server with room for one client must see the failed connection close first
        release_capture();
        const std::string address = source_text(current);
        OpenedMjpeg opened = deps.open_mjpeg(address, cancelled);
        if (!opened.capture) {
            if (cancelled.is_set()) return false;
            logger.warning("Could not open {}: {}", address, opened.problem);
            return false;
        }
        logger.info("FFmpeg could not read {}; using the plain MJPEG reader", address);
        capture = std::move(opened.capture);
        status = CameraState::Connecting;
        return true;
    }

    // ---- USB cameras

    // Where the configured camera is now, and claims it, so that the other eye's search leaves it alone
    std::optional<ResolvedUvc> find_uvc() {
        if (deps.now() < uvc_search_at) return std::nullopt;
        const std::string source = std::get<std::string>(current);
        const auto [name, address] = parse_uvc_named_source(source);
        const auto found = deps.uvc->resolve(name, address, this);
        if (!found) {
            logger.info("UVC camera '{}' not found (not connected?), retrying...", name);
            reset_usb_conflict();  // not connected: another problem
            uvc_search_at = deps.now() + kUvcNotFoundWaitS;
            deps.uvc->invalidate();  // the camera may have come back since the list was made
            return std::nullopt;
        }
        deps.uvc->claim(this, found->address);
        uvc_claimed = true;
        if (found->address != address && !found->address.starts_with("index:")) {
            const CaptureSource moved = format_uvc_named_source(name, found->address);
            bool stored_moved = false;
            store.edit([&](Config& config) {
                if (config.camera(eye).capture_source != current) return;  // the user chose another meanwhile
                config.edit_camera(eye, [&](CameraConfig& camera) { camera.capture_source = moved; });
                stored_moved = true;
            });
            if (stored_moved) {
                uvc_rebinding = true;
                current = moved;
                logger.info("UVC '{}': updated stored address '{}' -> '{}' (will persist once frames arrive).", name, address, found->address);
            }
        }
        return found;
    }

    // MJPG needs far less USB bandwidth than the YUY2 DirectShow commonly picks. Setting the frame rate too would switch back
    void request_mjpg() {
        try {
            const bool accepted = capture->set(cv::CAP_PROP_FOURCC, kMjpg);
            const std::string format = fourcc_name(capture->get(cv::CAP_PROP_FOURCC));
            const double width = capture->get(cv::CAP_PROP_FRAME_WIDTH);
            const double height = capture->get(cv::CAP_PROP_FRAME_HEIGHT);
            const double fps = capture->get(cv::CAP_PROP_FPS);
            logger.info("UVC profile: {}x{} @ {} fps, format={} (MJPG accepted={})", static_cast<int>(width), static_cast<int>(height),
                        fps == std::floor(fps) ? fmt::format("{:.1f}", fps) : fmt::format("{}", fps), format, accepted ? "True" : "False");
        } catch (const std::exception& e) {
            logger.warning("Could not request MJPG from the USB camera: {}", e.what());
        }
    }

    // MJPG from the start: a normal open asks for the bandwidth of YUY2 first
    void open_uvc_as_mjpg(int index) {
        cv::Size size = uvc_size;
        if (size.empty()) {
            for (const UvcStreams::Stream& other : deps.uvc_streams->others(this, uvc_device, deps.now())) {
                size = other.size;
                if (!size.empty()) break;
            }
        }
        if (size.empty()) size = {640, 480};
        capture->open(index, cv::CAP_DSHOW,
                      {cv::CAP_PROP_FRAME_WIDTH, size.width, cv::CAP_PROP_FRAME_HEIGHT, size.height, cv::CAP_PROP_FOURCC, kMjpg});
        if (!capture->isOpened()) return;
        logger.info("Opened USB camera {} beside the other one: {}x{}, format={}", index,
                    static_cast<int>(capture->get(cv::CAP_PROP_FRAME_WIDTH)), static_cast<int>(capture->get(cv::CAP_PROP_FRAME_HEIGHT)),
                    fourcc_name(capture->get(cv::CAP_PROP_FOURCC)));
    }

    void reset_usb_conflict() {
        usb_conflict = false;
        uvc_attempt_started.reset();
        uvc_failures = 0;
        uvc_try_mjpg = false;
    }

    // Judges a USB open once its first read is done
    void track_uvc_attempt(const Event& cancelled) {
        if (!uvc_attempt_started) return;
        const double started = *std::exchange(uvc_attempt_started, std::nullopt);
        const double now = deps.now();
        if (status != CameraState::Disconnected) {
            reset_usb_conflict();
            deps.uvc_streams->set(this, {uvc_device, now, rate.last(), uvc_size});
            uvc_streaming = true;
            return;
        }
        const auto others = deps.uvc_streams->others(this, uvc_device, now);
        if (std::none_of(others.begin(), others.end(), [&](const UvcStreams::Stream& s) { return s.since <= started; })) {
            reset_usb_conflict();
            return;
        }
        if (uvc_failures++ == 0) uvc_failing_since = started;
        if (uvc_failures < kUsbConflictFailures || now - uvc_failing_since < kUsbConflictS || cancelled.is_set()) return;
        // Listing devices can disturb a running camera: only after 3, 6, 12... failures
        const int rounds = uvc_failures / kUsbConflictFailures;
        if (uvc_failures % kUsbConflictFailures == 0 && (rounds & (rounds - 1)) == 0) {
            const bool present = deps.uvc->present(uvc_device);
            if (present && !usb_conflict) {
                logger.warning("USB camera {} is connected but failed to open {} times while the other camera was running. The USB "
                               "connection may not have room for both, or another app may be using it.",
                               index_or_path(uvc_device), uvc_failures);
            }
            usb_conflict = present;
        }
        // Every other attempt asks for MJPG; the rest stay normal opens
        uvc_try_mjpg = usb_conflict && !uvc_try_mjpg;
    }

    static std::string index_or_path(const UvcDevice& device) {
        if (const int* index = std::get_if<int>(&device)) return std::to_string(*index);
        return std::get<std::string>(device);
    }
};

Camera::Camera(ConfigStore& store, std::optional<EyeId> eye, std::shared_ptr<FrameQueue> output, CameraDeps deps)
    : impl_(std::make_unique<Impl>(store, eye, std::move(output), std::move(deps))) {}

Camera::~Camera() { close(); }

void Camera::run(const Event& cancelled) {
    while (!cancelled.is_set()) {
        try {
            step(cancelled);
        } catch (const std::exception& e) {
            logger.error("Capture problem, starting over: {}", e.what());
            close();
            impl_->status = CameraState::Disconnected;
            impl_->deps.wait(cancelled, kWaitS);
        }
    }
    logger.info("Exiting capture thread");
    close();
}

void Camera::step(const Event& cancelled) { impl_->step(cancelled); }
void Camera::close() { impl_->close(); }

CameraState Camera::status() const { return impl_->status; }
bool Camera::usb_conflict() const { return impl_->usb_conflict; }
Psvr2Problem Camera::psvr2_problem() const { return impl_->psvr2_problem; }
bool Camera::take_uvc_rebind() { return impl_->uvc_rebound.load(std::memory_order_relaxed) && impl_->uvc_rebound.exchange(false); }

void Camera::add_extra_output(std::shared_ptr<FrameQueue> queue) {
    std::lock_guard lock(impl_->extra_mutex);
    if (std::find(impl_->extra->begin(), impl_->extra->end(), queue) != impl_->extra->end()) return;
    auto changed = std::make_shared<Impl::Outputs>(*impl_->extra);
    changed->push_back(std::move(queue));
    impl_->extra = std::move(changed);
}

void Camera::remove_extra_output(const std::shared_ptr<FrameQueue>& queue) {
    std::lock_guard lock(impl_->extra_mutex);
    auto changed = std::make_shared<Impl::Outputs>(*impl_->extra);
    std::erase(*changed, queue);
    impl_->extra = std::move(changed);
}

std::vector<std::shared_ptr<FrameQueue>> Camera::extra_outputs() const {
    std::lock_guard lock(impl_->extra_mutex);
    return *impl_->extra;
}

void Camera::set_extra_outputs(std::vector<std::shared_ptr<FrameQueue>> queues) {
    auto changed = std::make_shared<Impl::Outputs>(std::move(queues));
    std::lock_guard lock(impl_->extra_mutex);
    impl_->extra = std::move(changed);
}

}  // namespace etvr
