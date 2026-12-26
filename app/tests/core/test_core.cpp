#include <stdexcept>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/sync.hpp"
#include "core/ui_thread.hpp"
#include "core/version_compare.hpp"
#include "doctest.h"

using namespace etvr;

TEST_CASE("every language loads and translates") {
    for (const auto& language : i18n::available_languages()) {
        i18n::init(language.code);
        CHECK(i18n::active_language() == language.code);
        CHECK(tr("nav.tracking") != "nav.tracking");
    }
    i18n::init("xx");
    CHECK(tr("nav.tracking") == "Tracking");
    CHECK(tr("no.such.key") == "no.such.key");
    CHECK(i18n::substitute("{name} has {count}, {{x}} {other}", {{"name", "A{count}"}, {"count", "2"}}) == "A{count} has 2, {x} {other}");
}

TEST_CASE("release names compare") {
    CHECK(compare_app_versions("EyeTrackApp 3.1.1", "v3.1.2") == -1);
    CHECK(compare_app_versions("0.3.0 BETA 8", "0.3.0") == -1);
    CHECK(compare_app_versions("1.0 RC 1", "1.0.0-rc.1.0") == 0);
    CHECK(compare_app_versions("1.0 rc 1.1", "1.0 beta 9") == 1);
    CHECK_FALSE(compare_app_versions("dev", "1.0"));
}

TEST_CASE("UI work runs in order, delayed work when due, and a failure stops nothing") {
    std::string order;
    ui_thread::post([&] { order += "a"; });
    ui_thread::post([] { throw std::runtime_error("x"); });
    ui_thread::post_after(60, [&] { order += "later"; });
    ui_thread::post([&] { order += "b"; });
    ui_thread::drain();
    CHECK(order == "ab");
    CHECK(ui_thread::next_due() > 50);
}

TEST_CASE("setting an event ends waits for other things") {
    Event stop;
    BoundedQueue<int> queue(2);
    double waited = 0;
    std::thread reader([&] {
        const Event::Watch watch(&stop, [&] { queue.wake(); });
        const double start = now_s();
        CHECK_FALSE(queue.pop_for(30));
        waited = now_s() - start;
    });
    sleep_s(0.05);
    stop.set();
    reader.join();
    CHECK(waited < 5);
    // The watch is gone with its thread, and one that comes late runs at once
    stop.clear();
    stop.set();
    int runs = 0;
    { const Event::Watch late(&stop, [&] { runs++; }); }
    { const Event::Watch none(nullptr, [&] { runs++; }); }
    CHECK(runs == 1);
    // A wake does not cost an item, and only ends one wait
    queue.wake();
    queue.push_latest(7);
    CHECK(queue.pop_for(0) == 7);
    CHECK_FALSE(queue.pop_for(0.01));
}

#ifndef _WIN32
TEST_CASE("logging goes on when the terminal is gone") {
    const int kept = dup(STDERR_FILENO);
    close(STDERR_FILENO);
    CHECK_NOTHROW(log::Logger("test").warning("nobody reads this"));
    dup2(kept, STDERR_FILENO);
    close(kept);
}
#endif
