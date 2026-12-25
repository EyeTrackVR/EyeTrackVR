// Writes every captured frame of a recording on a thread of its own, so that slow prompts and overlay waits lose none, and
// hands out snapshots (data_collection._SessionRecorder)
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <opencv2/core.hpp>

#include "camera/camera.hpp"
#include "core/eye.hpp"

namespace etvr::contrib {

// An eye's own picture from a camera frame: its half of a Bigscreen frame (left eye: left half), BGR rather than BGRA.
// May share the frame's pixels
cv::Mat eye_image(const cv::Mat& frame, EyeId eye, bool bigscreen);

class SessionRecorder {
public:
    static constexpr double kPollS = 0.002;

    // Both run on the recorder's thread. eye: index in queues
    using Prepare = std::function<cv::Mat(size_t eye, const cv::Mat& frame)>;  // throwing drops the frame, logged
    using Write = std::function<void(size_t eye, const cv::Mat& frame)>;       // must not throw

    SessionRecorder(std::vector<std::shared_ptr<FrameQueue>> queues, Prepare prepare, Write write);
    ~SessionRecorder();  // stop()
    SessionRecorder(const SessionRecorder&) = delete;

    void start();
    // Writes what is still queued, then ends the thread. Wakes next_frame()
    void stop();

    struct Snapshot {
        cv::Mat image;  // the caller's own copy, as prepared
        int64_t number = 0;  // CameraFrame::number
    };
    // A frame the recorder takes after this call, so it shows the eye after the prompt. Blocks; nullopt after timeout_s or
    // once stopped. Any thread
    std::optional<Snapshot> next_frame(size_t eye, double timeout_s);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr::contrib
