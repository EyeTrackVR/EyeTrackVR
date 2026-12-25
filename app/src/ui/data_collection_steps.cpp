// The recording tab: Setup, Record, Agreement, Upload
#include <array>
#include <utility>

#include "core/i18n.hpp"
#include "ui/contribution_text.hpp"
#include "ui/data_collection_page.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace {

using Session = contrib::ContributionSession;
using Step = Session::Step;
using UploadState = Session::UploadState;

constexpr float kTitleSize = 18, kPad = 6, kGap = 12;

struct UploadTexts {
    const char* title;
    const char* text;
};
UploadTexts upload_texts(UploadState state) {
    switch (state) {
        case UploadState::Uploading: return {"contributions.upload_uploading_title", "contributions.upload_encrypted_text"};
        case UploadState::Paused: return {"contributions.upload_paused_title", "contributions.upload_paused_text"};
        case UploadState::Complete: return {"contributions.upload_complete_title", "contributions.upload_complete_text"};
        case UploadState::Updated: return {"contributions.upload_updated_title", "contributions.upload_updated_text"};
        case UploadState::Ready: break;
    }
    return {"contributions.upload_ready_title", "contributions.upload_encrypted_text"};
}

void stepper(cui_ctx* ctx, const Session::State& state) {
    const std::array<const char*, 4> names = {tr("contributions.step_setup").c_str(), tr("contributions.step_capture").c_str(),
                                              tr("contributions.step_agreement").c_str(), tr("contributions.step_upload").c_str()};
    const bool complete = state.step == Step::Upload && state.upload == UploadState::Complete;
    cui_stepper(ctx, names.data(), static_cast<int>(names.size()), static_cast<int>(state.step) + (complete ? 1 : 0));
}

}  // namespace

void DataCollectionPage::steps(cui_ctx* ctx) {
    const auto id = ui::id_scope(ctx, "record");
    const Session::State& state = session_->state();
    ui::gap(ctx, 2);
    stepper(ctx, state);
    if (shown_step_ != state.step) cui_scroll_to(ctx, "step", 0);
    if (shown_step_ != state.step || shown_notice_ != state.notice_version) cui_scroll_to(ctx, "notice", 0);
    shown_step_ = state.step;
    shown_notice_ = state.notice_version;
    {
        const cui_scroll_opts area{.id = "step", .width = CUI_FILL, .height = CUI_FILL, .fade_edges = true};
        cui_scroll_begin(ctx, &area);
        {
            const auto content = ui::column(ctx, {.width = CUI_FILL, .pad_y = kPad, .gap = kGap});
            switch (state.step) {
                case Step::Setup: setup_step(ctx); break;
                case Step::Capture: capture_step(ctx); break;
                case Step::Agreement: agreement_step(ctx); break;
                case Step::Upload: upload_step(ctx); break;
            }
        }
        cui_scroll_end(ctx);
    }
    if (shown_step_ == Step::Agreement) consents(ctx);  // always in view
    step_buttons(ctx);
}

void DataCollectionPage::setup_step(cui_ctx* ctx) {
    const bool low = is_low(ctx);
    {
        const auto intro = ui::column(ctx, {.width = CUI_FILL, .gap = 4});
        ui::heading(ctx, tr("contributions.setup_title"), kTitleSize);
        ui::text(ctx, tr("contributions.setup_intro"), {.width = CUI_FILL});
    }
    const auto sections = low ? ui::row(ctx, {.width = CUI_FILL, .gap = kGap, .align = CUI_ALIGN_STRETCH})
                              : ui::column(ctx, {.width = CUI_FILL, .gap = kGap});
    {
        const auto box = ui::section(ctx, tr("contributions.setup_before"), {.gap = 10});
        ui::item_list(ctx, tr("contributions.setup_steps"));
        bool overlay = session_->state().use_overlay;
        if (ui::checkbox(ctx, tr("contributions.use_overlay"), overlay, {.enabled = !blocked(), .id = "overlay", .wrap = true}))
            session_->set_use_overlay(overlay);
    }
    headset_field(ctx, low ? CUI_FILL : CUI_PX(340));
}

