// Cameras for whole eyes: they give a drawn pupil, count how often they were opened, and can hang like a driver does
#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include "../next/next_helpers.hpp"
#include "camera/camera.hpp"
#include "core/clock.hpp"
#include "core/sync.hpp"
#include "pipeline/roi_crop.hpp"

namespace etvr::pipeline_test {

struct FakeCameras {
    std::atomic<int> open_now = 0;
    std::atomic<int> alive = 0;
    std::atomic<bool> hang = false;  // the next read blocks until released
    std::atomic<int> hanging = 0;
    std::atomic<bool> open_hangs = false;  // the same for the next open
    std::string slow_to_close;             // this address takes 0.2 s to close. Set before the cameras run
    std::atomic<int> clashes = 0;          // opens of a camera that was still held: a real one would have refused
    Event released;
    std::vector<UvcCamera> webcams;
    cv::Mat picture;  // optional fixture, set before opening a camera
    UvcCameras uvc{{[this] { return webcams; }, [] { return std::vector<int>(); }}, now_s};
    UvcStreams streams;

    // An open that was given up may still have its camera
    ~FakeCameras() {
        released.set();
        while (alive > 0) sleep_s(0.002);
    }

    std::vector<std::string> opened() const {
        std::lock_guard lock(mutex_);
        return opened_;
    }
    void hold(const std::string& address) {
        std::lock_guard lock(mutex_);
        opened_.push_back(address);
        if (!held_.insert(address).second) ++clashes;
    }
    void let_go(const std::string& address) {
        std::lock_guard lock(mutex_);
        held_.erase(address);
    }

    CameraDeps deps();

private:
    mutable std::mutex mutex_;
    std::vector<std::string> opened_;  // addresses, in order
    std::set<std::string> held_;
};

class FakeVideo final : public cv::VideoCapture {
public:
    explicit FakeVideo(FakeCameras& cameras) : cameras_(cameras) { ++cameras_.alive; }
    ~FakeVideo() override {
        release();
        --cameras_.alive;
    }
    bool open(const cv::String& address, int) override { return start(address); }
    bool open(const cv::String& address, int, const std::vector<int>&) override { return start(address); }
    bool open(int index, int) override { return start(std::to_string(index)); }
    bool open(int index, int, const std::vector<int>&) override { return start(std::to_string(index)); }
    bool isOpened() const override { return on_; }
    void release() override {
        if (!on_) return;
        if (address_ == cameras_.slow_to_close) sleep_s(0.2);
        cameras_.let_go(address_);
        --cameras_.open_now;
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
        if (!cameras_.picture.empty()) {
            cameras_.picture.copyTo(out);
            return on_;
        }
        cv::Mat frame(240, 240, CV_8UC3, cv::Scalar::all(170));
        cv::circle(frame, {120, 120}, 30, cv::Scalar::all(20), cv::FILLED);
        frame.copyTo(out);
        return on_;
    }
    double get(int) const override { return 0; }
    bool set(int, double) override { return true; }

private:
    bool start(std::string address) {
        cameras_.hold(address);
        address_ = std::move(address);
        if (cameras_.open_hangs) cameras_.released.wait_for(20);
        ++cameras_.open_now;
        return on_ = true;
    }
    FakeCameras& cameras_;
    std::string address_;
    bool on_ = false;
};

inline CameraDeps FakeCameras::deps() {
    CameraDeps out;
    out.new_capture = [this] { return std::make_unique<FakeVideo>(*this); };
    out.probe_http = {};
    out.uvc = &uvc;
    out.uvc_streams = &streams;
    out.directshow = false;
    return out;
}

// A fresh worker for each eye, with the pupil at the centre of the crop.
inline std::unique_ptr<OnnxSession> fake_leap(const std::filesystem::path&, const OnnxOptions&, bool, std::string_view, const log::Logger&) {
    return std::make_unique<next_test::FakeSession>(next_test::fake_model(1, 112, std::vector<float>(14, 0.5f)));
}

inline void use_leap(ConfigStore& store) {
    store.edit([](Config& config) {
        config.settings.gui_NEXT = false;
        config.settings.gui_LEAP = true;
        config.settings.gui_max_tracking_speed = 0;
        set_roi(config.left_eye, {0, 0, 240, 240});
        set_roi(config.right_eye, {0, 0, 240, 240});
    });
}

}  // namespace etvr::pipeline_test
