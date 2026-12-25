// The bug report page: a description and the app's logs, encrypted for the developers (contributions/report_window.py)
#pragma once
#include <memory>
#include <string>

#include "contrib/report_session.hpp"
#include "ui/page.hpp"

namespace etvr {

// Its own Close button leads back to the Tracking page
class BugReportPage final : public Page {
public:
    // The session starts when the page is first shown. Without options.details it uses contrib::app_details()
    explicit BugReportPage(AppContext context, contrib::ReportSession::Options options = {});
    ~BugReportPage() override;

    const std::string& title() const override;
    PageStyle style() const override { return {.navigation = false, .help_buttons = false}; }
    void on_show() override;
    void frame(cui_ctx* ctx) override;
    void bottom_row(cui_ctx* ctx) override;

private:
    void form(cui_ctx* ctx);
    void description(cui_ctx* ctx);
    void attachments(cui_ctx* ctx);
    void privacy(cui_ctx* ctx);
    void sent(cui_ctx* ctx);
    void status(cui_ctx* ctx);

    AppContext context_;
    contrib::ReportSession::Options options_;
    std::unique_ptr<contrib::ReportSession> session_;
    bool notice_open_ = false;
    bool notice_to_top_ = false;
    bool focus_ = false;       // the description takes the keyboard once it can be edited
    int field_ = 0;            // counts the times it did
    double copied_until_ = 0;  // the copy button says so until then
};

}  // namespace etvr
