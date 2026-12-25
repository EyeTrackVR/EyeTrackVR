// The overlay's one run at a time, and the recenter request both eyes answer once
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/calibration_state.hpp"
#include "doctest.h"

using namespace etvr;
using namespace etvr::calibration_state;

namespace {

// The state is one per process: each test starts and ends without a request
struct Request {
    ConfigStore store{std::filesystem::temp_directory_path()};
    std::vector<std::function<void()>> timers;

    Request() {
        for (EyeId eye : {EyeId::Left, EyeId::Right}) recenter_leave(eye);
        clear_recenter_shared_centre();
    }
    void press() {
        request_recenter(store, [this](double seconds, std::function<void()> work) {
            CHECK(seconds > kRecenterMaxWaitS);
            timers.push_back(std::move(work));
        });
    }
    bool open() const { return store.get()->settings.gui_recenter_eyes; }
};

}  // namespace

TEST_CASE("one overlay run at a time, and only some can be asked to stop") {
    CHECK_FALSE(overlay_keep_going());
    {
        OverlayRunGuard run(OverlayRun::Smartcal);
        REQUIRE(run);
        CHECK_FALSE(OverlayRunGuard(std::nullopt));
        CHECK(overlay_run() == OverlayRun::Smartcal);
        CHECK(overlay_keep_going());
        request_overlay_stop();
        CHECK_FALSE(overlay_keep_going());
        CHECK(overlay_active());
    }
    CHECK_FALSE(overlay_active());
    OverlayRunGuard centre(std::nullopt);
    request_overlay_stop();
    CHECK(overlay_keep_going());
}

TEST_CASE("pupil trackers: the eye that finishes first waits for the other") {
    Request request;
    request.press();
    const int id = recenter_id();
    request.press();  // already open
    CHECK(recenter_id() == id);
    CHECK(request.timers.size() == 1);

    recenter_arm(EyeId::Left);
    recenter_mark_done(EyeId::Left);
    CHECK(recenter_done(EyeId::Left));
    CHECK_FALSE(recenter_try_finish(request.store, EyeId::Left, true, 0.3));
    CHECK(recenter_in_progress());
    recenter_arm(EyeId::Right);
    recenter_mark_done(EyeId::Right);
    CHECK(recenter_try_finish(request.store, EyeId::Right, true, 0.2));
    CHECK_FALSE(request.open());
    CHECK_FALSE(recenter_in_progress());
    CHECK_FALSE(recenter_leave(EyeId::Left));
}

TEST_CASE("pupil trackers: a missing eye is waited for a second, a single eye for nobody") {
    Request request;
    request.press();
    recenter_arm(EyeId::Left);
    recenter_mark_done(EyeId::Left);
    CHECK(recenter_try_finish(request.store, EyeId::Left, true, kRecenterMaxWaitS));
    request.press();
    recenter_arm(EyeId::Left);
    recenter_mark_done(EyeId::Left);
    CHECK(recenter_try_finish(request.store, EyeId::Left, false, 0.2));
    CHECK_FALSE(request.open());
}

TEST_CASE("a request nobody answers expires, without touching a newer one") {
    Request request;
    request.press();
    recenter_arm(EyeId::Left);
    recenter_mark_done(EyeId::Left);
    request.timers[0]();
    CHECK_FALSE(request.open());
    CHECK(recenter_leave(EyeId::Left));  // its centre still needs saving
    request.press();
    request.timers[0]();
    CHECK(request.open());
    request.timers[1]();
    CHECK_FALSE(request.open());
}

TEST_CASE("NEXT: both eyes of a shared pass take the first one's gaze") {
    Request request;
    request.press();
    const int id = recenter_id();
    recenter_arm_next(EyeId::Left);
    recenter_arm_next(EyeId::Right);
    CHECK_FALSE(recenter_in_progress());
    const auto left = recenter_finish_next(request.store, EyeId::Left, true, id, {0.2, 0.1}, true, 0.3);
    CHECK_FALSE(left.finished);
    REQUIRE(left.centre);
    CHECK(left.centre->x == 0.2);
    CHECK_FALSE(recenter_finish_next(request.store, EyeId::Left, true, id, {0.9, 0.9}, true, 0.4).centre);  // done: it only waits
    const auto right = recenter_finish_next(request.store, EyeId::Right, true, id, {0.3, 0.1}, true, 0.3);
    CHECK(right.finished);
    CHECK(right.centre->x == 0.2);
    CHECK_FALSE(request.open());
    CHECK(recenter_shared_centre()->request == id);

    // The next request takes a new centre; eyes of their own keep their gaze
    request.press();
    recenter_arm_next(EyeId::Left);
    CHECK(recenter_finish_next(request.store, EyeId::Left, false, id + 1, {0.5, 0}, true, 0.2).centre->x == 0.5);
    request.press();
    CHECK_FALSE(recenter_finish_next(request.store, EyeId::Left, false, id + 2, {0.7, 0}, false, 0.2).centre);
}

TEST_CASE("the user hears why an overlay run failed") {
    std::vector<std::string> told;
    set_user_notifier([&](std::string_view key) {
        told.emplace_back(key);
        throw std::runtime_error("the window is gone");
    });
    report_overlay_failure(OverlayFailure::MissingBinary, false, true);
    report_overlay_failure(OverlayFailure::Exited, false, true);
    report_overlay_failure(OverlayFailure::Exited, true, true);  // it had worked: not SteamVR
    report_overlay_failure(OverlayFailure::Other, false, true);
    report_overlay_failure(OverlayFailure::MissingBinary, false, false);
    set_user_notifier(nullptr);
    notify_user("status.no_camera");
    CHECK(told == std::vector<std::string>{"status.overlay_missing", "status.steamvr_not_running"});
}
