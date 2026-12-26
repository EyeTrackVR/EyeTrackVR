// The capture thread: what an address is, the retry loops of each kind of source, two USB cameras, frame delivery
#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <map>
#include <system_error>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/videoio.hpp>

#include "camera/camera.hpp"
#include "core/log.hpp"
#include "doctest.h"
#include "platform/private_files.hpp"

using namespace etvr;

namespace {

const int kMjpg = cv::VideoWriter::fourcc('M', 'J', 'P', 'G');

struct LogLines {
    std::vector<std::string> lines;
    LogLines() {
        log::set_sink([this](log::Level level, std::string_view, std::string_view text) {
            if (level > log::Level::Debug) lines.emplace_back(text);
        });
    }
    ~LogLines() { log::set_sink(nullptr); }
    auto count(std::string_view text) const {
        return std::count_if(lines.begin(), lines.end(), [&](const std::string& line) { return line.find(text) != std::string::npos; });
    }
};

// What cv::VideoCapture would do
struct FakeSystem {
    struct Open {
        std::string address;  // or the index
        int backend = 0;
        std::vector<int> params;
    };
    std::function<bool(const Open&)> opens = [](const Open&) { return true; };
    std::function<bool(cv::Mat&)> reads = [](cv::Mat& image) {
        image.create(4, 4, CV_8UC3);
        return true;
    };
    std::vector<Open> calls;
    std::vector<std::pair<int, double>> sets;
    std::map<int, double> values;
    bool get_throws = false;
    int open_now = 0;
};

class FakeCapture final : public cv::VideoCapture {
public:
    explicit FakeCapture(FakeSystem& system) : system_(system) {}
    ~FakeCapture() override { release(); }
    bool open(const cv::String& address, int backend) override { return open({address, backend, {}}); }
    bool open(const cv::String& address, int backend, const std::vector<int>& params) override { return open({address, backend, params}); }
    bool open(int index, int backend) override { return open({std::to_string(index), backend, {}}); }
    bool open(int index, int backend, const std::vector<int>& params) override { return open({std::to_string(index), backend, params}); }
    bool isOpened() const override { return opened_; }
    void release() override {
        if (opened_) --system_.open_now;
        opened_ = false;
    }
    bool read(cv::OutputArray image) override {
        cv::Mat picture = image.getMat();
        const bool ok = system_.reads(picture);
        image.assign(picture);
        return ok;
    }
    bool set(int property, double value) override {
        system_.sets.emplace_back(property, value);
        return true;
    }
    double get(int property) const override {
        if (system_.get_throws) throw cv::Exception(-1, "property not supported", "", "", 0);
        const auto found = system_.values.find(property);
        return found == system_.values.end() ? 0.0 : found->second;
    }

private:
    bool open(FakeSystem::Open call) {
        system_.calls.push_back(call);
        opened_ = system_.opens(call);
        if (opened_) ++system_.open_now;
        return opened_;
    }
    FakeSystem& system_;
    bool opened_ = false;
};

struct Rig {
    private_files::TempDir dir{"etvr-camera-"};
    ConfigStore store{dir.path()};
    Event cancelled;
    double now = 1000.0;
    std::vector<double> waits;
    int stop_at_wait = 1000;  // cancelled during this one
    FakeSystem system;
    int uvc_asked = 0;
    std::vector<UvcCamera> uvc_list;
    UvcCameras uvc{{[this] { return ++uvc_asked, uvc_list; }, [] { return std::vector<int>(); }}, [this] { return now; }};
    UvcStreams streams;
    std::shared_ptr<FrameQueue> output = std::make_shared<FrameQueue>(20);
    std::unique_ptr<Camera> owned;

    explicit Rig(CaptureSource source) { set_source(std::move(source)); }

