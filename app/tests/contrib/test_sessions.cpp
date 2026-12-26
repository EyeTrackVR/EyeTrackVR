// The Contribute data and Report a bug pages without widgets, against a service on this computer
#include "age_decrypt.hpp"
#include "contrib/contribution_session.hpp"
#include "contrib/report_session.hpp"
#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "doctest.h"
#include "fake_service.hpp"
#include "platform/private_files.hpp"
#include "temp_home.hpp"

using namespace etvr;
using namespace etvr::contrib;
namespace fs = etvr::paths::fs;
using Step = ContributionSession::Step;
using UploadState = ContributionSession::UploadState;
using Answer = FakeService::Answer;
using Seen = FakeService::Seen;

namespace {

void drain_until(const std::function<bool()>& done) {
    for (const double until = now_s() + 10; !done();) {
        REQUIRE(now_s() < until);
        sleep_s(0.002);
        ui_thread::drain();
    }
}
bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

struct FakeEngine final : CaptureEngine {
    CaptureListener listener;
    bool cameras = true, prepared = false, stopped = false;
    std::vector<fs::path> discarded;

    void prepare() override { prepared = true; }
    bool start(bool, CaptureListener calls) override {
        if (!cameras) {
            calls.status("no camera");
            return false;
        }
        listener = std::move(calls);
        return true;
    }
    void stop() override { stopped = true; }
    bool running() const override { return false; }
    void discard(const fs::path& zip) override { discarded.push_back(zip.filename()); }
};

struct Setup {
    private_files::TempDir folder{"etvr-session-"};
    FakeService service;
    const Event no_cancel;

    Setup() {
        i18n::init("en");
        temp_user_data();
    }
    void intercept(std::function<std::optional<Answer>(const Seen&)> with) {
        std::lock_guard lock(service.mutex);
        service.intercept = std::move(with);
    }
};

struct Contribution : Setup {
    FakeEngine engine;
    fs::path capture = folder.path() / "recording.zip";
    std::unique_ptr<ContributionSession> page;

    Contribution() {
        using namespace capture_test;
        write_zip(capture, {{"capture_manifest.json", kManifest}, {kFrameName, frame()}});
    }
    void open() {
        page.reset();
        ContributionSession::Options options;
        options.client = service.client_options(folder.path() / "private");
        options.verify = [](const std::string&, const Event&, const auto&) { return "human"; };
        page = std::make_unique<ContributionSession>(engine, nullptr, options);
        wait();
    }
    void wait() {
        drain_until([&] { return !page->state().busy; });
    }
    void record() {
        page->set_hmd("Test HMD");
        page->start_capture();
        REQUIRE(page->state().capturing);
        engine.listener.finished(capture);
    }
    void agree() {
        page->set_agree(true);
        page->set_agree_sensitive(true);
    }
};

struct Report : Setup {
    std::unique_ptr<ReportSession> page;

    void open() {
        ReportSession::Options options;
        options.client = service.client_options(folder.path() / "issues");
        options.details = [] { return "App: test"; };
        options.verify = [](const std::string&, const Event&, const auto&) { return "human"; };
        page = std::make_unique<ReportSession>(options);
        wait();
    }
    void wait() {
        drain_until([&] { return !page->state().busy; });
    }
    void send() {
        page->set_agree(true);
        page->set_agree_transfer(true);
        REQUIRE(page->can_send());
        page->send();
        CHECK_FALSE((page->state().agree || page->state().agree_transfer));
        wait();
    }
};

}  // namespace

// ---- Contribute data

