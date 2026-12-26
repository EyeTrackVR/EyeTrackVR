#include "camera/http_mjpeg.hpp"

#include <string_view>
#include <utility>

#include <fmt/format.h>

#include "camera/jpeg.hpp"
#include "core/ascii.hpp"
#include "core/clock.hpp"

namespace etvr {

namespace {

constexpr double kConnectTimeoutS = 3.0;  // also the longest silence, as Python's socket timeout was
constexpr double kFrameTimeoutS = 5.0;    // the whole wait for one picture
constexpr size_t kMaxBufferBytes = 4 * 1024 * 1024;

std::string connect_problem(const http::Error& error, const std::string& url) {
    switch (error.kind) {
        case http::ErrorKind::Refused: {
            const auto parts = http::split_url(url);
            return fmt::format("nothing is listening on port {} (connection refused)", parts ? parts->port_or_default() : 80);
        }
        case http::ErrorKind::Timeout: return "no answer (timed out)";
        case http::ErrorKind::HostNotFound: return "the host name was not found";
        default: return error.what();
    }
}

}  // namespace

std::optional<std::string> take_newest_jpeg(std::string& buffer) {
    const size_t end = buffer.rfind(kJpegEnd);
    if (end == std::string::npos || end < kJpegStart.size()) return std::nullopt;
    const size_t start = buffer.rfind(kJpegStart, end - kJpegStart.size());
    if (start == std::string::npos) return std::nullopt;
    std::string jpeg = buffer.substr(start, end + kJpegEnd.size() - start);
    buffer.erase(0, end + kJpegEnd.size());
    return jpeg;
}

MjpegHttpCapture::MjpegHttpCapture(std::unique_ptr<http::Stream> stream) : stream_(std::move(stream)) {}

bool MjpegHttpCapture::isOpened() const { return stream_ != nullptr; }

void MjpegHttpCapture::release() { stream_.reset(); }

bool MjpegHttpCapture::wait_first_picture() {
    if (next_image(first_)) return true;
    first_.release();
    return false;
}

bool MjpegHttpCapture::read(cv::OutputArray image) {
    if (!first_.empty()) {
        image.assign(first_);
        first_.release();
        return true;
    }
    // Decodes into the caller's picture when it has the right size already
    cv::Mat picture = image.getMat();
    if (!next_image(picture)) return false;
    image.assign(picture);
    return true;
}

bool MjpegHttpCapture::next_image(cv::Mat& image) {
    const double deadline = now_s() + kFrameTimeoutS;
    while (stream_ && now_s() < deadline) {
        // Without a new end marker there is no new picture: look only at what came since
        const bool ended = buffer_.find(kJpegEnd, scanned_ ? scanned_ - 1 : 0) != std::string::npos;
        scanned_ = buffer_.size();
        if (ended) {
            if (const auto jpeg = take_newest_jpeg(buffer_)) {
                scanned_ = 0;
                const cv::Mat decoded = decode_jpeg(*jpeg, cv::IMREAD_COLOR, image);
                if (decoded.empty()) continue;
                image = decoded;
                return true;
            }
        }
        std::string data;
        try {
            data = stream_->read();
        } catch (const http::Error&) {
            return false;
        }
        if (data.empty()) return false;
        if (buffer_.empty())
            buffer_ = std::move(data);
        else
            buffer_ += data;
        if (buffer_.size() > kMaxBufferBytes) {
            buffer_.clear();
            scanned_ = 0;
        }
    }
    return false;
}

OpenedMjpeg open_mjpeg(const std::string& url, const Event* cancelled) {
    http::Request request;
    request.url = std::string(ascii::trimmed(url));
    request.connect_timeout_s = kConnectTimeoutS;
    request.read_timeout_s = kConnectTimeoutS;
    request.use_proxy = false;  // on this PC or the local network
    request.cancel = cancelled;
    std::unique_ptr<http::Stream> stream;
    try {
        stream = http::default_client().open(request);
    } catch (const http::Error& e) {
        return {nullptr, connect_problem(e, request.url)};
    }
    if (stream->status() < 200 || stream->status() >= 300)
        return {nullptr, fmt::format("the server answered HTTP {}", stream->status())};
    std::string content_type = stream->header("Content-Type");
    auto capture = std::make_unique<MjpegHttpCapture>(std::move(stream));
    if (capture->wait_first_picture()) return {std::move(capture), ""};
    if (content_type.empty()) content_type = "no content type";
    return {nullptr, fmt::format("the server answered, but sent no pictures ({})", content_type)};
}

}  // namespace etvr
