// HTTP cameras against a local server: the plain reader, and which streams still go through FFmpeg
#include <atomic>
#include <mutex>
#include <thread>

#include <opencv2/imgcodecs.hpp>

#include "camera/camera.hpp"
#include "camera/http_mjpeg.hpp"
#include "core/log.hpp"
#include "doctest.h"
#include "platform/net.hpp"
#include "platform/private_files.hpp"

using namespace etvr;

namespace {

std::string encode(const cv::Mat& image) {
    std::vector<uint8_t> bytes;
    cv::imencode(".jpg", image, bytes);
    return {bytes.begin(), bytes.end()};
}

// Both eyes side by side: the left one dark, the right one bright
std::string eyes_jpeg() {
    cv::Mat frame(200, 400, CV_8UC3, cv::Scalar::all(40));
    frame.colRange(200, 400).setTo(cv::Scalar::all(210));
    return encode(frame);
}

struct Served {
    std::string content_type = "multipart/x-mixed-replace; boundary=frame";
    bool part_headers = true;
    std::string status = "200 OK";
    std::optional<std::string> body;  // instead of a stream
};

class Server {
public:
    explicit Server(Served served = {}) : served_(std::move(served)) {
        accepting_ = std::thread([this] {
            while (!stop_.is_set())
                if (auto client = listener_.accept(0.05)) clients_.emplace_back([this, c = std::move(*client)]() mutable { serve(c); });
        });
    }
    ~Server() {
        stop_.set();
        accepting_.join();
        for (std::thread& client : clients_) client.join();
    }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(listener_.port()) + "/"; }
    std::vector<std::string> readers() const {
        std::lock_guard lock(mutex_);
        return readers_;
    }

private:
    void serve(net::TcpSocket& client) {
        try {
            const std::string request = client.read_some(4096, 5);
            {
                std::lock_guard lock(mutex_);
                readers_.push_back(request.find("Lavf") != std::string::npos ? "ffmpeg" : "plain");
            }
            client.send_all("HTTP/1.1 " + served_.status + "\r\nContent-Type: " + served_.content_type + "\r\n\r\n");
            if (served_.body) return client.send_all(*served_.body);
            const std::string jpeg = eyes_jpeg();
            const std::string length = std::to_string(jpeg.size());
            const std::string headers = served_.part_headers ? "Content-Type: image/jpeg\r\nContent-Length: " + length + "\r\n" : "";
            while (!stop_.wait_for(0.01)) client.send_all("--frame\r\n" + headers + "\r\n" + jpeg + "\r\n");
        } catch (const std::system_error&) {  // the reader left
        }
    }

    const Served served_;
    net::TcpListener listener_;
    Event stop_;
    mutable std::mutex mutex_;
    std::vector<std::string> readers_;
    std::vector<std::thread> clients_;
    std::thread accepting_;
};

// Hands out prepared pieces, then the end
class Pieces final : public http::Stream {
public:
    explicit Pieces(std::vector<std::string> pieces) : pieces_(std::move(pieces)) {}
    int status() const override { return 200; }
    std::string header(std::string_view) const override { return ""; }
    std::string read() override { return next_ < pieces_.size() ? pieces_[next_++] : std::string(); }

private:
    const std::vector<std::string> pieces_;
    size_t next_ = 0;
};

// A real capture thread on url, until it delivered three frames
struct Run {
    std::vector<CameraFrame> frames, extra_frames;
    CameraState status = CameraState::Disconnected;

    explicit Run(const std::string& url) {
        const private_files::TempDir dir("etvr-http-");
        ConfigStore store(dir.path());
        store.edit([&](Config& config) { config.left_eye.capture_source = url; });
        const auto output = std::make_shared<FrameQueue>(20), extra = std::make_shared<FrameQueue>(20);
        Camera camera(store, EyeId::Left, output);
        camera.add_extra_output(extra);
        Event cancelled;
        std::thread thread([&] { camera.run(cancelled); });
        const double deadline = now_s() + 15.0;
        while (frames.size() < 3 && now_s() < deadline)
            if (auto frame = output->pop_for(0.1)) frames.push_back(std::move(*frame));
        status = camera.status();
        cancelled.set();
        thread.join();
        while (auto frame = extra->try_pop()) extra_frames.push_back(std::move(*frame));
    }
};