void DataCollectionPage::headset_field(cui_ctx* ctx, cui_size width) {
    const auto box = ui::section(ctx, tr("contributions.hmd_question"));
    // A field takes the keyboard when it is new, so another id gives it the keyboard again
    const auto id = ui::id_scope(ctx, hmd_field_);
    const bool focus = std::exchange(focus_hmd_, false);
    std::string hmd = session_->state().hmd;
    if (ui::combo(ctx, "hmd", hmd, contrib::hmd_suggestions(), {.enabled = !blocked(), .focus = focus, .width = width}).changed)
        session_->set_hmd(hmd);
    ui::muted(ctx, contrib::hmd_hint(session_->state().hmd), {.width = CUI_FILL});
}

void DataCollectionPage::capture_step(cui_ctx* ctx) {
    const Session::State& state = session_->state();
    if (state.capturing) {
        const auto box = ui::section(ctx, tr("contributions.capture_title"), {.gap = 12});
        ui::text(ctx, state.capture_status.empty() ? tr("contributions.capture_starting") : state.capture_status,
                 {.size = 15, .bold = true, .width = CUI_FILL});
        ui::progress(ctx, state.capture_progress.value_or(-1));
        if (!state.capture_detail.empty()) ui::muted(ctx, state.capture_detail, {.tabular = true, .width = CUI_FILL});
        if (ui::button(ctx, tr("contributions.stop_capture_btn"), {.look = ui::Look::Danger, .id = "stop"})) session_->stop_capture();
        return;
    }
    if (session_->shows_continue()) {
        ui::heading(ctx, state.selection, kTitleSize);
    } else {
        if (!state.capture_status.empty()) ui::text(ctx, state.capture_status, {.width = CUI_FILL});
        ui::text(ctx, tr("contributions.capture_text"), {.width = CUI_FILL});
    }
    if (ui::button(ctx, tr("contributions.start_capture_btn"),
                   {.look = ui::Look::Accent, .enabled = session_->can_start_capture(), .id = "start"})) {
        session_->start_capture();
    }
}

void DataCollectionPage::agreement_step(cui_ctx* ctx) {
    const Session::State& state = session_->state();
    {
        const auto top = ui::column(ctx, {.id = "summary", .width = CUI_FILL, .gap = kGap});
        ui::heading(ctx, tr("contributions.agreement_title"), kTitleSize);
        ui::item_list(ctx, tr("contributions.agreement_summary"));
        const auto details = ui::row(ctx, {.width = CUI_FILL, .gap = 16});
        ui::muted(ctx, state.selection, {.width = CUI_FILL});
        ui::muted(ctx, state.notice_version, {.nowrap = true});
    }
    // The agreement scrolls in its own area, or in a low window together with the summary
    static constexpr float kLeastHeight = 170;
    const float left = ui::height_left(ctx, "step", {"summary"}, 2 * kPad + kGap, 0);
    const cui_size height = left >= kLeastHeight ? CUI_PX(left) : CUI_FIT;
    if (state.notice_error.empty())
        ui::notice(ctx, "notice", state.notice, height);
    else
        ui::notice(ctx, "notice", {{contrib::NoticeLine::Style::Body, state.notice_error}}, height);
}

void DataCollectionPage::consents(cui_ctx* ctx) {
    const Session::State& state = session_->state();
    const bool free = !blocked();
    const auto box = ui::column(ctx, {.width = CUI_FILL, .gap = 6});
    bool agree = state.agree, sensitive = state.agree_sensitive;
    if (ui::checkbox(ctx, tr("contributions.consent_agreement"), agree, {.enabled = free, .id = "agree", .wrap = true}))
        session_->set_agree(agree);
    if (ui::checkbox(ctx, tr("contributions.consent_sensitive"), sensitive, {.enabled = free, .id = "agree-sensitive", .wrap = true}))
        session_->set_agree_sensitive(sensitive);
}

