// The Steam Frame's built-in eye cameras
#include <atomic>
#include <bit>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <thread>

#include "camera/frame_eye.hpp"
#include "core/log.hpp"
#include "doctest.h"
#include "platform/private_files.hpp"

#ifdef __linux__
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

using namespace etvr;

namespace {

FrameEyeLayout layout_at(uint32_t base) {
    FrameEyeLayout layout;
    layout.ctrl_base = base;
    return layout;
}
const FrameEyeLayout kLayout = layout_at(0x234000);

// A 16 MB region with a plausible control block at kLayout
std::vector<uint32_t> control_block(float fps = 15.0f, uint32_t idx_l = 1, uint32_t idx_r = 2, uint32_t enable = 0) {
    std::vector<uint32_t> words(kFrameEyeRegionBytes / 4);
    const auto put = [&](uint32_t offset, uint32_t value) { words[(kLayout.ctrl_base + offset) / 4] = value; };
    put(kLayout.fps, std::bit_cast<uint32_t>(fps));
    put(kLayout.idx_l, idx_l);
    put(kLayout.idx_r, idx_r);
    put(kLayout.enables, enable);
    for (uint32_t i = 0; i < 4; ++i) {
        put(kLayout.locks_l + 4 * i, i % 3 ? 4 : 1);
        put(kLayout.locks_r + 4 * i, i % 3 ? 4 : 1);
    }
    return words;
}

// Stands in for dsp_service: pictures whose pixels name the eye and the slot. Shared by all connections
struct Service {
    std::atomic<uint32_t> left{kFrameEyeNotReady}, right{kFrameEyeNotReady};
    std::atomic<bool> gone{false};
    std::atomic<int> connected{0}, open{0};
    std::function<void()> on_connect = [] {};
};

class FakeClient final : public FrameEyeClient {
public:
    explicit FakeClient(Service& service) : service_(service) { ++service_.open; }
    ~FakeClient() override { --service_.open; }
    void connect() override {
        ++service_.connected;
        service_.on_connect();
    }
    const FrameEyeLayout& layout() const override { return kLayout; }
    double read_fps() const override { return 90.0; }
    uint32_t read_index(EyeId eye) const override { return eye == EyeId::Left ? service_.left : service_.right; }
    // Like the DSP: a 400x400 picture at (64, 0), zeros around it, metadata at the start of row 0
    cv::Mat slot(EyeId eye, uint32_t idx) const override {
        slot_ = cv::Mat::zeros(512, 512, CV_8UC1);
        slot_(cv::Rect(64, 0, 400, 400)).setTo((eye == EyeId::Left ? 100 : 200) + static_cast<int>(idx));
        slot_.at<uint8_t>(0, 64) = 1;
        slot_(cv::Rect(0, 0, 6, 1)).setTo(162);
        return slot_;
    }
    void drain() override {
        if (service_.gone.exchange(false)) throw std::runtime_error("dsp_service closed the connection");
    }

private:
    Service& service_;
    mutable cv::Mat slot_;
};

FrameEyeTiming quick() {
    FrameEyeTiming timing;
    timing.retry_min = 0.01;
    timing.check_interval = 0.01;
    return timing;
}

FrameEyeService::ClientFactory clients_of(Service& service) {
    return [&service] { return std::make_unique<FakeClient>(service); };
}

bool wait_for(const std::function<bool()>& condition) {
    const double deadline = now_s() + 5;
    while (!condition()) {
        if (now_s() > deadline) return false;
        sleep_s(0.002);
    }
    return true;
}

}  // namespace

TEST_CASE("frame sources name an eye") {
    CHECK(frame_source_eye(std::string("frame://left")) == EyeId::Left);
    CHECK(frame_source_eye(std::string(" FRAME://right/ ")) == EyeId::Right);
    CHECK_FALSE(frame_source_eye(std::string("frame://middle")));
    CHECK_FALSE(frame_source_eye(std::string("http://etvr-left.local/")));
    CHECK_FALSE(frame_source_eye(0));
    CHECK(is_frame_capture_source(std::string("frame://middle")));
    CHECK_FALSE(is_frame_capture_source(std::string("COM5")));
}

