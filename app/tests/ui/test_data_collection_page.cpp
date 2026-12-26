#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#include "../contrib/fake_service.hpp"
#include "contrib/client.hpp"
#include "doctest.h"
#include "platform/http.hpp"
#include "platform/private_files.hpp"
#include "ui/data_collection_page.hpp"
#include "ui/dialogs.hpp"
#include "ui/shell.hpp"
#include "ui/shot.hpp"

using namespace etvr;
using namespace etvr::contrib;
using test::Shot;
namespace fs = std::filesystem;

namespace {

constexpr cui_id kCheckbox = 0xC0EC0001u;  // cui_checkbox() mixes this into its label's id

struct FakeEngine final : CaptureEngine {
    CaptureListener listener;
    int starts = 0, stops = 0;
    bool overlay = false, active = false;
    void prepare() override {}
    bool start(bool use_overlay, CaptureListener l) override {
        starts++;
        overlay = use_overlay;
        listener = std::move(l);
        return active = true;
    }
    void stop() override { stops++; }
    bool running() const override { return active; }
    void discard(const paths::fs::path&) override {}
    void finish(std::optional<paths::fs::path> zip) {
        active = false;
        listener.finished(std::move(zip));
    }
};

// No connection; remembers what was asked for
struct Offline final : http::Client {
    std::mutex mutex;
    std::vector<std::string> methods;
    http::Response send(const http::Request& request) override {
        const std::lock_guard lock(mutex);
        methods.push_back(request.method);
        throw http::Error(http::ErrorKind::Refused, "offline");
    }
    std::unique_ptr<http::Stream> open(const http::Request&) override { throw http::Error(http::ErrorKind::Refused, "offline"); }
    size_t writes() {
        const std::lock_guard lock(mutex);
        return static_cast<size_t>(std::count_if(methods.begin(), methods.end(), [](const std::string& m) { return m != "GET"; }));
    }
};

struct Tracking final : Page {
    const std::string& title() const override { return tr("nav.tracking"); }
    void frame(cui_ctx*) override {}
};

std::string clipboard;

struct Screen {
    private_files::TempDir folder{"etvr-ui-"};
    FakeEngine engine;
    Offline service;
    std::unique_ptr<ConfigStore> config;
    std::unique_ptr<Shell> shell;
    Shot shot{{.width = 900, .height = 760}};

    explicit Screen(const char* storage = "private", const std::function<void(const fs::path&)>& fill = {}, const FakeService* online = nullptr) {
        dialogs::clear();
        clipboard.clear();
        if (fill) fill(folder.path());
        config = std::make_unique<ConfigStore>(folder.path());
        shell = std::make_unique<Shell>(*config);
        shell->add_page("tracking", std::make_unique<Tracking>());
        ContributionSession::Options options;
        options.client.directory = folder.path() / storage;
        options.client.http = &service;
        if (online) options.client = online->client_options(folder.path() / storage);
        options.verify = [](const std::string&, const Event&, const auto&) { return std::string("human"); };
        shell->add_page(DataCollectionPage::kId, std::make_unique<DataCollectionPage>(shell->context(), engine, options));
        cui_platform_iface platform{};
        platform.set_clipboard = [](void*, const char* text) { clipboard = text; };
        cui_set_platform(shot.ctx(), &platform);
        shell->show(DataCollectionPage::kId);
        run(5);
    }
    ~Screen() {
        shell.reset();
        dialogs::clear();
    }

