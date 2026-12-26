// Both ends of the human check, without a browser window
#include <fstream>
#include <thread>

#include "contrib/client.hpp"
#include "contrib/verification.hpp"
#include "core/clock.hpp"
#include "core/log.hpp"
#include "doctest.h"
#include "platform/net.hpp"
#include "platform/os.hpp"
#include "platform/webview_engine.hpp"

using namespace etvr;
using namespace etvr::contrib;
using nlohmann::json;

namespace {

constexpr const char* kPage = "https://verify.example/challenge?embedded=1";

struct FakeHelper final : process::Child {
    std::optional<int> code;
    bool stopped = false;
    int pid() const override { return 1; }
    std::optional<int> poll() override { return code; }
    std::optional<int> wait(double) override { return code; }
    void terminate() override {
        stopped = true;
        if (!code) code = -15;
    }
    void kill() override { terminate(); }
};

// Verifies with a helper that does work(port, nonce) once started
struct Check {
    std::shared_ptr<FakeHelper> helper = std::make_shared<FakeHelper>();
    std::vector<std::string> command;
    std::thread other_end;
    Event cancel;
    // Helpers that find no browser engine before the one above
    int without_engine = 0;
    int installs = 0;
    std::function<bool()> install = [] { return true; };
    std::vector<std::string> texts;  // of the progress

    std::string run(std::function<void(uint16_t, const std::string&)> work) {
        const auto progress = [&](const std::string& text, int64_t, int64_t) { texts.push_back(text); };
        const auto spawn = [&](const process::SpawnOptions& options) {
            if (without_engine-- > 0) {
                auto ended = std::make_shared<FakeHelper>();
                ended->code = kNoEngineExit;
                return ended;
            }
            command = options.args;
            const auto port = static_cast<uint16_t>(std::stoi(command.at(command.size() - 2)));
            other_end = std::thread(work, port, command.back());
            return helper;
        };
        return verify_in_app("https://verify.example/", cancel, progress, spawn, [&](const Event&, const auto& downloaded) {
            ++installs;
            for (const uint64_t done : {0, 1, 500, 1000}) downloaded(done, 1000);
            return install();
        });
    }
    ~Check() {
        if (other_end.joinable()) other_end.join();
    }
};

void reply(uint16_t port, const std::string& text) { net::TcpSocket::connect(net::kLoopback, port, 3).send_all(text); }

struct FakeWindow final : webview::Window {
    std::vector<std::optional<std::string>> urls;  // the last one stays
    std::string token = "page-token";
    int not_ready = 0;
    bool closed = false;
    int polls = 0;

    bool wait_closed(double) override { return closed || ++polls > 50; }
    std::optional<std::string> current_url() override {
        const auto url = urls.front();
        if (urls.size() > 1) urls.erase(urls.begin());
        return url;
    }
    std::optional<std::string> run_js(const std::string&) override {
        if (not_ready-- > 0) throw std::runtime_error("loading");
        return token;
    }
    void close() override { closed = true; }
};

}  // namespace

TEST_CASE("a helper's reply counts only with the right nonce and a token of a sane size") {
    const std::string nonce = "right";
    CHECK(verified_reply({{"nonce", nonce}, {"token", "abc"}}, nonce) == "abc");
    CHECK(verified_reply({{"nonce", nonce}, {"token", std::string(2048, 'x')}}, nonce)->size() == 2048);
    for (const json& bad : {json{{"nonce", "wrong"}, {"token", "abc"}}, json{{"nonce", ""}, {"token", "abc"}}, json{{"nonce", 1}, {"token", "abc"}},
                            json{{"token", "abc"}}, json{{"nonce", nonce}, {"token", ""}}, json{{"nonce", nonce}, {"token", 5}},
                            json{{"nonce", nonce}, {"token", std::string(2049, 'x')}}, json::array({1}), json(), json(json::value_t::discarded)})
        CHECK_FALSE(verified_reply(bad, nonce));
}

TEST_CASE("the check waits for the genuine reply and then ends the helper") {
    Check check;
    CHECK(check.run([](uint16_t port, const std::string& nonce) {
              reply(port, "not json\n");
              reply(port, json{{"nonce", "guess"}, {"token", "forged"}}.dump() + "\n");
              reply(port, std::string(5000, 'x'));
              reply(port, json{{"nonce", nonce}, {"token", "genuine"}}.dump() + "\n");
          }) == "genuine");
    CHECK(check.helper->stopped);
    REQUIRE(check.command.size() >= 4);
    CHECK(check.command[check.command.size() - 4] == kVerificationFlag);
    CHECK(check.command[check.command.size() - 3] == "https://verify.example");
    CHECK(check.command.back().size() == 43);
}

