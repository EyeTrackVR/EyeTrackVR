// Camera discovery: USB addresses, the camera list, serial and network trackers
#include <algorithm>
#include <atomic>
#include <fstream>
#include <mutex>
#include <system_error>

#include "camera/camera_enum.hpp"
#include "core/sync.hpp"
#include "doctest.h"
#include "platform/private_files.hpp"

using namespace etvr;

namespace {

const std::vector<UvcCamera> kCameras = {{0, "Eye Cam", "dev-left"}, {1, "Eye Cam", "dev-right"}, {2, "Webcam", "dev-web"}};

UvcCameras listing(std::vector<UvcCamera> cameras) {
    return UvcCameras({[cameras] { return cameras; }, [] { return std::vector<int>(); }});
}

void write(const paths::fs::path& file, std::string_view text) {
    paths::fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

// Sends its chunks, one per read
class ChunkPort final : public serial::Port {
public:
    ChunkPort(std::string device, std::vector<std::string> chunks) : device_(std::move(device)), chunks_(std::move(chunks)) {}
    const std::string& device() const override { return device_; }
    size_t available() override { return next_ < chunks_.size() ? chunks_[next_].size() : 0; }
    size_t read(void* out, size_t) override {
        if (next_ == chunks_.size()) return 0;
        const std::string& chunk = chunks_[next_++];
        std::copy(chunk.begin(), chunk.end(), static_cast<char*>(out));
        return chunk.size();
    }
    void discard_input() override {}

private:
    const std::string device_;
    const std::vector<std::string> chunks_;
    size_t next_ = 0;
};

const std::string kJpegStart = "\xff\xd8\xff\xe0";

serial::PortInfo port(std::string device, std::string description, std::optional<int> vid = 0x303A) {
    return {std::move(device), std::move(description), vid, std::nullopt};
}

// Ports that stream JPEGs, except silent ones. Remembers which were opened
struct Ports {
    std::vector<serial::PortInfo> list;
    std::string silent;
    std::mutex mutex;
    std::set<std::string> opened;

    serial::PortLister lister() {
        return [this] { return list; };
    }
    serial::PortOpener opener() {
        return [this](const std::string& device, const serial::PortOptions& options) -> std::unique_ptr<serial::Port> {
            CHECK(options.exclusive);
            CHECK(options.baud == kSerialBaud);
            std::lock_guard lock(mutex);
            opened.insert(device);
            return std::make_unique<ChunkPort>(device, device == silent ? std::vector<std::string>() : std::vector{kJpegStart});
        };
    }
};

using Found = std::vector<std::pair<std::string, std::string>>;

}  // namespace

TEST_CASE("named usb sources round trip") {
    const auto check = [](const std::string& source, const std::string& name, const std::string& address) {
        CHECK(is_uvc_named_source(source));
        CHECK(parse_uvc_named_source(source) == std::pair(name, address));
        if (!address.empty()) CHECK(format_uvc_named_source(name, address) == source);
    };
    check("uvc:Eye Cam@dev-1", "Eye Cam", "dev-1");
    check("uvc:Cam @ Home@\\\\?\\usb#vid_1234", "Cam @ Home", "\\\\?\\usb#vid_1234");  // DirectShow names can hold an "@"
    check("uvc:Nameless", "Nameless", "");
    CHECK_FALSE(is_uvc_named_source(std::string("http://etvr.local/")));
    CHECK_FALSE(is_uvc_named_source(0));
}

TEST_CASE("a saved camera is found again") {
    // After a reorder, by its address
    CHECK(resolve_uvc_address({{0, "Webcam", "dev-web"}, {1, "Eye Cam", "dev-right"}, {2, "Eye Cam", "dev-left"}}, "Eye Cam", "dev-right") ==
          ResolvedUvc{1, "dev-right"});
    // An index counts only while a camera has it, else the name decides
    CHECK(resolve_uvc_address(kCameras, "Webcam", "index:2") == ResolvedUvc{2, "index:2"});
    CHECK(resolve_uvc_address(kCameras, "Webcam", "index:7") == ResolvedUvc{2, "dev-web"});
    CHECK(resolve_uvc_address(kCameras, "Webcam", "index:x") == ResolvedUvc{2, "dev-web"});
    // In another USB port
    CHECK(resolve_uvc_address(kCameras, "Webcam", "dev-web-old") == ResolvedUvc{2, "dev-web"});
    CHECK_FALSE(resolve_uvc_address(kCameras, "Gone", "dev-gone"));
    CHECK_FALSE(resolve_uvc_address(kCameras, "", "dev-gone"));
}

TEST_CASE("an eye does not take the camera of the other one") {
    const int right = 0, left = 0;
    SUBCASE("while it is unplugged itself") {
        UvcCameras cameras = listing({kCameras[1]});
        cameras.claim(&right, "dev-right");
        CHECK_FALSE(cameras.resolve("Eye Cam", "dev-left", &left));
        CHECK(cameras.resolve("Eye Cam", "dev-right", &right));  // its own claim is no obstacle
        cameras.release(&right);
        CHECK(cameras.resolve("Eye Cam", "dev-left", &left) == ResolvedUvc{1, "dev-right"});
    }
    SUBCASE("while two share a name") {
        UvcCameras cameras = listing({{0, "Eye Cam", "dev-left-new"}, kCameras[1]});
        CHECK_FALSE(cameras.resolve("Eye Cam", "dev-left", &left));
        cameras.claim(&right, "dev-right");
        CHECK(cameras.resolve("Eye Cam", "dev-left", &left) == ResolvedUvc{0, "dev-left-new"});
    }
}

TEST_CASE("the camera list is kept for a while") {
    int asked = 0;
    double now = 1000.0;
    UvcCameras cameras({[&] { return std::vector<UvcCamera>{{++asked, "cam", "dev"}}; },
                        [] { return std::vector<int>(); }}, [&] { return now; });
    cameras.list();
    cameras.list();
    CHECK(asked == 1);
    cameras.invalidate();  // a camera wasn't found
    cameras.list();
    CHECK(asked == 2);
    cameras.invalidate();  // too soon after the last one
    cameras.list();
    CHECK(asked == 2);
    cameras.invalidate(true);  // the Scan button
    CHECK(cameras.list().at(0).index == 3);
    now += UvcCameras::kListTtlS;
    cameras.list();
    CHECK(asked == 4);
}

TEST_CASE("cameras the system says nothing about get index addresses") {
    UvcCameras probed({[] { return std::vector<UvcCamera>(); }, [] { return std::vector{0, 3}; }});
    CHECK(probed.list() == std::vector<UvcCamera>{{0, "Camera 0", "index:0"}, {3, "Camera 3", "index:3"}});
    UvcCameras nameless = listing({{4, "", ""}});
    CHECK(nameless.list() == std::vector<UvcCamera>{{4, "Camera 4", "index:4"}});
}

TEST_CASE("a camera is present while the system lists its index or has its file") {
    const private_files::TempDir dir("etvr-uvc-");
    write(dir.path() / "video0", "");
    UvcCameras cameras = listing(kCameras);
    CHECK(cameras.present(2));
    CHECK_FALSE(cameras.present(3));
    CHECK(cameras.present(paths::to_utf8(dir.path() / "video0")));
    CHECK_FALSE(cameras.present(paths::to_utf8(dir.path() / "video1")));
}

TEST_CASE("windows cameras take their device ids in order") {
    CHECK(pair_windows_cameras({"Eye Cam", "OBS Virtual Camera", "Eye Cam", "Eye Cam"},
                               {{"Eye Cam", "USB\\1"}, {"Webcam", "USB\\9"}, {"Eye Cam", "USB\\2"}}) ==
          std::vector<UvcCamera>{{0, "Eye Cam", "USB\\1"}, {1, "OBS Virtual Camera", "index:1"},
                                 {2, "Eye Cam", "USB\\2"}, {3, "Eye Cam", "index:3"}});
}

TEST_CASE("the macOS camera report is read") {
    CHECK(parse_macos_cameras(R"({"SPCameraDataType": [
        {"_name": "FaceTime", "spcamera_model-id": "model", "spcamera_unique-id": "0x14"},
        {"_name": "Eye", "spcamera_model-id": "UVC Camera VendorID_1"},
        {}]})") == std::vector<UvcCamera>{{0, "FaceTime", "0x14"}, {1, "Eye", "UVC Camera VendorID_1"}, {2, "Camera", "Camera"}});
    CHECK(parse_macos_cameras("").empty());
    CHECK(parse_macos_cameras("[1]").empty());
    CHECK(parse_macos_cameras(R"({"SPCameraDataType": [3]})").empty());
}