    void set_source(CaptureSource source) {
        store.edit([&](Config& config) { config.right_eye.capture_source = std::move(source); });
    }
    CameraDeps deps() {
        CameraDeps deps;
        deps.now = [this] { return now; };
        deps.wait = [this](const Event& event, double seconds) {
            waits.push_back(seconds);
            now += seconds;
            if (static_cast<int>(waits.size()) >= stop_at_wait) cancelled.set();
            return event.is_set();
        };
        deps.new_capture = [this] { return std::make_unique<FakeCapture>(system); };
        deps.probe_http = {};
        deps.open_mjpeg = [](const std::string&, const Event&) { return OpenedMjpeg{nullptr, "no answer (timed out)"}; };
        deps.list_ports = [] { return std::vector<serial::PortInfo>(); };
        deps.open_port = [](const std::string&, const serial::PortOptions&) -> std::unique_ptr<serial::Port> {
            throw std::system_error(std::make_error_code(std::errc::device_or_resource_busy));
        };
        deps.uvc = &uvc;
        deps.uvc_streams = &streams;
        return deps;
    }
    Camera& start(CameraDeps deps) {
        owned = std::make_unique<Camera>(store, EyeId::Right, output, std::move(deps));
        return *owned;
    }
    Camera& start() { return start(deps()); }
    void steps(int count) {
        for (int i = 0; i < count; ++i) owned->step(cancelled);
    }
    std::vector<CameraFrame> frames() const {
        std::vector<CameraFrame> all;
        while (auto frame = output->try_pop()) all.push_back(std::move(*frame));
        return all;
    }
};

// A tracker on a serial port: gives what is in incoming, up to a chunk of it at once
class FakePort final : public serial::Port {
public:
    FakePort(std::string device, std::shared_ptr<std::deque<std::string>> incoming)
        : device_(std::move(device)), incoming_(std::move(incoming)) {}
    const std::string& device() const override { return device_; }
    size_t available() override {
        if (!incoming_->empty() && incoming_->front() == "gone") throw std::system_error(std::make_error_code(std::errc::no_such_device));
        return incoming_->empty() ? 0 : incoming_->front().size();
    }
    size_t read(void* out, size_t size) override {
        if (incoming_->empty()) return 0;
        std::string& chunk = incoming_->front();
        const size_t count = std::min(size, chunk.size());
        std::copy_n(chunk.begin(), count, static_cast<char*>(out));
        chunk.erase(0, count);
        if (chunk.empty()) incoming_->pop_front();
        return count;
    }
    void discard_input() override {
        if (!incoming_->empty()) incoming_->pop_front();
    }

private:
    const std::string device_;
    const std::shared_ptr<std::deque<std::string>> incoming_;
};

std::string jpeg(int width, int value) {
    std::vector<uint8_t> bytes;
    cv::imencode(".jpg", cv::Mat(8, width, CV_8UC3, cv::Scalar::all(value)), bytes);
    return {bytes.begin(), bytes.end()};
}

// A camera on /dev/ttyETVR0. The first chunk is what was in the port before it was opened
struct SerialRig : Rig {
    std::shared_ptr<std::deque<std::string>> incoming = std::make_shared<std::deque<std::string>>();
    std::vector<serial::PortOptions> opened;
    SerialRig() : Rig(std::string("/dev/ttyETVR0")) {
        CameraDeps with = deps();
        with.list_ports = [] { return std::vector<serial::PortInfo>{{"/dev/ttyETVR0", "ETVR", 0x303A, std::nullopt}}; };
        with.open_port = [this](const std::string& device, const serial::PortOptions& options) {
            opened.push_back(options);
            return std::make_unique<FakePort>(device, incoming);
        };
        start(std::move(with));
    }
};

// The second USB camera of a Windows PC, next to one that streams
struct UsbRig : Rig {
    const int sibling = 0;
    int plain_opens = 0;

    explicit UsbRig(std::function<bool(int)> plain, bool mjpg = false, bool present = true) : Rig(2) {
        if (present) uvc_list = {{2, "Eye Cam", "dev-2"}};
        uvc_list.push_back({0, "Eye Cam", "dev-0"});
        system.opens = [this, plain, mjpg](const FakeSystem::Open& open) {
            now += 7.0;  // as slow as in a user's report
            refresh_sibling();
            return open.params.empty() ? plain(++plain_opens) : mjpg;
        };
        system.reads = [](cv::Mat& image) {
            image.create(480, 640, CV_8UC3);
            return true;
        };
        streams.set(&sibling, {0, now, now, {640, 480}});
        CameraDeps with = deps();
        with.directshow = true;
        start(std::move(with));
    }
    void refresh_sibling() { streams.update(&sibling, now, {640, 480}); }
    std::vector<bool> conflicts(int count) {
        std::vector<bool> seen;
        for (int i = 0; i < count; ++i) {
            steps(1);
            seen.push_back(owned->usb_conflict());
        }
        return seen;
    }
    std::vector<bool> asked_mjpg() const {
        std::vector<bool> asked;
        for (const auto& call : system.calls) asked.push_back(!call.params.empty());
        return asked;
    }
};

double value_of(const cv::Mat& image) { return cv::mean(image)[0]; }

}  // namespace

// ---- What an address is