TEST_CASE("cancelling the check ends the helper") {
    Check check;
    CHECK_THROWS_AS(check.run([&](uint16_t, const std::string&) { check.cancel.set(); }), Paused);
    CHECK(check.helper->stopped);
}

TEST_CASE("a helper that ends or can't start is a failure, and the log says why") {
    std::string logged;
    log::set_sink([&](log::Level, std::string_view, std::string_view text) { logged += text; });
    Check check;
    check.helper->code = 1;
    CHECK_THROWS_AS(check.run([](uint16_t, const std::string&) {}), Error);
    CHECK(logged.find("exit code 1") != std::string::npos);
    CHECK_THROWS_AS(verify_in_app("https://verify.example", check.cancel, {},
                                  [](const process::SpawnOptions&) -> std::shared_ptr<process::Child> {
                                      throw std::system_error(std::make_error_code(std::errc::no_such_file_or_directory));
                                  }),
                    Error);
    log::set_sink(nullptr);
}

TEST_CASE("the helper's own warnings reach the app's log, but not what its libraries print") {
    if (!os::kIsLinux) return;
    std::string logged;
    log::set_sink([&](log::Level, std::string_view, std::string_view text) { logged += text; });
    Event cancel;
    CHECK_THROWS_AS(verify_in_app("https://verify.example", cancel, {},
                                  [](const process::SpawnOptions& options) {
                                      std::ofstream(options.output_file) << "Gtk: page data\n[WARNING] no sandbox here\n";
                                      auto helper = std::make_shared<FakeHelper>();
                                      helper->code = 1;
                                      return helper;
                                  }),
                    Error);
    log::set_sink(nullptr);
    CHECK(logged.find("no sandbox here") != std::string::npos);
    CHECK(logged.find("page data") == std::string::npos);
}

TEST_CASE("without a browser engine one is downloaded, once, and the check goes on") {
    const auto genuine = [](uint16_t port, const std::string& nonce) {
        reply(port, json{{"nonce", nonce}, {"token", "genuine"}}.dump() + "\n");
    };
    Check check;
    check.without_engine = 1;
    CHECK(check.run(genuine) == "genuine");
    CHECK(check.installs == 1);
    CHECK(check.texts.size() == 4);  // 0, 50 and 100 percent, then the check
    Check none;
    none.without_engine = 2;
    CHECK_THROWS_AS(none.run(genuine), Error);
    CHECK(none.installs == 1);
}

TEST_CASE("a download that fails says so and one that is cancelled pauses the upload") {
    const auto never = [](uint16_t, const std::string&) {};
    Check check;
    const auto fails = [&](std::function<bool()> install) {
        check.without_engine = 1;
        check.install = std::move(install);
    };
    fails([] { return false; });  // no build for this computer
    CHECK_THROWS_AS(check.run(never), Error);
    fails([]() -> bool { throw http::Error(http::ErrorKind::HostNotFound, "offline"); });
    CHECK_THROWS_AS(check.run(never), Error);
    fails([]() -> bool { throw pinned::BadDownload("checksum"); });
    CHECK_THROWS_AS(check.run(never), Error);
    fails([]() -> bool { throw http::Error(http::ErrorKind::Cancelled, "cancelled"); });
    CHECK_THROWS_AS(check.run(never), Paused);
}

TEST_CASE("the window hands over the token once the page has one, then closes") {
    FakeWindow window;
    window.urls = {std::nullopt, "about:blank", kPage};
    window.not_ready = 2;
    net::TcpListener listener;
    collect_token(window, kPage, listener.port(), "nonce");
    auto connection = listener.accept(1);
    REQUIRE(connection);
    std::string line;
    REQUIRE(connection->read_line(line, 1));
    CHECK(json::parse(line) == json{{"nonce", "nonce"}, {"token", "page-token"}});
    CHECK(window.closed);
}

TEST_CASE("the window closes without a token when the page leaves the challenge") {
    for (const char* url : {"https://attacker.example/", "https://verify.example/challenge", "https://verify.example/challenge?embedded=1#x"}) {
        FakeWindow window;
        window.urls = {url};
        net::TcpListener listener;
        collect_token(window, kPage, listener.port(), "nonce");
        CHECK(window.closed);
        CHECK_FALSE(listener.accept(0));
    }
}
