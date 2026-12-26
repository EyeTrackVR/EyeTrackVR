// Plain MJPEG-over-HTTP reader, used when FFmpeg cannot read a camera address (http_mjpeg.py)
#pragma once
#include <memory>
#include <optional>
#include <string>

#include <opencv2/videoio.hpp>

#include "platform/http.hpp"

namespace etvr {

// Cuts the last complete JPEG out of the buffer, with everything before it. nullopt, with the buffer unchanged, when there is none
std::optional<std::string> take_newest_jpeg(std::string& buffer);

// Stands in for a camera opened by OpenCV. One thread. open() is not for use: the connection is given
class MjpegHttpCapture : public cv::VideoCapture {
public:
    explicit MjpegHttpCapture(std::unique_ptr<http::Stream> stream);

    bool isOpened() const override;
    void release() override;  // drops the connection
    // The newest picture, BGR. Blocks up to 5 s for it; false when none came, the server was silent for 3 s or the connection ended
    bool read(cv::OutputArray image) override;
    double get(int) const override { return 0.0; }
    bool set(int, double) override { return false; }
    // Blocks like read(). The next read() returns that picture
    bool wait_first_picture();

private:
    bool next_image(cv::Mat& image);

    std::unique_ptr<http::Stream> stream_;
    std::string buffer_;
    size_t scanned_ = 0;  // of buffer_, already searched for the end of a picture
    cv::Mat first_;
};

struct OpenedMjpeg {
    std::unique_ptr<cv::VideoCapture> capture;  // nullptr when it didn't work
    std::string problem;                        // then why, in English for the log
};
// Connects without a proxy and waits for the first picture. Blocks up to 3 s to connect, 3 s for the answer and 5 s for the picture.
// cancelled ends that at once, and later reads too: it must outlive the capture. May be null
OpenedMjpeg open_mjpeg(const std::string& url, const Event* cancelled = nullptr);

}  // namespace etvr
