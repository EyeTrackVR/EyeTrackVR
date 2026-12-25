#include "ui/bug_report_page.hpp"

#include <utility>

#include "contrib/bundles.hpp"
#include "contrib/unicode_text.hpp"
#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "ui/contribution_text.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace {

constexpr float kSide = 24;  // as the shell's bottom row
constexpr float kMaxWidth = 960 + 2 * kSide;  // as on the contribution page: longer lines are hard to read
constexpr float kDescriptionMin = 176, kDescriptionLess = 120, kNoticeMin = 150;  // less: beside the open notice
constexpr double kCopiedS = 1.5;
constexpr size_t kIdShown = 8;

void divider(cui_ctx* ctx) {
    const auto box = ui::column(ctx, {.width = CUI_FILL, .pad_y = 4});
    ui::separator(ctx);
}

}  // namespace

BugReportPage::BugReportPage(AppContext context, contrib::ReportSession::Options options)
    : context_(context), options_(std::move(options)) {
    if (!options_.details) options_.details = [&config = context_.config] { return contrib::app_details(config.get()->settings); };
}

BugReportPage::~BugReportPage() = default;

const std::string& BugReportPage::title() const { return tr("bug_report.title"); }

void BugReportPage::on_show() {
    if (session_)
        session_->show();
    else
        session_ = std::make_unique<contrib::ReportSession>(options_);
    focus_ = true;
}

void BugReportPage::frame(cui_ctx* ctx) {
    if (!session_) return;
    const auto centre = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER});
    const auto page = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL, .max_width = kMaxWidth});
    if (session_->state().sent)
        sent(ctx);
    else
        form(ctx);
    status(ctx);
    ui::separator(ctx);
}

void BugReportPage::form(cui_ctx* ctx) {
    const cui_scroll_opts area{.id = "form", .width = CUI_FILL, .height = CUI_FILL, .fade_edges = true};
    cui_scroll_begin(ctx, &area);
    {
        // As tall as the area where it fits: the description and the open notice share the height that is left
        const auto content = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL, .pad_top = 20, .pad_right = kSide, .pad_bottom = 16,
                                              .pad_left = kSide, .gap = 10});
        {
            const auto header = ui::column(ctx, {.width = CUI_FILL, .gap = 4});
            ui::heading(ctx, tr("bug_report.title"), 20);
            ui::muted(ctx, tr("bug_report.intro"), {.size = 13, .width = CUI_FILL});
        }
        ui::gap(ctx, 2);
        description(ctx);
        ui::gap(ctx, 2);
        attachments(ctx);
        divider(ctx);
        privacy(ctx);
    }
    cui_scroll_end(ctx);
}

void BugReportPage::description(cui_ctx* ctx) {
    const contrib::ReportSession::State& state = session_->state();
    const float least = notice_open_ ? kDescriptionLess : kDescriptionMin;
    const auto box = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL, .min_height = least, .gap = 8});
    const size_t length = contrib::unicode::length(contrib::unicode::strip(state.description));  // as the session counts it
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 12});
        ui::heading(ctx, tr("bug_report.description_heading"), 15);
        ui::spacer(ctx);
        if (length > contrib::kMaxDescription)  // why Send report is unavailable
            ui::text(ctx, std::to_string(length) + " / " + std::to_string(contrib::kMaxDescription),
                     {.size = 12, .color = CUI_COLOR_DANGER, .tabular = true});
    }
    // A greyed out field loses the keyboard, and only a new one takes it
    const bool focus = focus_ && !state.busy;
    if (focus) {
        focus_ = false;
        field_++;
    }
    const auto field = ui::id_scope(ctx, field_);
    std::string text = state.description;
    const ui::EntryOpts opts{.enabled = !state.busy, .focus = focus, .max_length = 4 * contrib::kMaxDescription};
    if (ui::text_area(ctx, "description", text, -1, opts).changed) session_->set_description(std::move(text));
}

void BugReportPage::attachments(cui_ctx* ctx) {
    const contrib::ReportSession::State& state = session_->state();
    const auto box = ui::column(ctx, {.width = CUI_FILL, .gap = 8});
    ui::heading(ctx, tr("bug_report.attachments_heading"), 15);
    const auto check = [&](const char* key, bool value, void (contrib::ReportSession::*set)(bool)) {
        if (ui::checkbox(ctx, tr(key), value, {.enabled = !state.busy, .id = key, .wrap = true})) (session_.get()->*set)(value);
    };
    check("bug_report.attach_log", state.include_log, &contrib::ReportSession::set_include_log);
    check("bug_report.attach_previous_log", state.include_previous, &contrib::ReportSession::set_include_previous);
    check("bug_report.include_details", state.include_details, &contrib::ReportSession::set_include_details);
    ui::muted(ctx, tr("bug_report.attach_hint"), {.width = CUI_FILL});
}