TEST_CASE("capture sources are told apart") {
    const auto check = [](const CaptureSource& source, bool serial, bool http, bool file) {
        CAPTURE(source_text(source));
        CHECK(is_serial_capture_source(source) == serial);
        CHECK(is_http_capture_source(source) == http);
        CHECK(is_local_file_video_capture_source(source) == file);
    };
    check(std::string("COM5"), true, false, false);
    check(std::string("/dev/cu.usbmodem101"), true, false, false);
    check(std::string("/dev/ttyACM0"), true, false, false);
    check(std::string("http://192.168.0.31/"), false, true, false);
    check(std::string(" HTTPS://etvr.local/stream "), false, true, false);
    check(std::string("C:/captures/eye.MP4 "), false, false, true);
    check(std::string("uvc:Eye Cam@dev-1"), false, false, false);
    check(std::string("   "), false, false, false);
    check(2, false, false, false);
    check({}, false, false, false);
}

TEST_CASE("links to serial ports are serial sources") {
    const std::map<std::string, std::string, std::less<>> links = {{"/dev/eyeleft", "/dev/ttyACM1"}, {"/dev/webcam", "/dev/video0"}};
    const auto serial = [&](const char* source) {
        return is_serial_capture_source(std::string(source), [&](std::string_view path) {
            const auto found = links.find(path);
            return found == links.end() ? std::string(path) : found->second;
        });
    };
    CHECK(serial("/dev/eyeleft"));
    CHECK(serial("/dev/serial/by-id/usb-Espressif_ETVR-unplugged-if00"));  // its link is gone
    CHECK_FALSE(serial("/dev/webcam"));
    CHECK_FALSE(serial("/dev/video0"));
    CHECK_FALSE(serial("/dev/v4l/by-id/usb-Camera-video-index0"));
}

TEST_CASE("OpenCV's format numbers read as text") {
    CHECK(fourcc_name(kMjpg) == "MJPG");
    CHECK(fourcc_name(0) == "0");
    CHECK(fourcc_name(-1) == "-1");
    CHECK(fourcc_name(std::nan("")) == "nan");
}

// ---- Retry loops

TEST_CASE("without a source the camera waits") {
    Rig rig{{}};
    rig.stop_at_wait = 3;
    rig.start().run(rig.cancelled);
    CHECK(rig.waits == std::vector<double>(3, 0.1));
    CHECK(rig.owned->status() == CameraState::Disconnected);
}

TEST_CASE("an absent serial port is looked for once per wait") {
    Rig rig{std::string("COM7")};
    rig.stop_at_wait = 5;
    int lists = 0;
    CameraDeps deps = rig.deps();
    deps.list_ports = [&] { return ++lists, std::vector<serial::PortInfo>(); };
    deps.open_port = [](const std::string&, const serial::PortOptions&) -> std::unique_ptr<serial::Port> {
        FAIL("opened a port that is not plugged in");
        return nullptr;
    };
    rig.start(std::move(deps)).run(rig.cancelled);
    CHECK(lists == 5);
    CHECK(rig.waits == std::vector<double>(5, 0.1));
    CHECK(rig.owned->status() == CameraState::Disconnected);
}

TEST_CASE("a busy serial port logs its failure once") {
    const LogLines logged;
    Rig rig{std::string("COM7")};
    rig.stop_at_wait = 5;
    CameraDeps deps = rig.deps();
    deps.list_ports = [] { return std::vector<serial::PortInfo>{{"COM7", "", std::nullopt, std::nullopt}}; };
    rig.start(std::move(deps)).run(rig.cancelled);
    CHECK(rig.waits.size() == 5);
    CHECK(logged.count("Failed to connect on COM7") == 1);
}

TEST_CASE("an offline network camera is tried again after a growing pause") {
    Rig rig{std::string("http://etvr.local/")};
    rig.system.opens = [](const FakeSystem::Open&) { return false; };
    std::vector<double> tried;
    CameraDeps deps = rig.deps();
    deps.new_capture = [&] {
        tried.push_back(rig.now);
        return std::make_unique<FakeCapture>(rig.system);
    };
    rig.start(std::move(deps));
    rig.steps(200);
    CHECK(rig.owned->status() == CameraState::Disconnected);
    REQUIRE(tried.size() >= 6);
    // The pause doubles from 0.5 s to 5 s; up to 0.3 s of waits come on top
    for (const auto& [i, pause] : std::vector<std::pair<size_t, double>>{{0, 0.5}, {1, 1.0}, {2, 2.0}, {3, 4.0}, {4, 5.0}}) {
        CHECK(tried[i + 1] - tried[i] >= pause);
        CHECK(tried[i + 1] - tried[i] < pause + 0.31);
    }
    REQUIRE(rig.system.calls.size() >= 2);
    CHECK(rig.system.calls[0].backend == cv::CAP_FFMPEG);
    std::vector<int> params = rig.system.calls[0].params;
    REQUIRE(params.size() >= 4);
    params.resize(4);  // the rest depends on the OpenCV version
    CHECK(params == std::vector<int>{cv::CAP_PROP_OPEN_TIMEOUT_MSEC, 5000, cv::CAP_PROP_READ_TIMEOUT_MSEC, 5000});
    CHECK(rig.system.calls[1].backend == cv::CAP_ANY);
}

