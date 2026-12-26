#include "ui/data_collection_page.hpp"

#include <algorithm>
#include <opencv2/imgproc.hpp>
#include <utility>

#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "ui/contribution_text.hpp"
#include "ui/dialogs.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace {

const log::Logger logger("ui");

constexpr float kSide = 24;         // as the shell's rows
constexpr float kMaxWidth = 960;    // longer lines are hard to read
constexpr float kLogoSize = 40, kSmallLogoSize = 28;

}  // namespace

DataCollectionPage::DataCollectionPage(AppContext context, contrib::CaptureEngine& engine, Session::Options options)
    : context_(context), engine_(engine), options_(std::move(options)) {}

DataCollectionPage::~DataCollectionPage() = default;

const std::string& DataCollectionPage::title() const { return tr("contributions.window_title"); }

void DataCollectionPage::on_show() {
    shown_ = true;
    if (session_) return;
    try {
        const auto changed = [this] {
            // The upload waits for an answer to the new terms
            if (session_ && !shown_ && session_->state().updated_terms) context_.navigator.show(kId);
        };
        session_ = std::make_unique<Session>(engine_, changed, options_);
    } catch (const paths::fs::filesystem_error& e) {
        logger.warning("Contribution storage could not be used: {}", e.code().message());
    } catch (const std::exception&) {  // its text may hold private paths
        logger.warning("Contribution storage could not be used");
    }
    if (session_) return;
    dialogs::show_message(tr("data_collection.storage_error_title"), tr("data_collection.storage_error"));
    context_.navigator.show("tracking");
}

void DataCollectionPage::frame(cui_ctx* ctx) {
    if (!session_) return;
    {
        const auto centre = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER});
        const auto page = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL, .max_width = kMaxWidth + 2 * kSide,
                                           .pad_top = is_low(ctx) ? 10.0f : 14.0f, .pad_right = kSide, .pad_left = kSide,
                                           .gap = is_low(ctx) ? 6.0f : 10.0f});
        header(ctx);
        if (!is_low(ctx)) tabs(ctx, CUI_TABS_UNDERLINE);
        if (session_->state().tab == Session::Tab::Record)
            steps(ctx);
        else
            history(ctx);
        footer(ctx);
    }
    terms_dialog(ctx);
    files_.frame(ctx);
}

void DataCollectionPage::header(cui_ctx* ctx) {
    const bool light = theme::is_light(ctx), low = is_low(ctx);
    cv::Mat& logo = logo_[light];
    if (logo.empty()) {
        // On the dark theme the tile has the page's colour, so space around the mark would only make it smaller
        logo = icons::logo_tile(paths::resource("assets/images/logo.png"), static_cast<int>(kLogoSize) * 3, light ? 0.14 : 0.04);
        cv::cvtColor(logo, logo, cv::COLOR_RGBA2BGRA);
    }
    // As high as with the line under the title, so the page doesn't move when it goes
    const auto row = ui::row(ctx, {.width = CUI_FILL, .min_height = low ? 44.0f : 48.0f, .gap = 12});
    ui::image(ctx, light ? "logo-light" : "logo-dark", logo, 1, {.width = low ? kSmallLogoSize : kLogoSize});
    {
        const auto texts = ui::column(ctx, {.width = CUI_FILL, .gap = 2});
        ui::heading(ctx, tr("contributions.header_title"), low ? 17.0f : 20.0f);
        const std::string& availability = session_->state().availability;
        if (!availability.empty()) ui::muted(ctx, availability, {.size = 13, .width = CUI_FILL});
    }
    if (low) tabs(ctx, CUI_TABS_PILL);
}

void DataCollectionPage::tabs(cui_ctx* ctx, cui_tabs_variant look) {
    const char* names[] = {tr("contributions.tab_record").c_str(), tr("contributions.tab_history").c_str()};
    const int shown = static_cast<int>(session_->state().tab);
    int index = shown;
    const cui_tabs_opts opts{.variant = look};
    cui_tabs_ex(ctx, "tabs", names, 2, &index, &opts);
    if (index != shown) session_->set_tab(static_cast<Session::Tab>(index));
}

void DataCollectionPage::footer(cui_ctx* ctx) {
    const auto lines = ui::column(ctx, {.width = CUI_FILL, .gap = 6});
    ui::separator(ctx);
    // Only for errors and live progress
    const std::string& status = session_->state().status;
    if (!status.empty()) ui::text(ctx, status, {.width = CUI_FILL});
    ui::muted(ctx, tr("contributions.privacy_contact"), {.width = CUI_FILL});
}

void DataCollectionPage::bottom_row(cui_ctx* ctx) {
    if (!session_) return;
    if (ui::button(ctx, tr("contributions.close_btn"), {.id = "close"}) && session_->close()) context_.navigator.show("tracking");
}

// The agreement changed before a resumed upload
void DataCollectionPage::terms_dialog(cui_ctx* ctx) {
    const std::optional<contrib::Terms>& asked = session_->state().updated_terms;
    if (asked && (!updated_terms_ || !updated_terms_->open || !(updated_terms_->terms == *asked))) {
        updated_terms_ = UpdatedTerms{*asked, contrib::layout_notice(asked->text, true)};
        ui::drop_focus(ctx);
    }
    if (!updated_terms_) return;
    UpdatedTerms& shown = *updated_terms_;
    if (!asked) shown.open = false;  // paused meanwhile

    const cui_vec2 window = cui_viewport_size(ctx);
    const cui_dialog_opts opts{.width = std::min(700.0f, window.x - 40), .persistent = true};
    const bool was_open = shown.open;
    if (!cui_dialog_begin(ctx, tr("contributions.updated_terms_title").c_str(), &shown.open, &opts)) {
        updated_terms_.reset();  // it has faded out
        if (asked) session_->answer_terms(false);
        return;
    }
    ui::notice(ctx, "updated-notice", shown.lines, CUI_PX(std::clamp(window.y - 300, 160.0f, 420.0f)));
    ui::checkbox(ctx, tr("contributions.consent_agreement"), shown.agree, {.id = "agree", .wrap = true});
    ui::checkbox(ctx, tr("contributions.consent_sensitive"), shown.agree_sensitive, {.id = "agree-sensitive", .wrap = true});
    cui_dialog_footer_begin(ctx);
    const bool both = shown.agree && shown.agree_sensitive;
    const bool accepted = ui::button(ctx, tr("contributions.continue_btn"), {.look = ui::Look::Accent, .enabled = both, .id = "accept"});
    cui_dialog_footer_end(ctx);
    cui_dialog_end(ctx);
    if (!was_open) return;
    if (accepted || cui_key_pressed(ctx, CUI_KEY_ESCAPE)) shown.open = false;
    if (!shown.open) session_->answer_terms(accepted);
}

}  // namespace etvr