void DataCollectionPage::upload_step(cui_ctx* ctx) {
    const Session::State& state = session_->state();
    const UploadTexts texts = upload_texts(state.upload);
    {
        const auto top = ui::row(ctx, {.width = CUI_FILL, .gap = 14, .align = CUI_ALIGN_START});
        if (state.upload == UploadState::Complete) ui::icon(ctx, CUI_ICON_CIRCLE_CHECK, 40, CUI_COLOR_ACCENT);
        const auto lines = ui::column(ctx, {.width = CUI_FILL, .gap = 8});
        ui::heading(ctx, tr(texts.title), kTitleSize);
        ui::text(ctx, tr(texts.text), {.width = CUI_FILL});
    }
    const bool uploading = state.upload == UploadState::Uploading;
    if (uploading) {
        const auto bar = ui::column(ctx, {.width = CUI_FILL, .pad_y = 4, .gap = 8});
        ui::progress(ctx, state.upload_progress.value_or(-1));
        ui::muted(ctx, state.upload_detail, {.tabular = true, .width = CUI_FILL});
    }
    {
        // Only the buttons that apply
        const auto actions = ui::row(ctx, {.width = CUI_FILL, .gap = 8, .wrap = true});
        if (state.busy) {
            if (ui::button(ctx, tr("contributions.pause_upload_btn"), {.id = "pause"})) session_->pause();
        } else {
            const bool resumable = session_->can_resume_upload();
            if (resumable && ui::button(ctx, tr("contributions.resume_upload_btn"), {.look = ui::Look::Accent, .id = "resume"}))
                session_->resume_upload();
            if (session_->can_back_up_receipt() &&
                ui::button(ctx, tr("contributions.backup_receipt_btn"),
                           {.look = resumable ? ui::Look::Normal : ui::Look::Accent, .enabled = !files_.open(), .id = "backup"}))
                export_receipt(session_->upload_receipt());
            if (ui::button(ctx, tr("contributions.new_session_btn"), {.enabled = session_->can_start_over(), .id = "new"}))
                session_->start_over();
        }
    }
    if (uploading) ui::muted(ctx, tr("contributions.transfer_note"), {.width = CUI_FILL});
}

void DataCollectionPage::step_buttons(cui_ctx* ctx) {
    const auto row = ui::row(ctx, {.width = CUI_FILL, .min_height = cui_theme_get(ctx)->control_md, .gap = 12});
    const Step step = session_->state().step;  // a click may change it
    const bool free = session_->can_navigate();
    if (step != Step::Setup && ui::button(ctx, tr("contributions.back_btn"), {.enabled = free, .id = "back"})) session_->back();
    if (step == Step::Agreement) {
        // Why it can't be pressed yet
        ui::muted(ctx, session_->upload_hint(), {.align = CUI_TEXT_RIGHT, .width = CUI_FILL});
        if (ui::button(ctx, tr("contributions.verify_upload_btn"),
                       {.look = ui::Look::Accent, .enabled = session_->can_upload(), .id = "upload"}))
            session_->start_upload();
        return;
    }
    ui::spacer(ctx);
    if (!session_->shows_continue()) return;
    const char* label = step == Step::Setup ? "contributions.continue_capture_btn" : "contributions.continue_agreement_btn";
    if (ui::button(ctx, tr(label), {.look = ui::Look::Accent, .enabled = free, .id = "next"}) && !session_->next() && step == Step::Setup) {
        hmd_field_++;
        focus_hmd_ = true;
        cui_scroll_to(ctx, "step", 10000);  // it is at the end
        cui_request_redraw(ctx);
    }
}

}  // namespace etvr