void BugReportPage::privacy(cui_ctx* ctx) {
    const contrib::ReportSession::State& state = session_->state();
    ui::heading(ctx, tr("bug_report.privacy_heading"), 15);
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 16, .align = CUI_ALIGN_START});
        ui::text(ctx, tr("bug_report.notice_summary"), {.width = CUI_FILL});
        if (ui::button(ctx, tr(notice_open_ ? "bug_report.hide_notice_btn" : "bug_report.read_notice_btn"), {.id = "notice-button"})) {
            notice_open_ = !notice_open_;
            notice_to_top_ = notice_open_;
        }
    }
    if (notice_open_) {
        const auto panel = ui::column(ctx, {.width = CUI_FILL, .height = CUI_GROW(2), .min_height = kNoticeMin,
                                            .bg = theme::colors(ctx).text_bg, .border_color = CUI_COLOR_BORDER_SUBTLE, .border = 1,
                                            .radius = 8, .clip = true});
        if (std::exchange(notice_to_top_, false)) cui_scroll_to(ctx, "notice", 0);
        // Not CUI_FILL: the page would then grow to the whole notice's height
        const cui_scroll_opts area{.id = "notice", .width = CUI_FILL, .height = CUI_PCT(100), .pad = 16, .fade_edges = true};
        cui_scroll_begin(ctx, &area);
        ui::notice_lines(ctx, state.notice);
        cui_scroll_end(ctx);
    }
    bool agree = state.agree, transfer = state.agree_transfer;
    if (ui::checkbox(ctx, tr("bug_report.consent_notice"), agree, {.enabled = !state.busy, .id = "agree", .wrap = true}))
        session_->set_agree(agree);
    if (ui::checkbox(ctx, tr("bug_report.consent_transfer"), transfer, {.enabled = !state.busy, .id = "transfer", .wrap = true}))
        session_->set_agree_transfer(transfer);
}

// In place of the form once a report is delivered
void BugReportPage::sent(cui_ctx* ctx) {
    const contrib::ReportSession::Sent& report = *session_->state().sent;
    const auto page = ui::page(ctx, "sent", {.pad = kSide});
    const auto row = ui::row(ctx, {.width = CUI_FILL, .pad_top = 16, .gap = 16, .align = CUI_ALIGN_START});
    {
        const auto mark = ui::column(ctx);  // keeps it at the top
        ui::icon(ctx, CUI_ICON_CIRCLE_CHECK, 32, CUI_COLOR_ACCENT);
    }
    const auto column = ui::column(ctx, {.width = CUI_FILL, .gap = 8});
    ui::heading(ctx, report.title, 20);
    ui::text(ctx, report.text, {.width = CUI_FILL});
    ui::gap(ctx, 4);
    {
        const auto id_row = ui::row(ctx, {.gap = 12});
        ui::text(ctx, tr("bug_report.report_id"), {.color = CUI_COLOR_TEXT_MUTED});
        ui::text(ctx, report.id.substr(0, kIdShown), {.size = 15, .bold = true, .tabular = true});
        const double left = copied_until_ - now_s();
        if (left > 0) cui_request_wakeup(ctx, static_cast<float>(left) + 0.01f);
        if (ui::button(ctx, tr(left > 0 ? "bug_report.copied" : "bug_report.copy_id_btn"),
                       {.icon = left > 0 ? CUI_ICON_CHECK : CUI_ICON_COPY, .id = "copy"})) {
            cui_set_clipboard_text(ctx, report.id.c_str());
            copied_until_ = now_s() + kCopiedS;
            cui_request_redraw(ctx);
        }
    }
    ui::gap(ctx, 8);
    const auto again = ui::row(ctx);
    if (ui::button(ctx, tr("bug_report.new_report_btn"))) {
        session_->new_report();
        focus_ = true;
        cui_request_redraw(ctx);
    }
}

// Errors and live progress, above the buttons
void BugReportPage::status(cui_ctx* ctx) {
    const contrib::ReportSession::State& state = session_->state();
    if (state.status.empty() && !state.sending) return;
    ui::separator(ctx);
    const auto box = ui::column(ctx, {.width = CUI_FILL, .pad_x = kSide, .pad_y = 10, .gap = 8});
    if (!state.status.empty()) ui::text(ctx, state.status, {.tabular = true, .width = CUI_FILL});
    if (state.sending) ui::progress(ctx, state.progress.value_or(-1));
}

void BugReportPage::bottom_row(cui_ctx* ctx) {
    if (!session_) return;
    const contrib::ReportSession::State& state = session_->state();
    if (!state.sent) {
        // Why Send report is unavailable. Next to it, not in the form: a small window would hide it
        if (const std::string hint = session_->send_hint(); !hint.empty() && !state.busy) {
            const auto beside = ui::row(ctx, {.pad_right = 4});
            ui::muted(ctx, hint);
        }
        if (ui::button(ctx, tr("bug_report.send_btn"), {.look = ui::Look::Accent, .enabled = session_->can_send(), .id = "send"}))
            session_->send();
    }
    if (ui::button(ctx, tr("bug_report.close_btn"), {.id = "close"}) && session_->close()) context_.navigator.show("tracking");
}

}  // namespace etvr
