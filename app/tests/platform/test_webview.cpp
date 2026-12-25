// What the control function's thread and the window's thread do with each other, on a window without a screen
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

#include "doctest.h"
#include "platform/webview_worker.hpp"

using namespace etvr;
using webview::ScriptResult;

namespace {

class FakeWindow final : public webview::WindowBase {
public:
    void run_loop() {
        while (!finished()) {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [this] { return woken_ || !work_.empty(); });
            woken_ = false;
            auto work = std::exchange(work_, {});
            lock.unlock();
            for (auto& item : work) item();
        }
    }
    void wake() override {
        {
            std::lock_guard lock(mutex_);
            woken_ = true;
        }
        changed_.notify_all();
    }

    std::optional<std::string> url = "https://service.example/challenge";
    std::vector<ScriptResult> results;
    bool answers = true;
    int closes = 0;

protected:
    void on_window_thread(std::function<void()> work) override {
        {
            std::lock_guard lock(mutex_);
            work_.push_back(std::move(work));
        }
        changed_.notify_all();
    }
    std::optional<std::string> page_url() override { return url; }
    void evaluate(const std::string&, ScriptDone done) override {
        if (!answers) return close_window();
        done(results.front());
        results.erase(results.begin());
    }
    void close_window() override {
        if (closes++ == 0) mark_closed();
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool woken_ = false;
    std::deque<std::function<void()>> work_;
};

void run(FakeWindow& window, const std::function<void(webview::Window&)>& control) {
    webview::Worker worker(window, control);
    window.run_loop();
    worker.finish();
}

}  // namespace

TEST_CASE("the control function asks the page and closes the window") {
    FakeWindow window;
    window.results = {{ScriptResult::Kind::Failed, ""}, {ScriptResult::Kind::Other, ""}, {ScriptResult::Kind::Text, "token"}};
    run(window, [&](webview::Window& w) {
        CHECK(!w.wait_closed(0));
        CHECK(w.current_url() == "https://service.example/challenge");
        CHECK_THROWS_AS(w.run_js("1"), std::runtime_error);
        CHECK(!w.run_js("1"));
        CHECK(w.run_js("1") == "token");
        w.close();
        CHECK(w.wait_closed(5));
        CHECK(!w.current_url());
        CHECK_THROWS_AS(w.run_js("1"), std::runtime_error);
        w.close();
    });
    CHECK(window.closes >= 1);
}

TEST_CASE("there is no address before the first page") {
    for (const auto& url : {std::optional<std::string>(), std::optional<std::string>("about:blank")}) {
        FakeWindow window;
        window.url = url;
        run(window, [](webview::Window& w) {
            CHECK(!w.current_url());
            w.close();
        });
    }
}

TEST_CASE("closing the window ends a question that is still open") {
    FakeWindow window;
    window.answers = false;
    run(window, [](webview::Window& w) { CHECK_THROWS_AS(w.run_js("1"), std::runtime_error); });
}

TEST_CASE("what the control function throws closes the window and comes out") {
    FakeWindow window;
    CHECK_THROWS_AS(run(window, [](webview::Window&) { throw std::logic_error("x"); }), std::logic_error);
    CHECK(window.closes == 1);
}
