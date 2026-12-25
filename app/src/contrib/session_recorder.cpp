#include "contrib/session_recorder.hpp"

#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

#include <opencv2/imgproc.hpp>

#include "core/log.hpp"

namespace etvr::contrib {
namespace {
const log::Logger logger("data_collection");
}

cv::Mat eye_image(const cv::Mat& frame, EyeId eye, bool bigscreen) {
    cv::Mat image = frame;
    if (bigscreen) {
        const int mid = frame.cols / 2;
        image = eye == EyeId::Left ? frame.colRange(0, mid) : frame.colRange(mid, frame.cols);
    }
    if (image.channels() != 4) return image;
    cv::Mat bgr;
    cv::cvtColor(image, bgr, cv::COLOR_BGRA2BGR);
    return bgr;
}

struct SessionRecorder::Impl {
    struct Latest {
        cv::Mat image;
        int64_t number = 0;
        uint64_t serial = 0;
    };

    std::vector<std::shared_ptr<FrameQueue>> queues;
    Prepare prepare;
    Write write;
    std::mutex mutex;  // latest, stopped
    std::condition_variable changed;
    std::vector<Latest> latest;
    bool stopped = false;
    std::thread thread;

    bool drain() {
        bool got = false;
        for (size_t eye = 0; eye < queues.size(); ++eye) {
            // Only what is queued now: a writer slower than its camera must not starve the other eye or stop()
            for (size_t left = queues[eye]->size(); left > 0; --left) {
                const auto frame = queues[eye]->try_pop();
                if (!frame) break;
                got = true;
                cv::Mat image;
                try {
                    image = prepare(eye, frame->image);
                } catch (const std::exception& e) {
                    logger.error("Dropped an unusable capture frame for eye index {}: {}", eye, e.what());
                    continue;
                }
                write(eye, image);
                {
                    std::lock_guard lock(mutex);
                    latest[eye] = {std::move(image), frame->number, latest[eye].serial + 1};
                }
                changed.notify_all();
            }
        }
        return got;
    }

    void run() {
        log::set_thread_name("capture-recorder");
        for (;;) {
            const double pause = drain() ? 0.0 : kPollS;
            std::unique_lock lock(mutex);
            if (changed.wait_for(lock, std::chrono::duration<double>(pause), [this] { return stopped; })) break;
        }
        drain();
    }
};

SessionRecorder::SessionRecorder(std::vector<std::shared_ptr<FrameQueue>> queues, Prepare prepare, Write write)
    : impl_(std::make_unique<Impl>()) {
    impl_->latest.resize(queues.size());
    impl_->queues = std::move(queues);
    impl_->prepare = std::move(prepare);
    impl_->write = std::move(write);
}

SessionRecorder::~SessionRecorder() { stop(); }

void SessionRecorder::start() {
    impl_->thread = std::thread([this] { impl_->run(); });
}

void SessionRecorder::stop() {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->stopped = true;
    }
    impl_->changed.notify_all();
    if (impl_->thread.joinable()) impl_->thread.join();
}

std::optional<SessionRecorder::Snapshot> SessionRecorder::next_frame(size_t eye, double timeout_s) {
    cv::Mat image;
    int64_t number = 0;
    {
        std::unique_lock lock(impl_->mutex);
        const Impl::Latest& latest = impl_->latest.at(eye);
        const uint64_t seen = latest.serial;
        impl_->changed.wait_for(lock, std::chrono::duration<double>(timeout_s), [&] { return latest.serial != seen || impl_->stopped; });
        if (latest.serial == seen) return std::nullopt;
        image = latest.image;
        number = latest.number;
    }
    return Snapshot{image.clone(), number};
}

}  // namespace etvr::contrib
