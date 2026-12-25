#include <atomic>
#include <memory>
#include <string>

#include "contrib/client.hpp"
#include "core/clock.hpp"
#include "core/ui_thread.hpp"
#include "doctest.h"
#include "platform/private_files.hpp"
#include "ui/bug_report_page.hpp"
#include "ui/page_test.hpp"
#include "ui/shot.hpp"

using namespace etvr;
using test::widget_rect;

namespace {

// Publishes a notice; everything after that finds no network
struct FakeService final : http::Client {
    bool offline = false;
    std::atomic<int> configs{0}, others{0};
    http::Response send(const http::Request& request) override {
        const bool config = request.url.find("/v1/config") != std::string::npos;
        (config ? configs : others)++;
        if (offline || !config) throw http::Error(http::ErrorKind::HostNotFound, "no network");
        http::Response response;
        response.status = 200;
        response.body = Json{{"protocol", contrib::kProtocol},
                             {"enabled", true},
                             {"recipients", contrib::pinned_recipients(contrib::kService)},
                             {"chunk_bytes", 8192},
                             {"max_bytes", {{"dataset", 131072}, {"issue", 65536}}},
                             {"terms",
                              {{"dataset", {{"version", "dataset-test"}, {"text", "18+ dataset notice"}}},
                               {"issue", {{"version", "issue-test"}, {"text", "Notice\n\nWho we are. Us.\n\n- One\n- Two"}}}}},
                             {"issue_quota_full", nullptr}}
                            .dump();
        return response;
    }
    std::unique_ptr<http::Stream> open(const http::Request&) override { return nullptr; }
};

struct Screen {
    test::TempConfig settings{"bug-report"};
    private_files::TempDir folder{"etvr-reports-"};
    FakeService service;
    test::FakeNavigator navigator;
    test::Shot shot;
    std::unique_ptr<BugReportPage> page;
    const test::Shot::Build build = [this](cui_ctx* ctx) {
        const auto window = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL});
        page->frame(ctx);
        const auto row = ui::row(ctx, {.width = CUI_FILL, .pad = 8, .gap = 8});
        page->bottom_row(ctx);
    };

    explicit Screen(const test::ShotOptions& options = {.width = 900, .height = 760}, bool offline = false) : shot(options) {
        service.offline = offline;
        contrib::ReportSession::Options session;
        session.client.directory = folder.path();
        session.client.http = &service;
        session.verify = [](const std::string&, const Event&, const auto&) { return std::string("token"); };
        page = std::make_unique<BugReportPage>(AppContext{settings.config, navigator}, std::move(session));
        page->on_show();
    }
    template <class Done> bool until(const Done& done) {
        for (const double end = now_s() + 10; !done(); sleep_s(0.002)) {
            if (now_s() > end) return false;
            frames();
        }
        return true;
    }
    void frames(int count = 1) {
        for (int i = 0; i < count; i++) {
            ui_thread::drain();
            shot.frames(build);
        }
    }
    void click(const char* id, cui_id salt = 0) { shot.click(widget_rect(shot.ctx(), {}, id, salt), build); }
    // Drawn in the full accent colour: a ticked box, or the main button. Paler while disabled
    bool lit(const char* id, cui_id salt = 0) {
        frames(30);
        const cui_rect rect = widget_rect(shot.ctx(), {}, id, salt);
        const cui_color accent = theme::palette(false).accent;
        const cv::Vec4b pixel = shot.pixels().at<cv::Vec4b>(static_cast<int>(rect.y + 3), static_cast<int>(rect.x + 9));
        return pixel == cv::Vec4b(accent.r, accent.g, accent.b, 255);
    }
    bool can_send() { return lit("###send"); }
    // Nothing runs: the boxes work
    bool idle() { return lit("###bug_report.include_details", test::kCheckboxId); }
};

}  // namespace

TEST_CASE("a report needs both consents, and asks for them again after a failure") {
    Screen screen;
    REQUIRE(screen.until([&] { return screen.idle(); }));
    CHECK_FALSE(screen.can_send());
    screen.click("###agree", test::kCheckboxId);
    CHECK_FALSE(screen.can_send());
    screen.click("###transfer", test::kCheckboxId);
    CHECK(screen.can_send());
    screen.click("###send");
    REQUIRE(screen.until([&] { return screen.service.others > 0; }));
    REQUIRE(screen.until([&] { return screen.idle(); }));
    CHECK_FALSE(screen.can_send());
    screen.shot.keep("bug-report-failed");
    screen.click("###agree", test::kCheckboxId);
    screen.click("###transfer", test::kCheckboxId);
    CHECK(screen.can_send());
}

TEST_CASE("a report without a text can't be sent") {
    Screen screen;
    REQUIRE(screen.until([&] { return screen.idle(); }));
    // No click: the description takes the keyboard once the notice is there
    cui_input_key(screen.shot.ctx(), CUI_KEY_A, true, CUI_MOD_PRIMARY);
    screen.frames();
    cui_input_key(screen.shot.ctx(), CUI_KEY_A, false, CUI_MOD_PRIMARY);
    screen.shot.key(CUI_KEY_BACKSPACE, screen.build);
    screen.click("###agree", test::kCheckboxId);
    screen.click("###transfer", test::kCheckboxId);
    CHECK_FALSE(screen.can_send());
    screen.page->on_show();  // so does coming back
    screen.frames(2);
    screen.shot.type("It stops");
    CHECK(screen.can_send());
}

TEST_CASE("without a connection the page says so, closes, and asks again when it opens") {
    Screen screen({.width = 720, .height = 540, .language = "de"}, true);
    REQUIRE(screen.until([&] { return screen.idle(); }));
    CHECK(screen.service.configs == 1);
    screen.shot.keep("bug-report-offline");
    screen.click("###close");
    CHECK(screen.navigator.page == "tracking");
    screen.service.offline = false;
    screen.page->on_show();
    CHECK(screen.until([&] { return screen.service.configs == 2; }));
}