TEST_CASE_FIXTURE(Contribution, "a recording goes through setup, capture, agreement and upload") {
    open();
    CHECK(engine.prepared);
    CHECK(page->state().availability.empty());
    CHECK(page->state().notice.at(0).text == "18+ private test notice");

    CHECK_FALSE(page->next());  // no headset yet
    CHECK(page->state().status == tr("contributions.status_enter_hmd", {{"max", std::to_string(kMaxHmd)}}));
    page->set_hmd("Test HMD");
    CHECK(page->next());
    CHECK(page->state().step == Step::Capture);
    CHECK_FALSE(page->shows_continue());
    page->start_capture();
    engine.listener.progress(2, 8);
    CHECK(page->state().capture_progress == 0.25);
    page->set_hmd("Ignored while recording");
    engine.listener.finished(capture);

    // Consent is never preselected, and needs both boxes
    CHECK(page->state().step == Step::Agreement);
    CHECK_FALSE((page->state().agree || page->state().agree_sensitive));
    CHECK_FALSE(page->can_upload());
    CHECK(page->upload_hint() == tr("contributions.hint_tick_both"));
    page->set_agree(true);
    CHECK_FALSE(page->can_upload());
    page->set_agree_sensitive(true);
    CHECK(page->can_upload());

    page->start_upload();
    CHECK(page->state().upload == UploadState::Uploading);
    wait();
    CHECK(page->state().upload == UploadState::Complete);
    CHECK(page->state().status.empty());
    CHECK(page->state().upload_progress == 1.0);
    // The app's plaintext recording is given up once sealed
    CHECK(engine.discarded == std::vector<fs::path>{"recording.zip"});
    REQUIRE(page->state().history.size() == 1);
    const auto row = page->state().history[0];
    CHECK(row.id == page->upload_receipt());
    CHECK(row.hmd == "Test HMD");
    CHECK(row.state_text == tr("contributions.state_pending"));
    CHECK(page->can_back_up_receipt());

    // The same recording can't make a second submission
    page->back();
    agree();
    CHECK_FALSE(page->can_upload());
    page->start_over();
    CHECK(page->state().step == Step::Setup);
    CHECK(page->upload_receipt().empty());
}

TEST_CASE_FIXTURE(Contribution, "a cancelled recording doesn't leave the previous one attached") {
    open();
    record();
    page->start_capture();
    CHECK(engine.discarded.size() == 1);
    CHECK_FALSE(page->close());  // stops the recording first
    CHECK(engine.stopped);
    engine.listener.finished(std::nullopt);
    CHECK(page->state().step == Step::Capture);
    CHECK_FALSE(page->shows_continue());
    agree();
    CHECK_FALSE(page->can_upload());
    CHECK(page->close());

    engine.cameras = false;
    page->start_capture();
    CHECK_FALSE(page->state().capturing);
    CHECK(page->state().status == "no camera");
}

TEST_CASE_FIXTURE(Contribution, "offline, the bundled agreement is shown and nothing can be uploaded") {
    intercept([](const Seen&) { return Answer{0, {}, ""}; });
    open();
    std::string text;
    for (const NoticeLine& line : page->state().notice) text += line.text + "\n";
    CHECK(contains(text, "Fovea Labs LLC"));
    CHECK(contains(text, "support@fovea-labs.com"));
    CHECK(page->state().availability == tr("contributions.availability_offline"));
    CHECK(page->state().status.empty());  // the header is enough for a failed service check
    record();
    agree();
    CHECK_FALSE(page->can_upload());
    CHECK(page->upload_hint() == tr("contributions.hint_waiting_service"));
}