TEST_CASE("the plain reader is tried after the 2nd, 8th and 14th failure") {
    const LogLines logged;
    Rig rig{std::string("http://etvr.local/")};
    rig.system.opens = [&](const FakeSystem::Open&) {
        rig.now += 5.0;  // timed out: no second open
        return false;
    };
    std::vector<size_t> at;
    CameraDeps deps = rig.deps();
    deps.open_mjpeg = [&](const std::string& url, const Event&) {
        CHECK(url == "http://etvr.local/");
        at.push_back(rig.system.calls.size());
        return OpenedMjpeg{nullptr, "no answer (timed out)"};
    };
    rig.start(std::move(deps));
    while (rig.system.calls.size() < 14) rig.steps(1);
    CHECK(at == std::vector<size_t>{2, 8, 14});
    CHECK(logged.count("Could not open http://etvr.local/: no answer (timed out)") == 3);
}

TEST_CASE("the plain reader takes over a stream that opens but gives no picture") {
    FakeSystem plain;
    Rig rig{std::string("http://etvr.local/eye.mp4")};  // still a stream: its frames are counted
    rig.system.reads = [](cv::Mat&) { return false; };
    CameraDeps deps = rig.deps();
    deps.open_mjpeg = [&](const std::string&, const Event&) {
        CHECK(rig.system.open_now == 0);  // a server with room for one client
        auto capture = std::make_unique<FakeCapture>(plain);
        capture->open(0, 0);
        return OpenedMjpeg{std::move(capture), ""};
    };
    rig.start(std::move(deps));
    rig.steps(5);
    CHECK(rig.system.calls.size() == 2);
    CHECK(plain.open_now == 1);
    REQUIRE(rig.output->size() == 3);
    CHECK(rig.owned->status() == CameraState::Connected);
    CHECK(rig.frames().back().number == 3);
}

TEST_CASE("a change of source closes the old one and counts frames anew") {
    Rig rig{std::string("http://etvr.local/")};
    rig.start();
    rig.steps(3);
    CHECK(rig.frames().back().number == 3);
    CHECK(rig.system.open_now == 1);
    rig.set_source(4);
    rig.steps(1);
    CHECK(rig.system.open_now == 1);
    CHECK(rig.system.calls.back().address == "4");
    CHECK(rig.frames().back().number == 1);
    rig.set_source({});
    rig.steps(1);
    CHECK(rig.system.open_now == 0);
    CHECK(rig.owned->status() == CameraState::Disconnected);
}

TEST_CASE("a camera can run again after a stop") {
    Rig rig{std::string("http://etvr.local/")};
    int reads = 0;
    rig.system.reads = [&](cv::Mat& image) {
        image.create(4, 4, CV_8UC3);
        if (++reads % 3 == 0) rig.cancelled.set();
        return true;
    };
    rig.start().run(rig.cancelled);
    CHECK(rig.system.open_now == 0);
    CHECK(rig.output->size() == 3);
    rig.cancelled.clear();
    rig.owned->run(rig.cancelled);
    CHECK(rig.output->size() == 6);
    CHECK(rig.system.calls.size() == 2);
}

// ---- USB cameras

TEST_CASE("a saved usb camera opens at its place, and its list is kept") {
    Rig rig{std::string("uvc:Eye Cam@dev-1")};
    rig.uvc_list = {{3, "Eye Cam", "dev-1"}};
    rig.system.values = {{cv::CAP_PROP_FOURCC, kMjpg}, {cv::CAP_PROP_FRAME_WIDTH, 640},
                         {cv::CAP_PROP_FRAME_HEIGHT, 480}, {cv::CAP_PROP_FPS, 120.0}};
    const LogLines logged;
    rig.start();
    rig.steps(5);
    REQUIRE(rig.system.calls.size() == 1);
    CHECK(rig.system.calls[0].address == "3");
    CHECK(rig.output->size() == 5);
    CHECK(rig.owned->status() == CameraState::Connected);
    CHECK(rig.system.sets == std::vector<std::pair<int, double>>{{cv::CAP_PROP_FOURCC, kMjpg}});  // a frame rate would bring YUY2 back
    CHECK(logged.count("UVC profile: 640x480 @ 120.0 fps, format=MJPG (MJPG accepted=True)") == 1);
    rig.uvc.list();
    CHECK(rig.uvc_asked == 1);  // the other eye looks next
}

