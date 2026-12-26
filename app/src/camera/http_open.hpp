// Opening an http camera with OpenCV. That takes seconds when the camera is silent, can't be stopped, and only one address in
// the whole program can open at a time
#pragma once
#include <functional>
#include <memory>
#include <string>

#include <opencv2/videoio.hpp>

#include "core/sync.hpp"

namespace etvr {

// False when no stream comes from address, so that OpenCV need not try. Blocks up to 5 s, or longer for a name that is not found
bool http_camera_answers(const std::string& address, const Event& cancelled);

// One open, on a thread of its own
class HttpOpening {
public:
    // answers: asked first, while other addresses can still open. May be empty. Both functions may run on for a while after the
    // HttpOpening is gone
    HttpOpening(std::unique_ptr<cv::VideoCapture> capture, std::string address, std::function<double()> now,
                std::function<bool(const Event& cancelled)> answers);
    // Does not wait. The thread ends at its next chance and closes what it has opened
    ~HttpOpening();
    HttpOpening(const HttpOpening&) = delete;

    // True once it has opened or failed
    bool wait_for(double seconds) const;
    // After that: OpenCV gave up within a second, so another try holds nobody up
    bool failed_fast() const;
    // Also after that, once. Not opened when it failed. Throws what OpenCV threw
    std::unique_ptr<cv::VideoCapture> take();

private:
    struct State;
    const std::shared_ptr<State> state_;
};

}  // namespace etvr
