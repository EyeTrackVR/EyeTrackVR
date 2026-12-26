#include "camera/http_open.hpp"

#include <chrono>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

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

bool http_camera_answers(const std::string& address, const Event& cancelled) {
    if (!paths::env("http_proxy").empty()) return true;  // FFmpeg goes through it
    http::Request request;
    request.url = address;
    request.connect_timeout_s = request.read_timeout_s = kTimeoutMs / 1000.0;
    request.use_proxy = false;
    request.cancel = &cancelled;
    try {
        http::default_client().open(request)->read();
        return true;
    } catch (const http::Error& e) {
        // Anything else is for FFmpeg to judge, like a certificate
        return e.kind != http::ErrorKind::Timeout && e.kind != http::ErrorKind::HostNotFound && e.kind != http::ErrorKind::Refused &&
               e.kind != http::ErrorKind::Cancelled;
    }
}

struct HttpOpening::State {
    std::unique_ptr<cv::VideoCapture> capture;
    const std::string address;
    const std::function<double()> now;
    const std::function<bool(const Event&)> answers;
    std::exception_ptr error;
    bool failed_fast = false;
    Event abandoned, done;

    void open() {
        if (answers && !answers(abandoned)) return;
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

HttpOpening::HttpOpening(std::unique_ptr<cv::VideoCapture> capture, std::string address, std::function<double()> now,
                         std::function<bool(const Event&)> answers)
    : state_(new State{std::move(capture), std::move(address), std::move(now), std::move(answers), {}, {}, {}, {}}) {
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
