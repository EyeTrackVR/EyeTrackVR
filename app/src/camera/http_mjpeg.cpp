#include "camera/http_mjpeg.hpp"

#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#ifdef ETVR_HAVE_JPEG
#include <jpeglib.h>
#include <opencv2/imgproc.hpp>
#endif

#include "camera/jpeg.hpp"
#include "camera/source_address.hpp"
#include "core/clock.hpp"

namespace etvr {

namespace {

constexpr double kConnectTimeoutS = 3.0;  // also the longest silence, as Python's socket timeout was
constexpr double kFrameTimeoutS = 5.0;    // the whole wait for one picture
constexpr size_t kMaxBufferBytes = 4 * 1024 * 1024;

#ifdef ETVR_HAVE_JPEG
// imdecode accepts a short scan with an end marker, filling the missing rows with grey.
class Jpeg {
public:
    ~Jpeg() { jpeg_destroy_decompress(&info_); }

    bool decode(std::string_view data, cv::Mat& image, bool monochrome_only) {
        info_.err = jpeg_std_error(&errors_);
        info_.client_data = this;
        errors_.error_exit = [](j_common_ptr jpeg) { std::longjmp(static_cast<Jpeg*>(jpeg->client_data)->failed_, 1); };
        errors_.output_message = [](j_common_ptr) {};
        if (setjmp(failed_)) return false;
        jpeg_create_decompress(&info_);
        jpeg_mem_src(&info_, reinterpret_cast<const unsigned char*>(data.data()), static_cast<unsigned long>(data.size()));
        if (jpeg_read_header(&info_, TRUE) != JPEG_HEADER_OK || info_.data_precision != 8 ||
            uint64_t{info_.image_width} * info_.image_height > 8192 * 4096)
            return false;
#ifdef JCS_EXTENSIONS
        info_.out_color_space = JCS_EXT_BGR;
#else
        info_.out_color_space = JCS_RGB;
#endif
        if (monochrome_only) info_.do_fancy_upsampling = FALSE;
        if (!jpeg_start_decompress(&info_)) return false;
        image.create(static_cast<int>(info_.output_height), static_cast<int>(info_.output_width), CV_8UC3);
        while (info_.output_scanline < info_.output_height) {
            JSAMPROW row = image.ptr(static_cast<int>(info_.output_scanline));
            if (!jpeg_read_scanlines(&info_, &row, 1)) return false;
        }
        // Damaged rows warn above. A warning after them is about padding before the end marker, which some cameras send
        if (errors_.num_warnings || !jpeg_finish_decompress(&info_)) return false;
#ifndef JCS_EXTENSIONS
        cv::cvtColor(image, image, cv::COLOR_RGB2BGR);
#endif
        return true;
    }

private:
    jpeg_decompress_struct info_{};
    jpeg_error_mgr errors_{};
    std::jmp_buf failed_;
};
#endif

// FFmpeg and libjpeg upsample colour differently. NEXT, the editor and recordings all see the original BGR.
bool monochrome(const cv::Mat& image) {
    for (int y = 0; y < image.rows; ++y) {
        const auto* row = image.ptr<uchar>(y);
        unsigned differences = 0;
        for (int x = 0; x < image.cols; ++x)
            differences |= (row[3 * x] ^ row[3 * x + 1]) | (row[3 * x] ^ row[3 * x + 2]);
        if (differences) return false;
    }
    return true;
}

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

// A view into the receive buffer, valid until it is consumed.
std::string_view newest_jpeg(std::string_view buffer, size_t scanned) {
    if (buffer.find(kJpegEnd, scanned ? scanned - 1 : 0) == std::string_view::npos) return {};
    std::string_view latest;
    for (size_t start = buffer.find(kJpegStart); start != std::string_view::npos;) {
        size_t pos = start + 2;
        // Exif and JFXX segments can contain a whole thumbnail, including both markers.
        while (pos + 8 <= buffer.size() && buffer[pos] == '\xff' && (buffer[pos + 1] == '\xe0' || buffer[pos + 1] == '\xe1')) {
            const auto tag = buffer.substr(pos + 4, 4);
            if (tag != "Exif" && tag != "JFXX" && tag != "JFIF") break;
            const size_t length = 256u * static_cast<uint8_t>(buffer[pos + 2]) + static_cast<uint8_t>(buffer[pos + 3]);
            if (length < 6) break;
            pos += length + 2;
        }
        const size_t next = buffer.find(kJpegStart, pos);
        const auto part = buffer.substr(start, next - start);
        if (const size_t end = part.find(kJpegEnd, pos - start); end != std::string_view::npos)
            latest = part.substr(0, end + kJpegEnd.size());
        start = next;
    }
    return latest;
}

}  // namespace

MjpegHttpCapture::MjpegHttpCapture(std::unique_ptr<http::Stream> stream, bool monochrome_only)
    : stream_(std::move(stream)), monochrome_only_(monochrome_only) {}

bool MjpegHttpCapture::isOpened() const { return stream_ != nullptr; }

void MjpegHttpCapture::release() {
    stream_.reset();
    first_.release();
    buffer_.clear();
}

bool MjpegHttpCapture::wait_first_picture() {
    if (next_image(first_, monochrome_only_)) return true;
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

bool MjpegHttpCapture::next_image(cv::Mat& image, bool probe) {
    const double deadline = now_s() + kFrameTimeoutS;
    while (stream_ && now_s() < deadline) {
        const size_t scanned = buffer_.size();
        try {
            if (!stream_->read_into(buffer_, deadline)) return false;
            received_ = true;
        } catch (const http::Error&) {
            return false;
        }
        if (buffer_.size() > kMaxBufferBytes) {
            std::string{}.swap(buffer_);
            continue;
        }
        if (probe) {
            const size_t end = buffer_.find("\r\n\r\n", scanned > 6 ? scanned - 6 : 0);
            if (end != std::string::npos && buffer_.size() >= end + 4 + kJpegStart.size() &&
                buffer_.find(kJpegStart) == std::string::npos) {
                release();  // multipart video in another format
                return false;
            }
        }
        if (const auto jpeg = newest_jpeg(buffer_, scanned); !jpeg.empty()) {
#ifdef ETVR_HAVE_JPEG
            const bool ok = Jpeg{}.decode(jpeg, image, monochrome_only_);
#else
            const cv::Mat decoded = decode_jpeg(jpeg, cv::IMREAD_COLOR, image);
            const bool ok = !decoded.empty();
            if (ok) image = decoded;
#endif
            buffer_.erase(0, static_cast<size_t>(jpeg.data() - buffer_.data()) + jpeg.size());
            if (ok) {
                if (!monochrome_only_ || monochrome(image)) return true;
                release();  // let FFmpeg have the connection
                return false;
            }
        }
    }
    return false;
}

OpenedMjpeg open_mjpeg(const std::string& url, const Event* cancelled) {
    http::Request request;
    request.url = source_address::http_url(url);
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
