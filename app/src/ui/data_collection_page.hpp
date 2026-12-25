// Contribute data: record a guided session, agree, upload it, and manage past contributions
// (contributions/window.py; the logic is in contrib/contribution_session)
#pragma once
#include <memory>
#include <opencv2/core/mat.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "contrib/capture_engine.hpp"
#include "contrib/contribution_session.hpp"
#include "contrib/notice.hpp"
#include "ui/file_dialog.hpp"
#include "ui/page.hpp"

namespace etvr {

// The page "data". The cameras must run as on the Tracking page while it is shown, so they can be recorded
class DataCollectionPage final : public Page {
public:
    static constexpr const char* kId = "data";

    // Opens nothing: the session starts when the page is first shown. engine must outlive the page. options are for tests
    DataCollectionPage(AppContext context, contrib::CaptureEngine& engine, contrib::ContributionSession::Options options = {});
    // Ends a recording or pauses an upload, and waits for its thread
    ~DataCollectionPage() override;

    const std::string& title() const override;
    PageStyle style() const override { return {.in_navigation = false, .navigation = false}; }
    void on_show() override;
    void on_hide() override { shown_ = false; }
    void frame(cui_ctx* ctx) override;
    void bottom_row(cui_ctx* ctx) override;

private:
    using Session = contrib::ContributionSession;

    // Near the smallest window's height some things go beside each other
    static bool is_low(cui_ctx* ctx) { return cui_viewport_size(ctx).y < 640; }

    void header(cui_ctx* ctx);
    void tabs(cui_ctx* ctx, cui_tabs_variant look);
    void footer(cui_ctx* ctx);
    void terms_dialog(cui_ctx* ctx);

    // data_collection_steps.cpp
    void steps(cui_ctx* ctx);
    void setup_step(cui_ctx* ctx);
    void headset_field(cui_ctx* ctx, cui_size width);
    void capture_step(cui_ctx* ctx);
    void agreement_step(cui_ctx* ctx);
    void consents(cui_ctx* ctx);
    void upload_step(cui_ctx* ctx);
    void step_buttons(cui_ctx* ctx);

    // data_collection_history.cpp
    void history(cui_ctx* ctx);
    void history_table(cui_ctx* ctx);
    void history_buttons(cui_ctx* ctx);
    void restore_button(cui_ctx* ctx);
    void withdraw(const std::string& sid);
    void export_receipt(const std::string& sid);
    void import_receipt();

    // While something runs, everything but stopping it is off
    bool blocked() const { return session_->state().busy || session_->state().capturing; }

    AppContext context_;
    contrib::CaptureEngine& engine_;
    const Session::Options options_;
    std::unique_ptr<Session> session_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);  // for answers that come after the page is gone
    FileDialog files_;
    bool shown_ = false;

    cv::Mat logo_[2];  // dark, light
    std::optional<Session::Step> shown_step_;
    std::string shown_notice_;
    int hmd_field_ = 0;       // the headset field's id
    bool focus_hmd_ = false;  // it takes the keyboard in the next frame

    struct UpdatedTerms {
        contrib::Terms terms;
        std::vector<contrib::NoticeLine> lines;
        bool agree = false, agree_sensitive = false;
        bool open = true;
    };
    std::optional<UpdatedTerms> updated_terms_;
};

}  // namespace etvr