TEST_CASE("a driver that rejects the MJPG request does not fail the open") {
    const LogLines logged;
    Rig rig{0};
    rig.system.get_throws = true;
    rig.start();
    rig.steps(1);
    CHECK(rig.output->size() == 1);
    CHECK(logged.count("Could not request MJPG from the USB camera") == 1);
}

TEST_CASE("a usb camera that is not there is looked for in a fresh list") {
    Rig rig{std::string("uvc:Eye Cam@dev-1")};
    rig.uvc_list = {{0, "Webcam", "dev-9"}};
    rig.start();
    rig.steps(1);
    CHECK(rig.owned->status() == CameraState::Disconnected);
    CHECK(rig.system.calls.empty());
    rig.uvc_list = {{1, "Eye Cam", "dev-1"}};
    rig.steps(5);  // nothing within 3 s
    CHECK(rig.uvc_asked == 1);
    rig.now += 3.0;
    rig.steps(1);
    CHECK(rig.uvc_asked == 2);
    CHECK(rig.output->size() == 1);
}

TEST_CASE("a usb camera at a new address is stored once frames arrive") {
    Rig rig{std::string("uvc:Eye Cam@dev-old")};
    rig.uvc_list = {{1, "Eye Cam", "dev-new"}};
    bool frames = false;
    rig.system.reads = [&](cv::Mat& image) {
        image.create(4, 4, CV_8UC3);
        return frames;
    };
    rig.start();
    rig.steps(1);
    CHECK_FALSE(rig.owned->take_uvc_rebind());
    CHECK(rig.store.get()->right_eye.capture_source == CaptureSource(std::string("uvc:Eye Cam@dev-new")));
    frames = true;
    rig.steps(2);
    CHECK(rig.output->size() == 2);
    CHECK(rig.system.calls.size() == 2);  // its own change of the address is no change of source
    CHECK(rig.owned->take_uvc_rebind());
    CHECK_FALSE(rig.owned->take_uvc_rebind());
}

TEST_CASE("the claim on a usb camera ends with it") {
    Rig rig{std::string("uvc:Eye Cam@dev-1")};
    rig.uvc_list = {{1, "Eye Cam", "dev-1"}};
    rig.start();
    rig.steps(1);
    CHECK_FALSE(rig.uvc.resolve("Eye Cam", "dev-2", nullptr));
    CHECK(rig.streams.others(nullptr, 9, rig.now).size() == 1);
    rig.owned->close();
    CHECK(rig.uvc.resolve("Eye Cam", "dev-2", nullptr));
    CHECK(rig.streams.others(nullptr, 9, rig.now).empty());
}

#ifdef __linux__
TEST_CASE("a linux camera opens by its path through V4L2") {
    Rig rig{std::string("uvc:Eye Cam@/dev/v4l/by-id/usb-Eye")};
    rig.uvc_list = {{2, "Eye Cam", "/dev/v4l/by-id/usb-Eye"}};
    rig.start();
    rig.steps(1);
    REQUIRE(rig.system.calls.size() == 1);
    CHECK(rig.system.calls[0].address == "/dev/v4l/by-id/usb-Eye");
    CHECK(rig.system.calls[0].backend == cv::CAP_V4L2);
}
#endif

// ---- A second USB camera that will not open

TEST_CASE("two healthy usb cameras get no message and the usual profile") {
    UsbRig rig([](int) { return true; });
    CHECK(rig.conflicts(5) == std::vector<bool>(5, false));
    CHECK(rig.asked_mjpg() == std::vector{false});
    CHECK(rig.system.calls[0].backend == cv::CAP_DSHOW);
    CHECK(rig.system.sets.size() == 1);
    CHECK(rig.uvc_asked == 0);  // listing devices can disturb a running camera
}

TEST_CASE("a usb camera that keeps failing beside a running one is reported") {
    const LogLines logged;
    UsbRig rig([](int) { return false; });
    CHECK(rig.conflicts(5) == std::vector{false, false, true, true, true});
    CHECK(rig.uvc_asked == 1);
    CHECK(logged.count("USB camera 2 is connected but failed to open 3 times") == 1);
    // Plain opens go on; every other one after the message asks for MJPG
    CHECK(rig.asked_mjpg() == std::vector{false, false, false, true, false});
}

