// Opening an HTTP camera. Only OpenCV needs a lock across cameras.
#pragma once
#include <functional>
#include <memory>
#include <string>

#include <opencv2/videoio.hpp>

#include "core/sync.hpp"

namespace etvr {

struct HttpProbe {
    bool answered = false;
    std::unique_ptr<cv::VideoCapture> capture;  // an answer without a capture is for OpenCV
};
using ProbeHttp = std::function<HttpProbe(const std::string&, const Event&)>;
// cancelled must outlive the returned capture.
HttpProbe probe_http_camera(const std::string& address, const Event& cancelled);

// One open, on a thread of its own
class HttpOpening {
public:
    // probe is optional. Both functions may finish after this object is gone.
    HttpOpening(std::unique_ptr<cv::VideoCapture> capture, std::string address, std::function<double()> now, ProbeHttp probe,
                const Event& cancelled);
    // Does not wait. The thread ends at its next chance and closes what it has opened
    ~HttpOpening();
    HttpOpening(const HttpOpening&) = delete;

    // True once it has opened or failed
    bool wait_for(double seconds) const;
    // After that: OpenCV gave up within a second, so another try holds nobody up
    bool failed_fast() const;
    // Also after that, once. Keep this HttpOpening alive until the capture is closed, for cancellation.
    std::unique_ptr<cv::VideoCapture> take();

private:
    struct State;
    const std::shared_ptr<State> state_;
    const Event::Watch stopped_;
};

}  // namespace etvr
