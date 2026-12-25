// Cameras for whole eyes: they give a drawn pupil, count how often they were opened, and can hang like a driver does
#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include "camera/camera.hpp"
#include "core/clock.hpp"
#include "core/sync.hpp"
#include "pipeline/roi_crop.hpp"

namespace etvr::pipeline_test {

struct FakeCameras {
    std::atomic<int> open_now = 0;
    std::atomic<bool> hang = false;  // the next read blocks until released
    std::atomic<int> hanging = 0;
    Event released;
    std::vector<UvcCamera> webcams;
    UvcCameras uvc{{[this] { return webcams; }, [] { return std::vector<int>(); }}, now_s};
    UvcStreams streams;

    ~FakeCameras() { released.set(); }

    std::vector<std::string> opened() const {
        std::lock_guard lock(mutex_);
        return opened_;
    }
    void add_opened(std::string address) {
        std::lock_guard lock(mutex_);
        opened_.push_back(std::move(address));
    }

    CameraDeps deps();

private:
    mutable std::mutex mutex_;
    std::vector<std::string> opened_;  // addresses, in order
};

class FakeVideo final : public cv::VideoCapture {
public:
    explicit FakeVideo(FakeCameras& cameras) : cameras_(cameras) {}
    ~FakeVideo() override { release(); }
    bool open(const cv::String& address, int) override { return start(address); }
    bool open(const cv::String& address, int, const std::vector<int>&) override { return start(address); }
    bool open(int index, int) override { return start(std::to_string(index)); }
    bool open(int index, int, const std::vector<int>&) override { return start(std::to_string(index)); }
    bool isOpened() const override { return on_; }
    void release() override {
        if (on_) --cameras_.open_now;
        on_ = false;
    }
    bool grab() override { return on_; }
    bool retrieve(cv::OutputArray out, int) override { return read(out); }
    bool read(cv::OutputArray out) override {
        if (cameras_.hang) {
            ++cameras_.hanging;
            cameras_.released.wait_for(20);
            --cameras_.hanging;
        }
        sleep_s(0.005);
        cv::Mat frame(240, 240, CV_8UC3, cv::Scalar::all(170));
        cv::circle(frame, {120, 120}, 30, cv::Scalar::all(20), cv::FILLED);
        frame.copyTo(out);
        return on_;
    }
    double get(int) const override { return 0; }
    bool set(int, double) override { return true; }

private:
    bool start(std::string address) {
        cameras_.add_opened(std::move(address));
        ++cameras_.open_now;
        return on_ = true;
    }
    FakeCameras& cameras_;
    bool on_ = false;
};

inline CameraDeps FakeCameras::deps() {
    CameraDeps out;
    out.new_capture = [this] { return std::make_unique<FakeVideo>(*this); };
    out.uvc = &uvc;
    out.uvc_streams = &streams;
    out.directshow = false;
    return out;
}

inline bool wait_until(const std::function<bool()>& done, double seconds = 10.0) {
    for (const double end = now_s() + seconds; now_s() < end; sleep_s(0.002))
        if (done()) return true;
    return done();
}

// A tracker without a model, and its crop area set for both eyes
inline void use_ahrac(ConfigStore& store) {
    store.edit([](Config& config) {
        config.settings.gui_NEXT = false;
        config.settings.gui_AHRAC = true;
        config.settings.gui_max_tracking_speed = 0;
        set_roi(config.left_eye, {0, 0, 240, 240});
        set_roi(config.right_eye, {0, 0, 240, 240});
    });
}

}  // namespace etvr::pipeline_test
