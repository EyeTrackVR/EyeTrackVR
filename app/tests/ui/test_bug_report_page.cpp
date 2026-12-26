#include <memory>
#include <string>

#include "../contrib/fake_service.hpp"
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

struct Screen {
    test::TempConfig settings;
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
        service.config["terms"]["issue"]["text"] = "Notice\n\nWho we are. Us.\n\n- One\n- Two";
        if (offline) answer([](const FakeService::Seen&) { return FakeService::Answer{0, {}, ""}; });
        contrib::ReportSession::Options session;
        session.client = service.client_options(folder.path());
        session.verify = [](const std::string&, const Event&, const auto&) { return std::string("token"); };
        page = std::make_unique<BugReportPage>(AppContext{settings.config, navigator}, std::move(session));
        page->on_show();
    }
    void answer(std::function<std::optional<FakeService::Answer>(const FakeService::Seen&)> with) {
        const std::lock_guard lock(service.mutex);
        service.intercept = std::move(with);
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
    screen.answer([](const FakeService::Seen&) { return FakeService::Answer{503, {}, ""}; });
    screen.click("###send");
    REQUIRE(screen.until([&] { return screen.idle(); }));
    CHECK_FALSE(screen.can_send());
    screen.shot.keep("bug-report-failed");
    screen.click("###agree", test::kCheckboxId);
    screen.click("###transfer", test::kCheckboxId);
    CHECK(screen.can_send());
}

TEST_CASE("a delivered report shows its ID to copy, and a new one starts with an empty form") {
    static std::string clipboard;
    Screen screen;
    cui_platform_iface platform{};
    platform.set_clipboard = [](void*, const char* text) { clipboard = text; };
    cui_set_platform(screen.shot.ctx(), &platform);
    REQUIRE(screen.until([&] { return screen.idle(); }));
    screen.click("###agree", test::kCheckboxId);
    screen.click("###transfer", test::kCheckboxId);
    REQUIRE(screen.can_send());
    screen.click("###send");
    REQUIRE(screen.until([&] { return widget_rect(screen.shot.ctx(), {}, "###copy").w > 0; }));
    screen.shot.keep("bug-report-sent");
    screen.click("###copy");
    REQUIRE(screen.service.submissions.size() == 1);
    CHECK(clipboard == screen.service.submissions.begin()->first);
    CHECK(screen.service.submissions.begin()->second.status == "pending");
    screen.click(tr("bug_report.new_report_btn").c_str());
    REQUIRE(screen.until([&] { return screen.idle(); }));
    CHECK_FALSE(screen.can_send());  // it asks for the consents again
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
    const size_t asked = screen.service.count("GET", "/v1/config");
    CHECK(asked > 0);
    screen.shot.keep("bug-report-offline");
    screen.click("###close");
    CHECK(screen.navigator.page == "tracking");
    screen.answer({});
    screen.page->on_show();
    CHECK(screen.until([&] { return screen.service.count("GET", "/v1/config") > asked; }));
}
