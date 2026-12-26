// Fetching the browser that stands in for WebKitGTK, with a small archive in its place
#include <algorithm>
#include <functional>

#include "core/paths.hpp"
#include "doctest.h"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/sha256.hpp"
#include "platform/webview_engine.hpp"
#include "platform/zip.hpp"

using namespace etvr;
using namespace etvr::pinned;
namespace fs = paths::fs;

namespace {

struct FakeClient final : http::Client {
    std::string body;
    int status = 200;
    int requests = 0;
    std::function<void()> before_data = [] {};
    http::Response send(const http::Request& request) override {
        ++requests;
        http::Response response;
        response.status = status;
        before_data();
        if (request.cancel && request.cancel->is_set()) throw http::Error(http::ErrorKind::Cancelled, "cancelled");
        for (size_t at = 0; response.ok() && at < body.size(); at += 100) request.on_data(std::string_view(body).substr(at, 100));
        return response;
    }
    std::unique_ptr<http::Stream> open(const http::Request&) override { throw std::logic_error("not used"); }
};

struct Setup {
    private_files::TempDir folder{"etvr-download-"};
    fs::path home = folder.path() / "data" / "webview";
    FakeClient client;
    Release release;
    Event cancel;

    Setup() {
        const fs::path archive = folder.path() / "browser.zip";
        zip::Writer writer(archive);
        writer.add("browser", std::string("\x7f" "ELF") + std::string(500, 'x'));
        writer.add("LICENSE", "terms");
        writer.add("locales/en.pak", "words");
        writer.finish();
        client.body = paths::read_file(archive);
        release = {"browser-v2", "https://example.invalid/browser.zip", sha256_hex(client.body), client.body.size(), "browser"};
    }
    void install() { pinned::install(release, home, cancel, {}, client); }
    // Nothing of a failed installation stays, whatever was there before
    bool empty() const {
        return std::all_of(fs::directory_iterator(home), fs::directory_iterator(),
                           [](const fs::directory_entry& entry) { return entry.path().filename() == "install.lock"; });
    }
};

}  // namespace

TEST_CASE("the browser is downloaded once, with its license, and takes the place of older ones") {
    Setup setup;
    fs::create_directories(setup.home / "browser-v1");
    fs::create_directories(setup.home / "download-killed");
    CHECK(installed(setup.release, setup.home).empty());
    uint64_t last = 0;
    pinned::install(setup.release, setup.home, setup.cancel, [&](uint64_t done, uint64_t total) {
        CHECK(total == setup.release.size);
        CHECK(done > last);
        last = done;
    }, setup.client);
    CHECK(last == setup.release.size);

    const fs::path program = installed(setup.release, setup.home);
    CHECK(program == setup.home / "browser-v2" / "browser");
    CHECK(paths::read_file(setup.home / "browser-v2" / "LICENSE") == "terms");
    CHECK(paths::read_file(setup.home / "browser-v2" / "locales" / "en.pak") == "words");
    if (!os::kIsWindows) {
        CHECK((fs::status(program).permissions() & fs::perms::all) == fs::perms::owner_all);
        CHECK((fs::status(setup.home / "browser-v2" / "LICENSE").permissions() & fs::perms::owner_exec) == fs::perms::none);
    }
    CHECK_FALSE(fs::exists(setup.home / "browser-v1"));
    CHECK_FALSE(fs::exists(setup.home / "download-killed"));

    setup.install();
    CHECK(setup.client.requests == 1);
}

TEST_CASE("a download that is not the pinned file is never installed") {
    Setup setup;
    const std::string genuine = setup.client.body;
    for (const std::string& body :
         {genuine + "x", genuine.substr(0, genuine.size() - 1), std::string(genuine.size(), 'x'), std::string()}) {
        setup.client.body = body;
        CHECK_THROWS_AS(setup.install(), BadDownload);
        CHECK(setup.empty());
    }
    // The right file, but broken
    setup.client.body = "no archive";
    setup.release.sha256 = sha256_hex(setup.client.body);
    setup.release.size = setup.client.body.size();
    CHECK_THROWS_AS(setup.install(), BadDownload);
    CHECK(setup.empty());
}

TEST_CASE("a refused or cancelled download leaves nothing") {
    Setup setup;
    setup.client.status = 404;
    CHECK_THROWS_AS(setup.install(), http::Error);
    CHECK(setup.empty());
    setup.client.status = 200;
    setup.client.before_data = [&] { setup.cancel.set(); };
    CHECK_THROWS_AS(setup.install(), http::Error);
    CHECK(setup.empty());
}

TEST_CASE("both kinds of Linux computer have a browser, from the project that makes it") {
    for (const char* machine : {"x86_64", "aarch64"}) {
        const auto release = webview::engine_release(machine);
        REQUIRE(release);
        CHECK(release->url.starts_with("https://github.com/electron/electron/releases/download/"));
        CHECK(release->sha256.size() == 64);
    }
    CHECK_FALSE(webview::engine_release("riscv64"));
}