TEST_CASE("the linux camera list") {
    const private_files::TempDir dir("etvr-v4l-");
    const auto dev = dir.path() / "dev", sys = dir.path() / "sys", by_id = dir.path() / "by-id";
    const auto address = [&](const char* node) { return paths::to_utf8(dev / node); };
    for (const char* node : {"null", "video0", "video1", "video2", "video10", "video"}) write(dev / node, "");
    SUBCASE("leaves out metadata nodes and keeps those it knows nothing about") {
        write(sys / "video0" / "index", "0\n");
        write(sys / "video0" / "name", "Cam\n");
        write(sys / "video1" / "index", "1\n");
        write(sys / "video1" / "name", "Cam\n");
        write(sys / "video2" / "index", "0\n");
        write(sys / "video2" / "name", "\n");
        // The index is the number of the node, not the place in the list
        CHECK(linux_uvc_cameras(dev, sys, by_id) ==
              std::vector<UvcCamera>{{0, "Cam", address("video0")}, {2, "Camera", address("video2")}, {10, "Camera", address("video10")}});
    }
    SUBCASE("prefers the link that survives a replug") {
        paths::fs::create_directories(by_id);
        std::error_code error;
        paths::fs::create_symlink(dev / "video2", by_id / "usb-Eye-video-index0", error);
        paths::fs::create_symlink(dev / "video9", by_id / "usb-Gone-video-index0", error);
        if (!error) CHECK(linux_uvc_cameras(dev, sys, by_id).at(2).address == paths::to_utf8(by_id / "usb-Eye-video-index0"));
    }
    CHECK(linux_uvc_cameras(dir.path() / "nothing", sys, by_id).empty());
}