TEST_CASE("the failing usb camera opens as MJPG and is then left alone") {
    UsbRig rig([](int) { return false; }, true);
    CHECK(rig.conflicts(8) == std::vector{false, false, true, false, false, false, false, false});
    REQUIRE(rig.system.calls.size() == 4);
    CHECK(rig.system.calls[3].params ==
          std::vector<int>{cv::CAP_PROP_FRAME_WIDTH, 640, cv::CAP_PROP_FRAME_HEIGHT, 480, cv::CAP_PROP_FOURCC, kMjpg});
    CHECK(rig.system.sets.empty());
    CHECK(rig.owned->status() == CameraState::Connected);
}

TEST_CASE("usb failures with another cause are not reported") {
    SUBCASE("it opened in the end") {
        UsbRig rig([](int opens) { return opens > 2; });
        CHECK(rig.conflicts(5) == std::vector<bool>(5, false));
        CHECK(rig.asked_mjpg() == std::vector{false, false, false});
    }
    SUBCASE("no other camera runs") {
        UsbRig rig([](int) { return false; });
        rig.streams.remove(&rig.sibling);
        CHECK(rig.conflicts(12) == std::vector<bool>(12, false));
    }
    SUBCASE("the other eye uses the same camera") {
        UsbRig rig([](int) { return false; });
        rig.streams.set(&rig.sibling, {2, rig.now, rig.now, {640, 480}});
        CHECK(rig.conflicts(12) == std::vector<bool>(12, false));
    }
    SUBCASE("it is unplugged") {
        UsbRig rig([](int) { return false; }, false, false);
        CHECK(rig.conflicts(12) == std::vector<bool>(12, false));
    }
}

TEST_CASE("the usb message ends when the other camera stops") {
    UsbRig rig([](int) { return false; });
    CHECK(rig.conflicts(3).back());
    rig.streams.remove(&rig.sibling);
    CHECK_FALSE(rig.conflicts(1).back());
}

// ---- Serial trackers

TEST_CASE("serial pictures are cut out of the stream") {
    SerialRig rig;
    const std::string first = jpeg(16, 50), second = jpeg(24, 100), third = jpeg(32, 150);
    // Stale bytes, noise, a picture in three chunks, two in one
    *rig.incoming = {first.substr(0, 40), "noise\xd8\xff", first.substr(0, 100), first.substr(100, 7),
                     first.substr(107) + "\r\n", second + third};
    rig.steps(12);
    const auto frames = rig.frames();
    REQUIRE(frames.size() == 3);
    CHECK(frames[0].image.cols == 16);
    CHECK(frames[1].image.cols == 24);
    CHECK(frames[2].image.cols == 32);
    CHECK(value_of(frames[2].image) == doctest::Approx(150).epsilon(0.02));
    CHECK(frames[2].number == 3);
    CHECK(rig.owned->status() == CameraState::Connected);
    REQUIRE(rig.opened.size() == 1);
    CHECK(rig.opened[0].baud == kSerialBaud);
    CHECK_FALSE(rig.opened[0].exclusive);
}

TEST_CASE("an unplugged serial tracker connects again") {
    SerialRig rig;
    *rig.incoming = {"stale", jpeg(16, 50), "gone"};
    rig.steps(1);
    CHECK(rig.owned->status() == CameraState::Connected);
    rig.steps(1);
    CHECK(rig.owned->status() == CameraState::Disconnected);
    *rig.incoming = {"stale", jpeg(16, 50)};
    rig.steps(1);
    CHECK(rig.owned->status() == CameraState::Connected);
    CHECK(rig.output->size() == 2);
    CHECK(rig.opened.size() == 2);
}

TEST_CASE("a backlog on the serial port is thrown away") {
    SerialRig rig;
    *rig.incoming = {"stale", "\xff", std::string(16384, 'x'), jpeg(24, 50)};
    rig.steps(3);
    const auto frames = rig.frames();
    REQUIRE(frames.size() == 1);
    CHECK(frames[0].image.cols == 24);
}

TEST_CASE("a silent serial tracker does not spin") {
    SerialRig rig;
    *rig.incoming = {"stale", "\xff\xd8"};  // the start of a start
    rig.steps(3);
    CHECK(rig.waits == std::vector<double>(3, 0.001));
    CHECK(rig.owned->status() == CameraState::Connected);
}

TEST_CASE("a corrupted serial picture is dropped") {
    const LogLines logged;
    SerialRig rig;
    *rig.incoming = {"stale", jpeg(16, 50), "\xff\xd8\xff no picture \xff\xd9", jpeg(24, 50)};
    rig.steps(3);
    CHECK(rig.output->size() == 2);
    CHECK(logged.count("Frame drop. Corrupted JPEG.") == 1);
}