double mean(const cv::Mat& image) { return cv::mean(image)[0]; }

}  // namespace

TEST_CASE("the newest whole picture is cut out of the buffer") {
    const std::string first = "\xff\xd8\xff\x01\xff\xd9", second = "\xff\xd8\xff\x02\x03\xff\xd9";
    std::string buffer = "--frame" + first + "--frame" + second + "--frame\xff\xd8\xff\x04";
    CHECK(take_newest_jpeg(buffer) == second);
    CHECK(buffer == "--frame\xff\xd8\xff\x04");
    CHECK_FALSE(take_newest_jpeg(buffer));
    CHECK(buffer == "--frame\xff\xd8\xff\x04");
    buffer = "\xff\xd9";
    CHECK_FALSE(take_newest_jpeg(buffer));
    buffer = "end of an old one\xff\xd9";
    CHECK_FALSE(take_newest_jpeg(buffer));
}

TEST_CASE("the plain reader puts pictures together from any pieces") {
    const std::string small = encode(cv::Mat(8, 8, CV_8UC3, cv::Scalar::all(200)));
    std::string stream;
    for (int i = 0; i < 3; ++i) stream += "--frame\r\n\r\n" + small;
    std::vector<std::string> bytes;
    for (const char c : stream) bytes.emplace_back(1, c);
    MjpegHttpCapture capture(std::make_unique<Pieces>(bytes));
    REQUIRE(capture.wait_first_picture());
    cv::Mat image;
    for (int i = 0; i < 3; ++i) {
        REQUIRE(capture.read(image));
        CHECK(image.size() == cv::Size(8, 8));
        CHECK(image.type() == CV_8UC3);
        CHECK(mean(image) == doctest::Approx(200).epsilon(0.02));
    }
    CHECK_FALSE(capture.read(image));  // the connection ended
    capture.release();
    CHECK_FALSE(capture.isOpened());
}

TEST_CASE("the plain reader skips a picture that does not decode") {
    const std::string broken = std::string("\xff\xd8\xff\xe0 no picture \xff\xd9");
    MjpegHttpCapture capture(std::make_unique<Pieces>(std::vector{eyes_jpeg(), broken, encode(cv::Mat(8, 8, CV_8UC3, cv::Scalar::all(9)))}));
    cv::Mat image;
    REQUIRE(capture.read(image));
    CHECK(image.cols == 400);
    REQUIRE(capture.read(image));
    CHECK(image.cols == 8);
}

TEST_CASE("a server without a stream gives the reason") {
    const auto problem = [](Served served) {
        const Server server(std::move(served));
        const OpenedMjpeg opened = open_mjpeg(server.url());
        CHECK_FALSE(opened.capture);
        return opened.problem;
    };
    CHECK(problem({.status = "404 Not Found", .body = ""}) == "the server answered HTTP 404");
    CHECK(problem({.content_type = "text/html", .body = "<html></html>"}) == "the server answered, but sent no pictures (text/html)");
    uint16_t port = 0;
    {
        const net::TcpListener closed;
        port = closed.port();
    }
    const OpenedMjpeg opened = open_mjpeg(" http://127.0.0.1:" + std::to_string(port) + "/ ");
    CHECK_FALSE(opened.capture);
    CHECK(opened.problem == "nothing is listening on port " + std::to_string(port) + " (connection refused)");
}

TEST_CASE("a normal stream uses FFmpeg on one connection, for both eyes") {
    const Server server;
    const Run run(server.url());
    REQUIRE(run.frames.size() == 3);
    CHECK(run.status == CameraState::Connected);
    CHECK(server.readers() == std::vector<std::string>{"ffmpeg"});
    REQUIRE(run.extra_frames.size() >= 3);
    const cv::Mat& image = run.extra_frames[0].image;
    CHECK(image.size() == cv::Size(400, 200));
    CHECK(mean(image.colRange(0, 200)) < 60);
    CHECK(mean(image.colRange(200, 400)) > 190);
    CHECK(run.frames[2].number == run.frames[0].number + 2);
}

TEST_CASE("a stream without part headers opens with the plain reader") {
    const Server server({.part_headers = false});
    const Run run(server.url());
    CHECK(run.frames.size() == 3);
    CHECK(run.status == CameraState::Connected);
    CHECK(server.readers() == std::vector<std::string>{"ffmpeg", "ffmpeg", "plain"});
}
