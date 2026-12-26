#include "camera/http_open.hpp"

#include <chrono>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "camera/http_mjpeg.hpp"
#include "core/ascii.hpp"
#include "core/paths.hpp"
#include "platform/http.hpp"

namespace etvr {

namespace {

// Wireless trackers that lose power or Wi-Fi send no TCP reset: give up after this
constexpr int kTimeoutMs = 5000;
const std::vector<int> kOptions = {cv::CAP_PROP_OPEN_TIMEOUT_MSEC, kTimeoutMs, cv::CAP_PROP_READ_TIMEOUT_MSEC, kTimeoutMs,
#if CV_VERSION_MAJOR > 4 || CV_VERSION_MINOR >= 6
                                   // FFmpeg would start one per CPU core for each camera, to share out these tiny pictures
                                   cv::CAP_PROP_N_THREADS, 1
#endif
};

// OpenCV has such a lock too, but nobody can stop waiting for that one
std::timed_mutex& open_lock() {
    static auto* const lock = new std::timed_mutex;  // never destroyed: a thread may hold it while the program exits
    return *lock;
}

}  // namespace

HttpProbe probe_http_camera(const std::string& address, const Event& cancelled) {
    if (!paths::env("http_proxy").empty()) return {true};  // FFmpeg goes through it
    http::Request request;
    request.url = address;
    // Let FFmpeg negotiate authentication, including Digest.
    const size_t host = address.find("://") + 3;
    const size_t at = address.rfind('@', address.find_first_of("/?#", host));
    if (at != std::string::npos && at >= host) request.url.erase(host, at - host + 1);
    request.connect_timeout_s = request.read_timeout_s = kTimeoutMs / 1000.0;
    request.use_proxy = false;
    request.follow_redirects = false;
    request.cancel = &cancelled;
    try {
        auto stream = http::default_client().open(request);
        if (stream->status() < 200 || stream->status() >= 300) return {true};
#ifdef ETVR_HAVE_JPEG
        const std::string type = stream->header("Content-Type");
        const std::string_view mime = ascii::trimmed(std::string_view(type).substr(0, type.find(';')));
        if (request.url == address && ascii::equals(mime, "multipart/x-mixed-replace")) {
            auto capture = std::make_unique<MjpegHttpCapture>(std::move(stream), true);
            if (capture->wait_first_picture()) return {true, std::move(capture)};
            // Colour, or pictures that only FFmpeg may read. A silent camera stays out of the lock.
            return {!capture->isOpened() || capture->received()};
        }
#endif
        stream->read();  // a silent stream must not hold the lock while the other eye opens
        return {true};
    } catch (const http::Error& e) {
        // Anything else is for FFmpeg to judge, like a certificate
        return {e.kind != http::ErrorKind::Timeout && e.kind != http::ErrorKind::HostNotFound && e.kind != http::ErrorKind::Refused &&
                e.kind != http::ErrorKind::Cancelled};
    }
}

struct HttpOpening::State {
    Event abandoned, done;
    std::unique_ptr<cv::VideoCapture> capture;
    const std::string address;
    const std::function<double()> now;
    const ProbeHttp probe;
    std::exception_ptr error;
    bool failed_fast = false;

    void open() {
        if (probe) {
            HttpProbe result = probe(address, abandoned);
            if (!result.answered) return;
            if (result.capture) {
                capture = std::move(result.capture);
                return;
            }
        }
        std::unique_lock lock(open_lock(), std::defer_lock);
        while (!lock.try_lock_for(std::chrono::milliseconds(20)))
            if (abandoned.is_set()) return;
        if (abandoned.is_set()) return;
        const double started = now();
        const auto fast = [&] { return now() - started < 1.0; };
        // The second try is not for an open that timed out: that would wait again
        failed_fast = !capture->open(address, cv::CAP_FFMPEG, kOptions) && fast() && !capture->open(address, cv::CAP_ANY) && fast();
        if (abandoned.is_set()) capture.reset();  // before the next one opens: that may be the same camera
    }
};

HttpOpening::HttpOpening(std::unique_ptr<cv::VideoCapture> capture, std::string address, std::function<double()> now, ProbeHttp probe,
                         const Event& cancelled)
    : state_(new State{{}, {}, std::move(capture), std::move(address), std::move(now), std::move(probe), {}, {}}),
      stopped_(&cancelled, [this] { state_->abandoned.set(); }) {
    std::thread([state = state_] {
        try {
            state->open();
        } catch (...) {
            state->error = std::current_exception();
        }
        state->done.set();
    }).detach();
}

HttpOpening::~HttpOpening() { state_->abandoned.set(); }

bool HttpOpening::wait_for(double seconds) const { return state_->done.wait_for(seconds); }

bool HttpOpening::failed_fast() const { return state_->failed_fast; }

std::unique_ptr<cv::VideoCapture> HttpOpening::take() {
    if (state_->error) std::rethrow_exception(state_->error);
    return std::move(state_->capture);
}

}  // namespace etvr
