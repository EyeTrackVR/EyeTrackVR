// Opening http cameras: one at a time, given up at once when it is no longer wanted, and never in the way of the other eye
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>

#include <opencv2/imgcodecs.hpp>

#include "camera/camera.hpp"
#include "core/clock.hpp"
#include "doctest.h"
#include "platform/net.hpp"
#include "platform/private_files.hpp"

using namespace etvr;

namespace {

const std::string kGood = "http://good/", kSilent = "http://silent/", kOther = "http://other/";

bool wait_until(const std::function<bool()>& done, double seconds = 10.0) {
    for (const double end = now_s() + seconds; now_s() < end; sleep_s(0.002))
        if (done()) return true;
    return done();
}

// OpenCV on a network where only kGood answers: any other address hangs until released
struct Network {
    Event released;
    std::atomic<int> opening = 0, most_opening = 0, captures = 0;
    std::atomic<bool> opens_late = false;  // a silent address opens after all
    std::atomic<double> busy_until = 0.0;    // kGood refuses until then
    std::mutex mutex;
    std::vector<std::string> opened;  // in order

    ~Network() {
        released.set();
        wait_until([this] { return captures == 0; });
    }
    std::vector<std::string> addresses() {
        std::lock_guard lock(mutex);
        return opened;
    }
};

class NetworkCapture final : public cv::VideoCapture {
public:
    explicit NetworkCapture(Network& network) : network_(network) { ++network_.captures; }
    ~NetworkCapture() override { --network_.captures; }
    bool open(const cv::String& address, int) override {
        {
            std::lock_guard lock(network_.mutex);
            network_.opened.push_back(address);
        }
        const int now = ++network_.opening;
        network_.most_opening = std::max(network_.most_opening.load(), now);
        if (address != kGood) network_.released.wait();
        --network_.opening;
        return on_ = address == kGood ? now_s() >= network_.busy_until : network_.opens_late.load();
    }
    bool open(const cv::String& address, int backend, const std::vector<int>&) override { return open(address, backend); }
    bool isOpened() const override { return on_; }
    void release() override { on_ = false; }
    bool read(cv::OutputArray image) override {
        sleep_s(0.002);
        cv::Mat(4, 4, CV_8UC3, cv::Scalar::all(9)).copyTo(image);
        return on_;
    }

private:
    Network& network_;
    bool on_ = false;
};

// One eye's camera on its thread
struct Eye {
    std::shared_ptr<FrameQueue> output = std::make_shared<FrameQueue>(2);
    Event cancelled;
    Camera camera;
    std::thread thread;

    Eye(ConfigStore& store, EyeId eye, CameraDeps deps)
        : camera(store, eye, output, std::move(deps)), thread([this] { camera.run(cancelled); }) {}
    ~Eye() { stop(); }
    // How long that takes
    double stop() {
        const double started = now_s();
        cancelled.set();
        if (thread.joinable()) thread.join();
        return now_s() - started;
    }
};

struct Rig {
    private_files::TempDir dir{"etvr-open-"};
    ConfigStore store{dir.path()};
    Network network;

    Rig(const std::string& left, const std::string& right) {
        set_source(EyeId::Left, left);
        set_source(EyeId::Right, right);
    }
    void set_source(EyeId eye, const std::string& source) {
        store.edit([&](Config& config) { config.eye(eye).capture_source = source; });
    }
    CameraDeps deps() {
        CameraDeps deps;
        deps.new_capture = [this] { return std::make_unique<NetworkCapture>(network); };
        deps.probe_http = [](const std::string& address, const Event& cancelled) {
            return HttpProbe{address == kGood || cancelled.wait_for(10)};
        };
        deps.open_mjpeg = [](const std::string&, const Event&) { return OpenedMjpeg{nullptr, "no answer"}; };
        return deps;
    }
    // Without asking first: every address goes to OpenCV
    CameraDeps hanging() {
        CameraDeps with = deps();
        with.probe_http = {};
        return with;
    }
};

// Accepts one reader and sends it what it has been given, then nothing more
class QuietServer {
public:
    explicit QuietServer(std::string answer) {
        thread_ = std::thread([this, answer = std::move(answer)] {
            while (!stop_.is_set()) {
                if (auto client = listener_.accept(0.02)) {
                    client->send_all(answer);
                    clients_.push_back(std::move(*client));
                }
            }
        });
    }
    ~QuietServer() {
        stop_.set();
        thread_.join();
    }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(listener_.port()) + "/"; }

private:
    net::TcpListener listener_;
    Event stop_;
    std::vector<net::TcpSocket> clients_;
    std::thread thread_;
};

std::string stream_start() {
    std::vector<uint8_t> jpeg;
    cv::imencode(".jpg", cv::Mat(8, 8, CV_8UC3, cv::Scalar::all(90)), jpeg);
    return "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n\r\n--frame\r\n\r\n" +
           std::string(jpeg.begin(), jpeg.end());
}

// Sets the event a moment later
struct CancelSoon {
    explicit CancelSoon(Event& cancelled) : thread([&cancelled] {
        sleep_s(0.05);
        cancelled.set();
    }) {}
    ~CancelSoon() { thread.join(); }
    std::thread thread;
};

}  // namespace

TEST_CASE("an eye whose tracker does not answer never keeps the other one waiting") {
    Rig rig(kGood, kSilent);
    Eye right(rig.store, EyeId::Right, rig.deps());
    sleep_s(0.05);
    Eye left(rig.store, EyeId::Left, rig.deps());
    CHECK(wait_until([&] { return left.camera.status() == CameraState::Connected; }, 3));
    CHECK(rig.network.addresses() == std::vector<std::string>{kGood});
    CHECK(right.camera.status() != CameraState::Connected);
    CHECK(right.stop() < 1.0);
}