TEST_CASE("only a real control block is accepted") {
    CHECK(validate_layout(control_block(), kLayout) == "");
    CHECK(validate_layout(control_block(15, kFrameEyeNotReady, kFrameEyeNotReady), kLayout) == "");
    CHECK(validate_layout(control_block(240), kLayout) == "");
    CHECK(validate_layout(control_block(0), kLayout) == "fps word is 0x0");
    CHECK(validate_layout(control_block(241), kLayout).find("fps") == 0);
    CHECK(validate_layout(control_block(std::numeric_limits<float>::quiet_NaN()), kLayout).find("fps") == 0);
    CHECK(validate_layout(control_block(15, 9, 1), kLayout) == "index word +0x80 is 0x9");
    CHECK(validate_layout(control_block(15, 1, 1, 7), kLayout) == "enable word +0x48 is 0x7");
    CHECK(validate_layout(control_block(), layout_at(0x124000)) != "");
    CHECK(validate_layout(std::vector<uint32_t>(16), layout_at(0)) == "control words beyond mapping");
    CHECK(validate_layout(control_block(), layout_at(0xE00000)) == "frame ring beyond mapping");
}

TEST_CASE("the picture is found inside its slot") {
    cv::Mat slot = cv::Mat::zeros(512, 512, CV_8UC1);
    CHECK_FALSE(find_image_box(slot));
    slot(cv::Rect(0, 0, 6, 1)).setTo(200);  // metadata only
    CHECK_FALSE(find_image_box(slot));
    slot(cv::Rect(64, 0, 400, 400)).setTo(5);
    CHECK(find_image_box(slot) == cv::Rect(64, 0, 400, 400));
    slot.setTo(0);
    slot(cv::Rect(16, 56, 400, 400)).setTo(5);
    CHECK(find_image_box(slot) == cv::Rect(16, 56, 400, 400));
    slot.setTo(3);
    CHECK(find_image_box(slot) == cv::Rect(0, 0, 512, 512));
    slot.setTo(0);
    slot(cv::Rect(10, 10, 30, 30)).setTo(5);  // too small to be the camera's
    CHECK_FALSE(find_image_box(slot));
}

TEST_CASE("both eyes of a pair share a capture time") {
    EyePairClock clock;
    CHECK(clock.stamp(EyeId::Left, 100.0) == 100.0);
    CHECK(clock.stamp(EyeId::Right, 100.0025) == 100.0);  // the pair's other half
    CHECK(clock.stamp(EyeId::Left, 100.003) == 100.003);  // the next pair
    CHECK(clock.stamp(EyeId::Right, 100.02) == 100.02);
    CHECK(clock.stamp(EyeId::Left, 100.02) == 100.02);
    CHECK(clock.stamp(EyeId::Right, 100.03) == 100.03);  // a late other half is a new pair
}

TEST_CASE("the service publishes cut, upright pictures") {
    Service dsp;
    FrameEyeService service(clients_of(dsp), quick());
    service.subscribe();
    REQUIRE(wait_for([&] { return service.state().camera_fps == 90.0; }));
    dsp.left = 3;
    auto picture = service.latest(EyeId::Left, 0, 5);
    REQUIRE(picture);
    // The left camera's picture is turned by 180 degrees
    CHECK((picture->gray.size() == cv::Size(400, 400) && picture->gray.isContinuous() && picture->seq == 1));
    CHECK((picture->gray.at<uint8_t>(399, 399) == 1 && picture->gray.at<uint8_t>(0, 0) == 103));
    CHECK_FALSE(service.latest(EyeId::Left, 1, 0.03));  // nothing new until the index moves again
    dsp.left = 4;
    dsp.right = 0;
    picture = service.latest(EyeId::Left, 1, 5);
    REQUIRE(picture);
    CHECK((picture->gray.at<uint8_t>(0, 0) == 104 && picture->seq == 2));
    picture = service.latest(EyeId::Right, 0, 5);
    REQUIRE(picture);
    CHECK((picture->gray.at<uint8_t>(0, 0) == 1 && picture->gray.at<uint8_t>(399, 399) == 200));
    CHECK(service.state().streaming);
}