TEST_CASE_FIXTURE(Contribution, "full quotas and a closed collection are announced before a recording") {
    service.config["quota_full"] = "daily_quota";
    open();
    CHECK(page->state().availability == tr("contributions.availability_daily_limit"));
    CHECK(page->state().status == tr("contributions.status_daily_limit"));
    record();
    agree();
    CHECK(page->can_upload());  // it waits on this computer
    page->start_upload();
    wait();
    const std::string sid = page->upload_receipt();

    service.config["enabled"] = false;
    open();
    CHECK(page->state().status == tr("contributions.status_collection_closed"));
    CHECK_FALSE(page->can_withdraw(""));
    REQUIRE(page->can_withdraw(sid));
    // Closing the page doesn't end a withdrawal
    Event closed;
    intercept([&](const Seen&) {
        ui_thread::post([&] {
            CHECK_FALSE(page->close());
            closed.set();
        });
        closed.wait_for(10);
        sleep_s(0.25);  // longer than a request takes to notice a pause
        return std::optional<Answer>();
    });
    page->withdraw(sid);
    wait();
    CHECK(page->state().status == tr("contributions.status_withdrawn"));
    CHECK(service.submissions.at(sid).status == "withdrawn");
    CHECK_FALSE(page->can_withdraw(sid));
}

TEST_CASE_FIXTURE(Contribution, "an upload can be paused by closing the page, and resumed in a later session") {
    open();
    record();
    agree();
    Event closed;
    intercept([&](const Seen& request) -> std::optional<Answer> {
        if (request.method != "PUT") return std::nullopt;
        ui_thread::post([&] {
            CHECK_FALSE(page->close());
            closed.set();
        });
        closed.wait_for(10);
        return std::nullopt;
    });
    page->start_upload();
    CHECK_FALSE(page->can_resume_upload());
    wait();
    CHECK(page->state().upload == UploadState::Paused);
    CHECK(page->can_resume_upload());
    const std::string sid = page->upload_receipt();
    intercept({});

    open();
    CHECK(page->can_resume(sid));
    CHECK_FALSE(page->can_refresh(sid));
    page->resume("");
    CHECK(page->state().status == tr("contributions.status_select_first"));
    page->resume(sid);
    CHECK(page->state().step == Step::Upload);
    wait();
    CHECK(page->state().upload == UploadState::Complete);

    service.submissions.at(sid).status = "approved";
    page->refresh(sid);
    wait();
    CHECK(page->state().history.at(0).state == "approved");
}

TEST_CASE_FIXTURE(Contribution, "newer terms are put to the user before a waiting upload goes on") {
    open();
    record();
    agree();
    intercept([](const Seen& request) -> std::optional<Answer> {
        if (request.path == "/v1/submissions") return Answer{429, {{"code", "daily_quota"}}, ""};
        return std::nullopt;
    });
    page->start_upload();
    wait();
    CHECK(contains(page->state().status, "Today's upload limit"));
    intercept({});
    {
        std::lock_guard lock(service.mutex);
        service.config["terms"]["dataset"] = {{"version", "dataset-new"}, {"text", "newer"}};
    }
    for (const bool accepted : {false, true}) {
        page->resume_upload();
        drain_until([&] { return page->state().updated_terms.has_value(); });
        CHECK(page->state().updated_terms->text == "newer");
        page->answer_terms(accepted);
        wait();
        CHECK(page->state().upload == (accepted ? UploadState::Complete : UploadState::Paused));
    }
    // A page that goes away during the question doesn't hang
    record();
    agree();
    page->start_upload();
    page.reset();
}

TEST_CASE_FIXTURE(Contribution, "receipts are backed up and restored, and bug reports are not listed") {
    open();
    record();
    agree();
    page->start_upload();
    wait();
    const std::string sid = page->upload_receipt();
    const fs::path backup = folder.path() / ContributionSession::receipt_file_name(sid);
    page->export_receipt(sid, backup);
    CHECK(page->state().status == tr("contributions.status_receipt_saved"));
    page->import_receipt(backup);
    CHECK(page->state().status == tr("contributions.status_receipt_restore_failed"));
    fs::remove(folder.path() / "private" / (sid + ".json"));
    page->import_receipt(backup);
    CHECK(page->state().status == tr("contributions.status_receipt_restored"));
    CHECK(page->state().selected == sid);

    ContributionClient client(service.client_options(folder.path() / "private"));
    client.prepare_issue("A bug", {}, service.terms("issue"), no_cancel, [](const std::string&, int64_t, int64_t) {});
    open();
    CHECK(page->state().history.size() == 1);
}