TEST_CASE("a camera alone, or one for both eyes, can also use the probe's picture") {
    for (const std::string& other : {std::string("COM5"), kGood}) {
        CAPTURE(other);
        Rig rig(kGood, other);
        CameraDeps deps = rig.deps();
        deps.probe_http = [&](const std::string&, const Event&) {
            auto capture = std::make_unique<NetworkCapture>(rig.network);
            capture->open(kGood, cv::CAP_ANY);
            return HttpProbe{true, std::move(capture)};
        };
        Eye left(rig.store, EyeId::Left, std::move(deps));
        CHECK(wait_until([&] { return left.camera.status() == CameraState::Connected; }));
        CHECK(rig.network.addresses() == std::vector<std::string>{kGood});
    }
}

TEST_CASE("asking first hardly delays a tracker with room for one client") {
    Rig rig(kGood, kOther);
    CameraDeps deps = rig.deps();
    std::atomic<int> asked = 0;
    // The tracker notices only a while later that the question has left
    deps.probe_http = [&](const std::string&, const Event&) {
        ++asked;
        rig.network.busy_until = now_s() + 0.05;
        return HttpProbe{true};
    };
    const double started = now_s();
    Eye left(rig.store, EyeId::Left, std::move(deps));
    CHECK(wait_until([&] { return left.camera.status() == CameraState::Connected; }, 5));
    CHECK(now_s() - started < 0.45);  // sooner than after a failure
    CHECK(asked == 1);
}

TEST_CASE("a tracker that kept OpenCV waiting is asked again before the next try") {
    Rig rig(kSilent, kOther);
    CameraDeps deps = rig.deps();
    deps.now = [] { return now_s() * 100; };  // 0.05 s are 5
    std::atomic<int> asked = 0;
    deps.probe_http = [&](const std::string&, const Event&) { return HttpProbe{++asked == 1}; };
    Eye left(rig.store, EyeId::Left, std::move(deps));
    REQUIRE(wait_until([&] { return rig.network.opening == 1; }));
    sleep_s(0.05);
    rig.network.released.set();
    CHECK(wait_until([&] { return asked == 2; }, 5));
    CHECK(rig.network.addresses() == std::vector<std::string>{kSilent});
}

TEST_CASE("new addresses while one opens: only the last is opened, and never two at once") {
    Rig rig(kSilent, "");
    Eye left(rig.store, EyeId::Left, rig.hanging());
    REQUIRE(wait_until([&] { return rig.network.opening == 1; }));
    rig.set_source(EyeId::Left, kOther);
    sleep_s(0.06);
    rig.set_source(EyeId::Left, "http://third/");
    sleep_s(0.06);
    rig.set_source(EyeId::Left, kGood);
    sleep_s(0.06);
    CHECK(rig.network.addresses() == std::vector<std::string>{kSilent});
    rig.network.opens_late = true;
    rig.network.released.set();
    CHECK(wait_until([&] { return left.camera.status() == CameraState::Connected; }, 3));
    CHECK(rig.network.addresses() == std::vector<std::string>{kSilent, kGood});
    CHECK(rig.network.most_opening == 1);
    CHECK(rig.network.captures == 1);  // what came too late is closed
}

TEST_CASE("a camera that is opening stops at once, and its thread leaves nothing open") {
    Rig rig(kSilent, "");
    {
        Eye left(rig.store, EyeId::Left, rig.hanging());
        REQUIRE(wait_until([&] { return rig.network.opening == 1; }));
        CHECK(left.stop() < 0.5);
    }
    // The camera and its queues are gone before OpenCV comes back
    CHECK(rig.network.captures == 1);
    rig.network.opens_late = true;
    rig.network.released.set();
    CHECK(wait_until([&] { return rig.network.captures == 0; }, 3));
}

TEST_CASE("what counts as an answer") {
    const Event never;
    const QuietServer silent(""), alive("HTTP/1.1 401 Unauthorized\r\n\r\nno"), stream(stream_start());
    CHECK(probe_http_camera(stream.url(), never).answered);
    CHECK(probe_http_camera(alive.url(), never).answered);  // the password is for FFmpeg to send
    uint16_t closed_port = 0;
    {
        const net::TcpListener closed;
        closed_port = closed.port();
    }
    CHECK_FALSE(probe_http_camera("http://127.0.0.1:" + std::to_string(closed_port) + "/", never).answered);

    const double started = now_s();
    Event cancelled;
    const CancelSoon soon(cancelled);
    CHECK_FALSE(probe_http_camera(silent.url(), cancelled).answered);
    CHECK(now_s() - started < 2.0);
}

TEST_CASE("the plain reader can be cancelled while it connects and while it reads") {
    const double started = now_s();
    {
        const QuietServer silent("");
        Event cancelled;
        const CancelSoon soon(cancelled);
        CHECK_FALSE(open_mjpeg(silent.url(), &cancelled).capture);
    }
    {
        const QuietServer server(stream_start());
        Event cancelled;
        const OpenedMjpeg opened = open_mjpeg(server.url(), &cancelled);
        REQUIRE(opened.capture);
        cv::Mat image;
        CHECK(opened.capture->read(image));
        const CancelSoon soon(cancelled);
        CHECK_FALSE(opened.capture->read(image));
    }
    CHECK(now_s() - started < 2.0);
}

#ifdef ETVR_HAVE_JPEG
TEST_CASE("a probe that became a camera can still be cancelled during a stalled read") {
    const QuietServer server(stream_start());
    Rig rig(server.url(), "");
    Eye left(rig.store, EyeId::Left, {});
    REQUIRE(left.output->pop_for(2));
    CHECK(left.stop() < 0.5);
}
#endif