TEST_CASE("pictures already in the ring at connect are skipped") {
    Service dsp;
    dsp.left = 2;
    dsp.right = 5;
    FrameEyeService service(clients_of(dsp), quick());
    service.subscribe();
    REQUIRE(wait_for([&] { return service.state().camera_fps == 90.0; }));
    CHECK_FALSE(service.latest(EyeId::Left, 0, 0.05));
    CHECK_FALSE(service.latest(EyeId::Right, 0, 0));
    dsp.left = 3;
    CHECK(service.latest(EyeId::Left, 0, 5));
}

TEST_CASE("a gap in the pictures waits instead of reconnecting") {
    std::mutex mutex;
    std::string text;
    log::set_sink([&](log::Level, std::string_view, std::string_view line) {
        std::lock_guard lock(mutex);
        text.append(line).append("\n");
    });
    Service dsp;
    auto timing = quick();
    timing.waiting_after = 0.02;
    timing.wait_log_after = 0.05;
    timing.idle_poll = 0.005;
    {
        FrameEyeService service(clients_of(dsp), timing);
        service.subscribe();
        CHECK(wait_for([&] { return service.state().waiting; }));
        CHECK(wait_for([&] {
            std::lock_guard lock(mutex);
            return text.find("headset not worn") != std::string::npos;
        }));
        CHECK(service.state().streaming);
        std::thread wearer([&] {
            for (uint32_t i = 0; i < 40; ++i) {
                dsp.right = i % 8;
                sleep_s(0.005);
            }
        });
        CHECK(service.latest(EyeId::Right, 0, 5));
        CHECK(wait_for([&] { return !service.state().waiting; }));
        wearer.join();
        CHECK(dsp.connected == 1);
    }
    log::set_sink(nullptr);
}

TEST_CASE("the service reconnects when dsp_service goes away or its index makes no sense") {
    Service dsp;
    FrameEyeService service(clients_of(dsp), quick());
    service.subscribe();
    REQUIRE(wait_for([&] { return dsp.connected == 1; }));
    dsp.gone = true;
    CHECK(wait_for([&] { return dsp.connected >= 2; }));
    CHECK(wait_for([&] { return service.state().streaming && dsp.open == 1; }));
    const int before = dsp.connected;
    sleep_s(0.02);  // the new connection has read its first indexes
    dsp.left = 9;
    CHECK(wait_for([&] { return dsp.connected > before; }));
}

TEST_CASE("the last subscriber stops the service, and it can start again") {
    Service dsp;
    FrameEyeService service(clients_of(dsp), quick());
    service.subscribe();
    service.subscribe();
    REQUIRE(wait_for([&] { return service.state().camera_fps == 90.0; }));
    service.unsubscribe();
    CHECK(dsp.open == 1);
    dsp.left = 1;
    CHECK(service.latest(EyeId::Left, 0, 5));
    service.unsubscribe();
    CHECK(dsp.open == 0);
    CHECK_FALSE(service.state().streaming);
    const double started = now_s();
    CHECK_FALSE(service.latest(EyeId::Left, 0, 5));
    CHECK(now_s() - started < 1);

    service.subscribe();
    REQUIRE(wait_for([&] { return dsp.connected == 2 && service.state().streaming; }));
    sleep_s(0.02);
    dsp.left = 2;
    const auto picture = service.latest(EyeId::Left, 1, 5);
    REQUIRE(picture);
    CHECK(picture->seq == 2);  // goes on counting
}