TEST_CASE("serial ports are compared the way the system names them") {
    if constexpr (os::kIsWindows) {
        CHECK(serial_port_key("com5") == serial_port_key(" COM5 "));
        CHECK(serial_port_key("COM5") != serial_port_key("COM6"));
    } else {
        const private_files::TempDir dir("etvr-ports-");
        const std::string port = paths::to_utf8(dir.path() / "ttyACM1"), link = paths::to_utf8(dir.path() / "eyeleft");
        write(paths::from_utf8(port), "");
        paths::fs::create_symlink("ttyACM1", paths::from_utf8(link));
        CHECK(serial_port_key(link) == serial_port_key(port));
        CHECK(serial_port_key("/dev/ttyETVR0") == "/dev/ttyETVR0");
        CHECK(serial_port_key("/dev/ttyETVR0/") == "/dev/ttyETVR0");
    }
    CHECK(serial_port_key("  ").empty());
}

TEST_CASE("the serial scan leaves configured ports alone") {
    Ports ports;
    ports.list = {port("/dev/ttyETVR0", "ETVR"), port("/dev/ttyETVR1", "ETVR")};
    CHECK(discover_etvr_serial_cameras({std::string("/dev/ttyETVR0"), 0, {}, std::string()}, 1.0, ports.lister(), ports.opener()) ==
          Found{{"ETVR (/dev/ttyETVR1)", "/dev/ttyETVR1"}});
    CHECK(ports.opened == std::set<std::string>{"/dev/ttyETVR1"});
}

TEST_CASE("the serial scan never opens bluetooth ports and labels what streams") {
    Ports ports;
    ports.silent = "/dev/cu.usbserial";
    ports.list = {port("/dev/cu.Bluetooth-Incoming-Port", "n/a", std::nullopt), port("/dev/cu.debug-console", "n/a", std::nullopt),
                  port("/dev/cu.usbmodem2", "/dev/cu.USBmodem2"), port("/dev/cu.usbmodem1", "n/a"), port("/dev/cu.usbserial", "CP2102")};
    CHECK(discover_etvr_serial_cameras({}, 0.05, ports.lister(), ports.opener()) ==
          Found{{"/dev/cu.usbmodem1", "/dev/cu.usbmodem1"}, {"/dev/cu.usbmodem2", "/dev/cu.usbmodem2"}});
    CHECK(ports.opened == std::set<std::string>{"/dev/cu.usbmodem1", "/dev/cu.usbmodem2", "/dev/cu.usbserial"});
}

TEST_CASE("a serial probe looks for the start of a JPEG") {
    const auto sends = [](std::vector<std::string> chunks) {
        return [chunks](const std::string& device, const serial::PortOptions&) { return std::make_unique<ChunkPort>(device, chunks); };
    };
    CHECK(probe_serial_for_jpeg("COM9", 0.5, sends({"boot noise \xff", "\xd8\xff\xe0"})));
    std::vector<std::string> noise(20, std::string(1000, 'x'));
    noise.back().back() = '\xff';
    noise.push_back("\xd8\xff");
    CHECK(probe_serial_for_jpeg("COM9", 0.5, sends(noise)));
    CHECK_FALSE(probe_serial_for_jpeg("COM9", 0.05, sends({})));
    CHECK_FALSE(probe_serial_for_jpeg("COM9", 0.5, [](const std::string&, const serial::PortOptions&) -> std::unique_ptr<serial::Port> {
        throw std::system_error(std::make_error_code(std::errc::permission_denied));
    }));
}

TEST_CASE("network trackers are listed in order, without waiting for a lookup that hangs") {
    const std::vector<std::string> hosts = {"slow.local", "ETVR-Left.local", "gone.local", "ETVR-Right.local"};
    const auto hang = std::make_shared<Event>();
    const auto sources = discover_etvr_mdns_sources(hosts, 0.3, [hang](const std::string& host) {
        if (host == "slow.local") return hang->wait_for(30);
        if (host == "ETVR-Left.local") sleep_s(0.02);
        return host != "gone.local";
    });
    hang->set();
    CHECK(sources == std::vector<std::string>{"http://ETVR-Left.local/", "http://ETVR-Right.local/"});
}
