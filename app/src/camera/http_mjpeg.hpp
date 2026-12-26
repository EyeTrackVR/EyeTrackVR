// Plain MJPEG-over-HTTP reader (http_mjpeg.py)
#pragma once
#include <memory>
#include <string>

#include <opencv2/videoio.hpp>

#include "platform/http.hpp"

namespace etvr {

// Stands in for a camera opened by OpenCV. One thread. open() is not for use: the connection is given
class MjpegHttpCapture : public cv::VideoCapture {
public:
    // The first try leaves colour to FFmpeg. The fallback accepts colour too.
    explicit MjpegHttpCapture(std::unique_ptr<http::Stream> stream, bool monochrome_only = false);

    bool isOpened() const override;
    void release() override;  // drops the connection
    // Up to 5 s for the newest picture, BGR. A monochrome-only reader closes on colour.
    bool read(cv::OutputArray image) override;
    double get(int) const override { return 0.0; }
    bool set(int, double) override { return false; }
    // Blocks like read(). The next read() returns that picture
    bool wait_first_picture();
    bool received() const { return received_; }  // anything, also what was no picture

private:
    bool next_image(cv::Mat& image, bool probe = false);

    std::unique_ptr<http::Stream> stream_;
    const bool monochrome_only_;
    std::string buffer_;
    cv::Mat first_;
    bool received_ = false;
};

struct OpenedMjpeg {
    std::unique_ptr<cv::VideoCapture> capture;  // nullptr when it didn't work
    std::string problem;                        // then why, in English for the log
};
// Connects without a proxy and waits for the first picture. Blocks up to 3 s to connect, 3 s for the answer and 5 s for the picture.
// cancelled ends that at once, and later reads too: it must outlive the capture. May be null
OpenedMjpeg open_mjpeg(const std::string& url, const Event* cancelled = nullptr);

}  // namespace etvr