TEST_CASE("connection errors are reported and retried") {
    Service dsp;
    dsp.on_connect = [] { throw std::runtime_error("no dsp_service here"); };
    FrameEyeService service(clients_of(dsp), quick());
    service.subscribe();
    CHECK(wait_for([&] { return dsp.connected >= 2; }));
    CHECK(service.state().last_error == "no dsp_service here");
    CHECK_FALSE(service.state().streaming);
    CHECK_FALSE(service.latest(EyeId::Left, 0, 0.01));
}

TEST_CASE("cameras that are not set up yet are retried quickly") {
    Service dsp;
    std::atomic<bool> ready{false};
    dsp.on_connect = [&] {
        if (!ready) throw EyeCamerasNotReady(true);
    };
    auto timing = quick();
    timing.retry_min = 30;  // a fault's pause would stall the test
    timing.not_ready_retry = 0.01;
    FrameEyeService service(clients_of(dsp), timing);
    service.subscribe();
    CHECK(wait_for([&] { return dsp.connected >= 3; }));
    auto state = service.state();
    CHECK((state.not_ready && state.eye_tracking_off && !state.streaming));
    CHECK(state.last_error == "eye tracking is turned off in SteamVR settings");
    ready = true;
    CHECK(wait_for([&] { return service.state().streaming; }));
    state = service.state();
    CHECK((!state.not_ready && !state.eye_tracking_off && state.last_error.empty()));
}

TEST_CASE("SteamVR's eye tracking setting") {
    const private_files::TempDir dir("etvr-steamvr-");
    const auto file = dir.path() / "steamvr.vrsettings";
    CHECK_FALSE(steamvr_eye_tracking_allowed(file).has_value());
    const auto setting = [&](const char* text) {
        std::ofstream(file) << text;
        return steamvr_eye_tracking_allowed(file);
    };
    CHECK(setting(R"({"steamvr": {"allowEyeTracking": false, "analogGain": 0.1}})") == std::optional(false));
    CHECK(setting(R"({"steamvr": {"allowEyeTracking": true}})") == std::optional(true));
    for (const char* text : {R"({"steamvr": {}})", R"({"steamvr": {"allowEyeTracking": 1}})", R"({"steamvr": 3})", "[]", "{"})
        CHECK_FALSE(setting(text).has_value());
}

#ifndef __linux__
TEST_CASE("there is no dsp_service on this system") { CHECK_THROWS_AS(make_dsp_client()->connect(), std::runtime_error); }
#else

namespace {

// dsp_service itself: a real abstract socket that hands out a memfd, then waits for the request
struct FakeDsp {
    std::string name = "etvr-test-" + std::to_string(getpid()) + "-" + std::to_string(now_ns());
    int memory = memfd_create("dsp", MFD_CLOEXEC);
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    uint32_t request = 99;
    Event hang_up;
    std::thread thread;

    explicit FakeDsp(off_t size = kFrameEyeRegionBytes, bool send_memory = true) {
        REQUIRE(ftruncate(memory, size) == 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path + 1, name.data(), name.size());
        const auto length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
        REQUIRE(bind(listener, reinterpret_cast<sockaddr*>(&address), length) == 0);
        REQUIRE(listen(listener, 1) == 0);
        thread = std::thread([this, send_memory] { serve(send_memory); });
    }
    ~FakeDsp() {
        hang_up.set();
        thread.join();
        close(listener);
        close(memory);
    }
    void put(const void* data, size_t size, off_t at) { REQUIRE(pwrite(memory, data, size, at) == static_cast<ssize_t>(size)); }

