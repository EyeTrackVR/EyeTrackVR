#include <limits>
#include <mutex>
#include <set>

#include "doctest.h"
#include "osc/babble_input.hpp"
#include "osc_test_util.hpp"
#include "support.hpp"

using namespace etvr;
using namespace std::string_literals;
using vrcft::Shape;

namespace {

struct BabbleTest {
    using Call = std::pair<FaceShapes, bool>;
    int port;
    BabbleInput input;
    mutable std::mutex mutex;
    std::vector<Call> calls;
    net::UdpSocket app;

    explicit BabbleTest(int on_port, BabbleTiming timing = {0.02, 0.2, 0.05})
        : port(on_port), input(port,
                               [this](const FaceShapes& shapes, bool active) {
                                   std::lock_guard lock(mutex);
                                   calls.emplace_back(shapes, active);
                               },
                               timing) {
        input.start();
    }
    ~BabbleTest() { input.stop(); }
    std::vector<Call> seen() const {
        std::lock_guard lock(mutex);
        return calls;
    }
    void send(const std::string& address, double value) {
        app.send_to({net::kLoopback, static_cast<uint16_t>(port)}, osc::encode_message(address, {value}));
    }
    bool becomes(BabbleState state) const {
        return wait_until([&] { return input.state() == state; });
    }
};

FaceShapes read(const std::string& address, const OscArgs& args) { return babble::read_shapes(osc::encode_message(address, args)); }

}  // namespace

TEST_CASE("Babble's names become the shapes of its VRCFaceTracking module") {
    CHECK(read("/jawOpen", {0.5}) == FaceShapes{{Shape::JawOpen, 0.5}});
    CHECK(read("/my/prefix/tongueOut", {0.5}) == FaceShapes{{Shape::TongueOut, 0.5}});
    CHECK(read("/mouthShrugUpper", {0.5}) == FaceShapes{{Shape::MouthRaiserUpper, 0.5}});
    CHECK(read("/mouthLeft", {0.5}) == FaceShapes{{Shape::MouthUpperLeft, 0.5}, {Shape::MouthLowerLeft, 0.5}});
    CHECK(read("/mouthFunnel", {0.5}).size() == 4);
    CHECK(read("/jawOpen", {1.5}) == FaceShapes{{Shape::JawOpen, 1.0}});
    CHECK(read("/jawOpen", {-0.5}) == FaceShapes{{Shape::JawOpen, 0.0}});
    CHECK(read("/jawOpen", {std::numeric_limits<double>::quiet_NaN()}).empty());
    CHECK(read("/jawOpen", {"open"s}).empty());
    CHECK(read("/jawOpen", {}).empty());
    CHECK(read("/LeftEyeX", {0.5}).empty());  // EyeTrackVR does the eyes
    CHECK(babble::read_shapes("not osc").empty());
    CHECK(babble::neutral_shapes().size() == 55);
    for (const auto& [shape, value] : babble::neutral_shapes()) {
        CHECK(value == 0);
        CHECK_FALSE(vrcft::is_eye_param("v2/" + std::string(vrcft::kShapeNames[static_cast<size_t>(shape)])));
    }
}

TEST_CASE("silence and stopping put the mouth back to neutral") {
    BabbleTest t(osc_test::free_udp_port());
    CHECK(t.becomes(BabbleState::Waiting));
    CHECK(wait_until([&] {  // the port may not be bound yet
        t.send("/jawOpen", 0.5);
        return !t.seen().empty();
    }));
    CHECK(t.seen()[0] == BabbleTest::Call{{{Shape::JawOpen, 0.5}}, true});
    CHECK(t.input.state() == BabbleState::Receiving);
    const BabbleTest::Call neutral{babble::neutral_shapes(), false};
    CHECK(wait_until([&] {  // its eyes keep coming: still no mouth
        t.send("/LeftEyeX", 0.5);
        return t.seen().back() == neutral;
    }));
    CHECK(t.input.state() == BabbleState::Waiting);
    t.send("/jawOpen", 0.25);
    CHECK(t.becomes(BabbleState::Receiving));
    t.input.stop();
    CHECK(t.seen().back() == neutral);
    CHECK(t.input.state() == BabbleState::Off);
    net::UdpSocket free_again;
    CHECK_NOTHROW(free_again.bind(net::kLoopback, static_cast<uint16_t>(t.port)));
}

TEST_CASE("the packets of one camera frame arrive together") {
    BabbleTest t(osc_test::free_udp_port());
    CHECK(wait_until([&] {
        t.send("/tongueOut", 0.5);
        return !t.seen().empty();
    }));
    const auto newest_has_all = [&t] {
        const FaceShapes shapes = t.seen().back().first;
        return shapes.contains(Shape::JawOpen) && shapes.contains(Shape::TongueUp) && shapes.at(Shape::JawOpen) == 0.75;
    };
    CHECK(wait_until([&] {
        t.send("/jawOpen", 0.5);
        t.send("/tongueUp", 0.5);
        t.send("/jawOpen", 0.75);
        sleep_s(0.02);
        return newest_has_all();
    }));
}

TEST_CASE("a port in use is tried again") {
    auto other = std::make_unique<net::UdpSocket>();
    other->bind(net::kLoopback, 0);
    BabbleTest t(other->local().port);
    CHECK(t.becomes(BabbleState::Blocked));
    other.reset();
    CHECK(t.becomes(BabbleState::Waiting));
    t.send("/jawOpen", 0.5);
    CHECK(wait_until([&] { return !t.seen().empty(); }));

    BabbleTest impossible(70000);
    CHECK(impossible.becomes(BabbleState::Blocked));
}

TEST_CASE("Babble is offered only when nothing sends its mouth") {
    const auto offered = [](const std::function<void(Settings&)>& change, std::set<std::string> running) {
        Settings settings;
        change(settings);
        return babble::should_offer(settings, [&running](std::string_view name) { return running.contains(std::string(name)); });
    };
    const auto defaults = [](Settings&) {};
    CHECK(offered(defaults, {"Babble_App"}));
    CHECK(offered(defaults, {"Baballonia.Desktop"}));
    CHECK_FALSE(offered(defaults, {}));
    CHECK_FALSE(offered(defaults, {"Babble_App", "VRCFaceTracking"}));
    CHECK_FALSE(offered([](Settings& s) { s.gui_babble = true; }, {"Babble_App"}));
    CHECK_FALSE(offered([](Settings& s) { s.gui_babble_offer = false; }, {"Babble_App"}));  // the user said no
    CHECK_FALSE(offered([](Settings& s) { s.gui_pyvrcft = false; }, {"Babble_App"}));
}