    void run(int frames) {
        shot.raw_frames([&](cui_ctx* ctx) { shell->frame(ctx); }, frames);
    }
    // Where a control of the page is, by its scopes and id. Empty when it was never drawn
    cui_rect find(std::initializer_list<const char*> scopes, const char* id, cui_id kind = 0) {
        cui_rect rect{};
        shot.raw_frames([&](cui_ctx* ctx) {
            shell->frame(ctx);
            for (const char* scope : scopes) cui_push_id(ctx, scope);
            rect = cui_get_rect(ctx, cui_make_id(ctx, id) ^ kind);
            for (size_t i = 0; i < scopes.size(); i++) cui_pop_id(ctx);
        });
        return rect;
    }
    void click(cui_rect rect) {
        REQUIRE(rect.w > 0);
        shot.move_to(rect);
        run(2);
        shot.press();
        run(1);
        shot.release();
        run(3);
    }
    void step(const char* id) { click(find({"data", "record"}, id)); }
    void past(const char* id) { click(find({"data", "history"}, id)); }
    bool was_shown(const char* id) { return find({"data", "record"}, id).w > 0; }
    void agree() {
        for (const char* box : {"###agree", "###agree-sensitive"}) click(find({"data", "record"}, box, kCheckbox));
    }
    void close() { click(find({}, "###close")); }
    void key(cui_key key) {
        cui_input_key(shot.ctx(), key, true, 0);
        run(2);
        cui_input_key(shot.ctx(), key, false, 0);
        run(2);
    }
    template <class Done>
    bool wait(const Done& done) {
        for (int i = 0; i < 500; i++) {
            run(1);
            if (done()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }
    // The check of the service at the start is over
    void settle() {
        REQUIRE(wait([&] {
            const std::lock_guard lock(service.mutex);
            return !service.methods.empty();
        }));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        run(30);
    }
};

const std::string kSid(32, 'b'), kToken(43, 't');

void add_receipt(const fs::path& folder) {
    fs::create_directories(folder / "private");
    Receipt receipt;
    receipt.api = kService;
    receipt.id = kSid;
    receipt.withdrawal_token = kToken;
    receipt.prepared = "2026-10-20";
    receipt.terms_version = "test";
    receipt.terms_sha256 = receipt.sha256 = std::string(64, 'c');
    receipt.size = 2048;
    receipt.chunk_bytes = 1024;
    receipt.chunks = {std::string(64, 'c'), std::string(64, 'c')};
    receipt.state = "pending";
    receipt.hmd = "Bigscreen Beyond 2e";
    save_receipt(folder / "private" / (kSid + ".json"), receipt);
}

}  // namespace

TEST_CASE("contribute: a headset is asked for, then a recording runs and can be ended by closing the page") {
    Screen screen;
    screen.settle();
    screen.shot.keep("contribute-setup");
    screen.step("###next");  // refused, and the field has the keyboard now
    CHECK(screen.find({"data", "record"}, "###start").w <= 0);
    screen.shot.type("My HMD");
    screen.run(2);
    screen.step("###next");
    screen.shot.keep("contribute-ready");
    screen.step("###start");
    CHECK(screen.engine.starts == 1);
    CHECK(screen.engine.overlay);

    screen.engine.listener.status(tr("data_collection_prompts.look_left"));
    screen.engine.listener.progress(3, 12);
    screen.run(2);
    screen.shot.keep("contribute-recording");
    screen.close();
    CHECK(screen.engine.stops == 1);
    CHECK(screen.shell->current() == DataCollectionPage::kId);
    screen.engine.finish(std::nullopt);
    screen.run(2);
    screen.close();
    CHECK(screen.shell->current() == "tracking");
}

TEST_CASE("contribute: a finished recording leads to the agreement, and nothing is sent without both consents and the service") {
    Screen screen;
    screen.settle();
    screen.step("###next");
    screen.shot.type("My HMD");
    screen.run(2);
    screen.step("###next");
    screen.step("###start");
    const fs::path zip = screen.folder.path() / "recording.zip";
    std::ofstream(zip) << "recording";
    screen.engine.finish(zip);
    screen.run(30);
    screen.shot.keep("contribute-agreement");
    screen.step("###upload");
    screen.agree();
    screen.step("###upload");
    screen.run(10);
    CHECK(screen.service.writes() == 0);
    CHECK(fs::exists(zip));
    CHECK_FALSE(screen.was_shown("###pause"));  // the Upload step was never shown
}

TEST_CASE("contribute: an upload can be paused and resumed, and ends with a receipt to back up") {
    FakeService service;
    Event uploading, paused;
    service.intercept = [&](const FakeService::Seen& request) -> std::optional<FakeService::Answer> {
        if (request.method == "PUT") {
            uploading.set();
            paused.wait_for(10);
        }
        return std::nullopt;
    };
    Screen screen("private", {}, &service);
    REQUIRE(screen.wait([&] { return service.count("GET", "/v1/config") == 1; }));
    screen.run(60);
    screen.step("###next");
    screen.shot.type("My HMD");
    screen.run(2);
    screen.step("###next");
    screen.step("###start");
    const fs::path zip = screen.folder.path() / "recording.zip";
    capture_test::write_zip(zip, {{"capture_manifest.json", capture_test::kManifest}, {capture_test::kFrameName, capture_test::frame()}});
    screen.engine.finish(zip);
    screen.run(30);
    screen.agree();
    screen.step("###upload");
    REQUIRE(screen.wait([&] { return uploading.is_set(); }));
    screen.shot.keep("contribute-uploading");
    screen.step("###pause");
    paused.set();
    REQUIRE(screen.wait([&] { return screen.was_shown("###resume"); }));
    CHECK(service.submissions.begin()->second.status == "uploading");
    screen.shot.keep("contribute-upload-paused");
    const float beside_resume = screen.find({"data", "record"}, "###new").x;
    screen.step("###resume");
    REQUIRE(screen.wait([&] { return service.count("POST", "/complete") == 1; }));
    // The page is done once the button is back, now without Resume before it
    REQUIRE(screen.wait([&] { return screen.find({"data", "record"}, "###new").x < beside_resume; }));
    screen.run(30);
    CHECK(service.submissions.begin()->second.status == "pending");
    screen.shot.keep("contribute-upload-complete");
    // The headset is still filled in. A button does nothing while the session is busy, so click again
    CHECK(screen.wait([&] {
        for (const char* button : {"###new", "###next", "###start"}) {
            if (screen.engine.starts < 2) screen.step(button);
        }
        return screen.engine.starts == 2;
    }));
}

TEST_CASE("contribute: a past contribution's ID is copied, and withdrawing asks first") {
    Screen screen("private", add_receipt);
    screen.settle();
    const cui_rect tabs = screen.find({"data"}, "tabs");
    screen.click({tabs.x + tabs.w - 30, tabs.y, 10, tabs.h});
    screen.run(20);
    const cui_rect table = screen.find({"data", "history"}, "contributions");
    screen.click({table.x + 120, table.y + 48, 10, 10});
    screen.shot.keep("contribute-history");
    screen.past("###copy");
    CHECK(clipboard == kSid);

    screen.past("###withdraw");
    CHECK(dialogs::active());
    screen.key(CUI_KEY_ENTER);  // No, also with the keyboard on the Withdraw button behind
    screen.run(30);
    CHECK_FALSE(dialogs::active());
    CHECK(screen.service.writes() == 0);

    screen.past("###withdraw");
    screen.run(10);
    screen.key(CUI_KEY_TAB);
    screen.key(CUI_KEY_TAB);
    screen.key(CUI_KEY_ENTER);
    CHECK(screen.wait([&] { return screen.service.writes() > 0; }));
}

// Without a window the page asks for the path in a dialog of its own, as on a desktop that has none
TEST_CASE("contribute: a receipt is saved to a new file and restored on another computer") {
    const private_files::TempDir elsewhere("etvr-ui-");
    const fs::path& away = elsewhere.path();
    const auto type_path = [](Screen& screen, const fs::path& file) {
        screen.run(20);
        for (const auto& [key, mods] : {std::pair{CUI_KEY_A, int{CUI_MOD_PRIMARY}}, std::pair{CUI_KEY_BACKSPACE, 0}}) {
            cui_input_key(screen.shot.ctx(), key, true, mods);
            screen.run(1);
            cui_input_key(screen.shot.ctx(), key, false, 0);
            screen.run(1);
        }
        screen.shot.type(paths::to_utf8(file).c_str());
        screen.run(2);
        screen.shot.keep("contribute-file-dialog");
        screen.key(CUI_KEY_ENTER);
        screen.run(30);
    };
    const auto show_history = [](Screen& screen) {
        const cui_rect tabs = screen.find({"data"}, "tabs");
        screen.click({tabs.x + tabs.w - 30, tabs.y, 10, tabs.h});
        screen.run(20);
    };
    const auto pick_first = [](Screen& screen) {
        const cui_rect table = screen.find({"data", "history"}, "contributions");
        screen.click({table.x + 120, table.y + 48, 10, 10});
    };
    {
        Screen screen("private", add_receipt);
        screen.settle();
        show_history(screen);
        pick_first(screen);
        std::ofstream(away / "taken.json") << "mine";
        screen.past("###save");
        type_path(screen, away / "taken.json");  // refused: the dialog stays
        CHECK(fs::file_size(away / "taken.json") == 4);
        type_path(screen, away / "receipt");
        CHECK(fs::exists(away / "receipt.json"));
    }
    {
        Screen screen;
        screen.settle();
        show_history(screen);
        screen.shot.keep("contribute-history-empty");
        screen.past("###restore");
        type_path(screen, away / "receipt.json");
        screen.past("###copy");  // the restored one is selected
        CHECK(clipboard == kSid);
    }
}

TEST_CASE("contribute: without its private folder the page says so and returns to tracking") {
    Screen screen("file/private", [](const fs::path& folder) { std::ofstream(folder / "file") << "x"; });
    CHECK(dialogs::active());
    CHECK(screen.shell->current() == "tracking");
}