// ---- Other sources

TEST_CASE("a pass of the quest wakes the tracker with a blank picture") {
    Rig rig{std::string("hmd://left")};
    std::vector<std::optional<int32_t>> after;
    CameraDeps deps = rig.deps();
    deps.wait_quest_pass = [&](std::optional<int32_t> seq, double timeout) -> std::optional<QuestPass> {
        CHECK(timeout == 0.25);
        after.push_back(seq);
        if (after.size() == 3) return std::nullopt;
        QuestPass pass;
        pass.seq = 40 + static_cast<int32_t>(after.size());
        pass.capture_ts = 7.0;
        return pass;
    };
    rig.start(std::move(deps));
    rig.steps(2);
    CHECK(rig.owned->status() == CameraState::Connected);
    const auto frames = rig.frames();
    REQUIRE(frames.size() == 2);
    CHECK(frames[1].image.size() == cv::Size(192, 192));
    CHECK(frames[1].image.type() == CV_8UC3);
    CHECK(cv::norm(frames[1].image) == 0.0);
    CHECK(frames[1].capture_ts == 7.0);
    rig.steps(1);
    CHECK(rig.owned->status() == CameraState::Connecting);
    CHECK(after == std::vector<std::optional<int32_t>>{std::nullopt, 41, 42});
}

TEST_CASE("pictures of the quest's cameras keep their time") {
    Rig rig{std::string("hmdcam://right")};
    int64_t count = 0;
    CameraDeps deps = rig.deps();
    deps.wait_quest_picture = [&](EyeId eye, std::optional<int64_t> after, double) -> std::optional<QuestStreamPicture> {
        CHECK(eye == EyeId::Right);
        CHECK(after == (count ? std::optional(count) : std::nullopt));
        ++count;
        if (count == 2) return QuestStreamPicture{"junk", count, 2.0};
        return QuestStreamPicture{jpeg(16, 90), count, static_cast<double>(count)};
    };
    rig.start(std::move(deps));
    rig.steps(3);
    const auto frames = rig.frames();
    REQUIRE(frames.size() == 2);
    CHECK(frames[1].capture_ts == 3.0);
    CHECK(frames[1].image.type() == CV_8UC3);
    CHECK(value_of(frames[1].image) == doctest::Approx(90).epsilon(0.02));
}

TEST_CASE("a PSVR2 without pictures says why") {
    Rig rig{std::string("psvr2://")};
    CameraDeps deps = rig.deps();
    deps.new_psvr2_reader = [] {
        Psvr2ReaderDeps reader;
        reader.is_supported = false;
        return std::make_unique<Psvr2Reader>(std::move(reader));
    };
    rig.start(std::move(deps));
    rig.steps(1);
    CHECK(rig.owned->status() == CameraState::Disconnected);
    CHECK(rig.owned->psvr2_problem() == Psvr2Problem::NotSupported);
    rig.set_source(0);
    rig.steps(1);
    CHECK(rig.owned->psvr2_problem() == Psvr2Problem::None);
}

TEST_CASE("a Steam Frame camera reads the shared service while it is the source") {
    std::atomic<int> connected{0}, open{0};
    struct Client final : FrameEyeClient {
        std::atomic<int>& open;
        FrameEyeLayout place;
        mutable std::atomic<uint32_t> index{0};
        explicit Client(std::atomic<int>& open) : open(open) { ++open; }
        ~Client() override { --open; }
        void connect() override {}
        const FrameEyeLayout& layout() const override { return place; }
        double read_fps() const override { return 90.0; }
        uint32_t read_index(EyeId) const override { return index++ / 8 % 8; }
        cv::Mat slot(EyeId eye, uint32_t) const override { return {512, 512, CV_8UC1, cv::Scalar::all(eye == EyeId::Left ? 100 : 200)}; }
        void drain() override {}
    };
    FrameEyeService service([&] { return ++connected, std::make_unique<Client>(open); });
    Rig rig{std::string("frame://right")};
    CameraDeps deps = rig.deps();
    deps.frame_eyes = &service;
    rig.start(std::move(deps));
    for (int i = 0; i < 40 && rig.output->size() < 3; ++i) rig.steps(1);
    CHECK(rig.owned->status() == CameraState::Connected);
    const auto frames = rig.frames();
    REQUIRE(frames.size() == 3);
    CHECK(frames[2].image.type() == CV_8UC3);
    CHECK(value_of(frames[2].image) == doctest::Approx(200).epsilon(0.01));
    CHECK(frames[2].capture_ts > frames[0].capture_ts);
    rig.set_source(std::string("frame://middle"));
    rig.steps(1);
    CHECK(open == 0);
    CHECK(rig.owned->status() == CameraState::Disconnected);
}