// ---- Report a bug

TEST_CASE_FIXTURE(Report, "a refused report is sent again as it was, an edited one replaces it") {
    log::setup("EyeTrackVR");
    log::write(log::Level::Info, "test", "session log line");
    intercept([](const Seen& request) -> std::optional<Answer> {
        if (request.path == "/v1/submissions") return Answer{429, {{"code", "daily_quota"}}, ""};
        return std::nullopt;
    });
    open();
    CHECK(page->state().notice.at(0).text == "18+ issue notice");
    page->set_description(" ");
    page->set_agree(true);
    page->set_agree_transfer(true);
    CHECK_FALSE(page->can_send());
    CHECK(page->send_hint() == tr("bug_report.hint_describe"));
    page->set_description("Camera stops after an hour");
    page->set_agree_transfer(false);
    CHECK_FALSE(page->can_send());
    CHECK(page->send_hint() == tr("bug_report.hint_tick_both"));

    ContributionClient client(service.client_options(folder.path() / "issues"));
    const auto unsent = [&] {
        std::vector<std::string> ids;
        for (const Receipt& receipt : client.receipts())
            if (!is_finished(receipt.state)) ids.push_back(receipt.id);
        return ids;
    };
    send();
    CHECK(page->state().status == tr("contributions_service.issue_quota_daily"));
    const std::vector<std::string> first = unsent();
    REQUIRE(first.size() == 1);
    send();
    CHECK(unsent() == first);

    page->set_description("Camera stops after an hour (edited)");
    send();
    REQUIRE(unsent().size() == 1);
    CHECK(unsent() != first);
    CHECK(client.read(first[0]).state == "cancelled");
    CHECK_FALSE(fs::exists(client.payload_path(first[0])));

    intercept({});
    const std::string sid = unsent()[0];
    const fs::path bundle = folder.path() / "opened.zip";
    paths::atomic_write(bundle, age_test::decrypt(paths::read_file(client.payload_path(sid)), capture_test::kIdentity));
    const auto members = capture_test::read_zip(bundle);
    CHECK(members.at("description.txt") == "Camera stops after an hour (edited)\n\n--- App details ---\nApp: test");
    CHECK(contains(members.at("log-1.txt"), "session log line"));
    send();
    REQUIRE(page->state().sent);
    CHECK(page->state().sent->id == sid);
    CHECK(page->state().sent->title == tr("bug_report.sent_title"));
    CHECK(page->state().status.empty());
    CHECK(page->state().description.empty());
    page->new_report();
    CHECK_FALSE(page->state().sent);
    CHECK(page->state().description == tr("bug_report.description_template"));
    log::shutdown();
}

TEST_CASE_FIXTURE(Report, "an unreachable service is asked again when the page opens the next time") {
    intercept([](const Seen&) { return Answer{0, {}, ""}; });
    open();
    CHECK(page->state().notice.at(0).text == tr("bug_report.notice_unreachable"));
    CHECK(page->state().status == tr("bug_report.notice_unreachable"));
    CHECK(page->send_hint().empty());
    intercept({});
    page->show();
    CHECK_FALSE(page->close());
    wait();
    page->show();
    wait();
    CHECK(page->state().notice.at(0).text == "18+ issue notice");
    CHECK(page->close());
}

TEST_CASE("the app details name the setup and nothing personal") {
    Settings settings;
    settings.gui_NEXT = true;
    const std::string details = app_details(settings);
    CHECK(details.starts_with("App: "));
    CHECK(contains(details, "\nTracker: NEXT\n"));
    settings.gui_LEAP = true;
    CHECK(contains(app_details(settings), "\nTracker: NEXT\n"));
    settings.gui_NEXT = false;
    CHECK(contains(app_details(settings), "\nTracker: LEAP\n"));
    CHECK(redact(details) == details);
}