    void serve(bool send_memory) {
        const int connection = accept(listener, nullptr, nullptr);
        char byte = 'x';
        iovec part{&byte, 1};
        alignas(cmsghdr) char control[CMSG_SPACE(2 * sizeof(int))] = {};
        msghdr header{};
        header.msg_iov = &part;
        header.msg_iovlen = 1;
        if (send_memory) {
            header.msg_control = control;
            header.msg_controllen = sizeof(control);
            cmsghdr* entry = CMSG_FIRSTHDR(&header);
            entry->cmsg_level = SOL_SOCKET;
            entry->cmsg_type = SCM_RIGHTS;
            entry->cmsg_len = CMSG_LEN(2 * sizeof(int));
            const int fds[2] = {memory, listener};  // the second one is not needed
            std::memcpy(CMSG_DATA(entry), fds, sizeof(fds));
        }
        sendmsg(connection, &header, 0);
        if (recv(connection, &request, sizeof(request), 0) == sizeof(request)) hang_up.wait_for(5);
        close(connection);
    }
};

std::string connect_error(FakeDsp& dsp) {
    try {
        make_dsp_client(dsp.name)->connect();
    } catch (const std::exception& e) {
        return e.what();
    }
    return "";
}

}  // namespace

TEST_CASE("the client against a stand-in dsp_service") {
    FakeDsp dsp;
    auto words = control_block(15, 5, 2);
    const off_t slot = kLayout.ctrl_base + kLayout.ring_r + 2 * kLayout.slot_stride;  // the wearer's left eye
    std::memset(reinterpret_cast<char*>(words.data()) + slot, 7, kLayout.frame_bytes);
    dsp.put(words.data(), kFrameEyeRegionBytes, 0);
    const auto client = make_dsp_client(dsp.name);
    client->connect();
    CHECK(client->layout().ctrl_base == kLayout.ctrl_base);
    CHECK(client->read_fps() == 15.0);
    CHECK((client->read_index(EyeId::Left) == 2 && client->read_index(EyeId::Right) == 5));
    const cv::Mat view = client->slot(EyeId::Left, 2);
    CHECK((view.size() == cv::Size(512, 512) && cv::countNonZero(view != 7) == 0));
    CHECK(cv::countNonZero(client->slot(EyeId::Left, 3)) == 0);
    const uint32_t next = 3;
    dsp.put(&next, 4, kLayout.ctrl_base + kLayout.idx_r);
    CHECK(client->read_index(EyeId::Left) == 3);
    client->drain();
    dsp.hang_up.set();
    CHECK(wait_for([&] {
        try {
            client->drain();
        } catch (const std::runtime_error&) {
            return true;
        }
        return false;
    }));
    CHECK(dsp.request == 0);
}

TEST_CASE("a control block in the memory's upper half is found, with the pictures in the lower one") {
    constexpr off_t kCtrl = 0x80000000;
    FakeDsp dsp(kCtrl + static_cast<off_t>(kFrameEyeRegionBytes));  // sparse
    const auto words = control_block(72, 1, 4);
    dsp.put(words.data(), kFrameEyeRegionBytes, kCtrl);
    const uint8_t pixel = 9;
    dsp.put(&pixel, 1, kLayout.ctrl_base + kLayout.ring_r + 4 * kLayout.slot_stride);
    const auto client = make_dsp_client(dsp.name);
    client->connect();
    CHECK(client->read_fps() == 72.0);
    CHECK(client->read_index(EyeId::Left) == 4);
    CHECK(client->slot(EyeId::Left, 4).at<uint8_t>(0, 0) == 9);
}

TEST_CASE("why there are no cameras is told apart") {
    {
        FakeDsp dsp;  // all zeros: SteamVR has not set it up
        CHECK_THROWS_AS(make_dsp_client(dsp.name)->connect(), EyeCamerasNotReady);
    }
    {
        FakeDsp dsp;
        const auto words = control_block(500);
        dsp.put(words.data(), kFrameEyeRegionBytes, 0);
        CHECK(connect_error(dsp).find("unrecognized dsp_service layout (data+0x234000: fps word") == 0);
    }
    {
        FakeDsp dsp(4096);
        CHECK(connect_error(dsp) == "dsp_service memory is only 4096 bytes");
    }
    {
        FakeDsp dsp(4096, false);
        CHECK(connect_error(dsp) == "dsp_service sent no shared-memory fd");
    }
    CHECK_THROWS_AS(make_dsp_client("etvr-test-nobody")->connect(), std::system_error);
}
#endif