TEST_CASE("a video file plays in a loop, no faster than 120 fps") {
    Rig rig{{}};
    const std::string file = paths::to_utf8(rig.dir.path() / "eye.avi");
    {
        cv::VideoWriter writer(file, cv::CAP_OPENCV_MJPEG, kMjpg, 30.0, cv::Size(800, 401));
        REQUIRE(writer.isOpened());
        for (int i = 1; i <= 4; ++i) writer.write(cv::Mat(401, 800, CV_8UC3, cv::Scalar::all(i * 40)));
    }
    rig.set_source(file);
    CameraDeps deps;
    deps.wait = [](const Event& cancelled, double) { return cancelled.is_set(); };
    rig.start(std::move(deps));
    const double started = now_s();
    while (rig.output->size() < 8 && now_s() - started < 10) rig.steps(1);
    CHECK(now_s() - started > 6 / 120.0);
    const auto frames = rig.frames();
    REQUIRE(frames.size() == 8);
    for (int i = 0; i < 8; ++i) {
        CHECK(frames[i].number == i % 4 + 1);
        CHECK(value_of(frames[i].image) == doctest::Approx((i % 4 + 1) * 40).epsilon(0.05));
        CHECK(frames[i].image.size() == cv::Size(680, 340));  // 340.85, cut
    }
}

// ---- Frame delivery

TEST_CASE("a full queue drops its oldest frames, and the pictures are not mixed up") {
    Rig rig{0};
    rig.output = std::make_shared<FrameQueue>(2);
    int value = 0;
    rig.system.reads = [&](cv::Mat& image) {
        image.create(4, 4, CV_8UC3);
        image.setTo(++value);
        return true;
    };
    rig.start();
    // Held, dropped and queued at once
    std::vector<CameraFrame> held;
    for (int round = 0; round < 20; ++round) {
        rig.steps(4);
        const auto frames = rig.frames();
        REQUIRE(frames.size() == 2);
        CHECK(frames[1].number == frames[0].number + 1);
        held.push_back(frames[round % 2]);
    }
    for (const CameraFrame& frame : held) CHECK(value_of(frame.image) == static_cast<double>(frame.number));
}

TEST_CASE("extra queues get their own copy of each frame") {
    Rig rig{0};
    rig.system.reads = [](cv::Mat& image) {
        image.create(4, 4, CV_8UC3);
        image.setTo(9);
        return true;
    };
    Camera& camera = rig.start();
    const auto recorder = std::make_shared<FrameQueue>(5);
    camera.add_extra_output(recorder);
    camera.add_extra_output(recorder);
    CHECK(camera.extra_outputs().size() == 1);
    rig.steps(1);
    const auto tracked = rig.output->try_pop(), recorded = recorder->try_pop();
    REQUIRE((tracked && recorded));
    CHECK(recorder->size() == 0);
    CHECK(recorded->number == tracked->number);
    CHECK(recorded->capture_ts == tracked->capture_ts);
    cv::Mat(tracked->image).setTo(255);  // the tracker draws on its frame
    CHECK(value_of(recorded->image) == 9.0);
    camera.remove_extra_output(recorder);
    rig.steps(1);
    CHECK(recorder->size() == 0);
}

TEST_CASE("the frame rate is the mean over the last 60") {
    Rig rig{0};
    double interval = 0.01;
    rig.system.reads = [&](cv::Mat& image) {
        rig.now += interval;
        image.create(4, 4, CV_8UC3);
        return true;
    };
    rig.output = std::make_shared<FrameQueue>(200);
    rig.start();
    rig.steps(41);
    interval = 0.02;
    rig.steps(60);
    const auto frames = rig.frames();
    CHECK(frames[0].fps == 0.0);
    CHECK(frames[40].fps == doctest::Approx(100.0));
    CHECK(frames[70].fps == doctest::Approx((30 * 100.0 + 30 * 50.0) / 60));
    CHECK(frames[100].fps == doctest::Approx(50.0));
}

TEST_CASE("a queue nobody empties is reported every few seconds") {
    const LogLines logged;
    Rig rig{0};
    rig.system.reads = [&](cv::Mat& image) {
        rig.now += 0.1;
        image.create(4, 4, CV_8UC3);
        return true;
    };
    rig.start();
    rig.steps(100);
    CHECK(logged.count("Capture queue backpressure") == 2);
    CHECK(logged.count("(50 frames since last report)") == 1);
}
