// The Your contributions tab: the list, and what can be done with one of them
#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>

#include "core/i18n.hpp"
#include "ui/contribution_text.hpp"
#include "ui/data_collection_page.hpp"
#include "ui/dialogs.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace {

using HistoryRow = contrib::ContributionSession::HistoryRow;

constexpr float kPad = 6, kGap = 12;
constexpr float kHeaderHeight = 38, kTableSides = 18, kCellSides = 18;  // of CUI's table

std::string size_text(const HistoryRow& row) { return fmt::format("{:.1f} MiB", static_cast<double>(row.size) / (1024.0 * 1024.0)); }
std::string short_id(const HistoryRow& row) { return row.id.substr(0, 8); }

const HistoryRow* find_row(const contrib::ContributionSession::State& state, const std::string& sid) {
    const auto row = std::find_if(state.history.begin(), state.history.end(), [&](const HistoryRow& r) { return r.id == sid; });
    return row == state.history.end() ? nullptr : &*row;
}

}  // namespace

void DataCollectionPage::history(cui_ctx* ctx) {
    const auto id = ui::id_scope(ctx, "history");
    const cui_scroll_opts area{.id = "list", .width = CUI_FILL, .height = CUI_FILL, .fade_edges = true};
    cui_scroll_begin(ctx, &area);
    {
        const auto content = ui::column(ctx, {.width = CUI_FILL, .pad_y = kPad, .gap = kGap});
        {
            const auto top = ui::column(ctx, {.id = "top", .width = CUI_FILL, .gap = 4});
            ui::heading(ctx, tr("contributions.history_title"));
            ui::text(ctx, tr("contributions.history_intro"), {.color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL});
        }
        history_table(ctx);
        const auto bottom = ui::column(ctx, {.id = "bottom", .width = CUI_FILL, .gap = kGap});
        history_buttons(ctx);
        ui::muted(ctx, tr("contributions.receipt_help"), {.width = CUI_FILL});
    }
    cui_scroll_end(ctx);
}

void DataCollectionPage::history_table(cui_ctx* ctx) {
    const contrib::ContributionSession::State& state = session_->state();
    const float size = cui_theme_get(ctx)->text_body;
    std::array<float, 5> widths{};  // of the texts; the headset takes the rest
    const auto text_width = [&](const std::string& text, cui_font font) {
        return std::ceil(cui_measure_text(ctx, font, size, text.c_str(), -1).width) + kCellSides;
    };
    const auto widen = [&](size_t column, const std::string& text, cui_font font) {
        widths[column] = std::max(widths[column], text_width(text, font));
    };
    const std::array<const char*, 5> titles = {"contributions.column_recorded", "contributions.column_headset",
                                               "contributions.column_status", "contributions.column_size", "contributions.column_id"};
    for (size_t i = 0; i < titles.size(); i++) widen(i, tr(titles[i]), CUI_FONT_MEDIUM);
    for (const HistoryRow& row : state.history) {
        widen(0, row.prepared, CUI_FONT_BODY);
        widen(2, row.state_text, CUI_FONT_BODY);
        widen(3, size_text(row), CUI_FONT_BODY);
        widen(4, short_id(row), CUI_FONT_MONO);
    }
    std::array<cui_table_column, 5> columns{};
    for (size_t i = 0; i < columns.size(); i++)
        columns[i] = {.title = tr(titles[i]).c_str(), .width = i == 1 ? CUI_FILL : CUI_PX(widths[i])};

    const float headset_width = cui_get_rect(ctx, cui_make_id(ctx, "list")).w - widths[0] - widths[2] - widths[3] - widths[4] - kTableSides;
    const float height = ui::height_left(ctx, "list", {"top", "bottom"}, 2 * kPad + 2 * kGap, 170);
    const auto area = ui::stack(ctx, {.width = CUI_FILL, .height = CUI_PX(height)});
    const cui_table_opts opts{.height = CUI_FILL, .compact = true, .selectable = true};
    std::string picked;
    if (cui_table_begin_ex(ctx, "contributions", columns.data(), static_cast<int>(columns.size()), &opts)) {
        for (const HistoryRow& row : state.history) {
            if (cui_table_row(ctx, row.id == state.selected)) picked = row.id;
            const auto cell = [&](const std::string& text, bool mono = false, bool cut = false) {
                cui_table_cell(ctx);
                ui::text(ctx, text, {.nowrap = true, .mono = mono, .width = CUI_FILL, .tooltip = cut ? ui::Text(text) : ui::Text()});
            };
            cell(row.prepared);
            cell(row.hmd, false, text_width(row.hmd, CUI_FONT_BODY) > headset_width);
            cell(row.state_text);
            cell(size_text(row));
            cell(short_id(row), true);
        }
        cui_table_end(ctx);
    }
    if (state.history.empty()) {
        const auto centre = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL, .pad_top = kHeaderHeight, .pad_right = 24,
                                             .pad_left = 24, .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER});
        ui::text(ctx, tr("contributions.history_empty"),
                 {.color = CUI_COLOR_TEXT_MUTED, .align = CUI_TEXT_CENTER, .width = CUI_FILL});
    }
    if (!picked.empty()) session_->select(picked);
}

void DataCollectionPage::history_buttons(cui_ctx* ctx) {
    const std::string sid = session_->state().selected;
    const HistoryRow* row = find_row(session_->state(), sid);
    const bool free = !blocked(), one = row && free;
    const bool unfinished = row && !contrib::is_finished(row->state);

    const auto actions = ui::row(ctx, {.width = CUI_FILL, .gap = 8, .wrap = true});
    // Left: what is done with the selected one. Only one of the first two applies
    if (unfinished) {
        if (ui::button(ctx, tr("contributions.resume_upload_btn"),
                       {.look = ui::Look::Accent, .enabled = one && session_->can_resume(sid), .id = "resume"}))
            session_->resume(sid);
    } else if (ui::button(ctx, tr("contributions.refresh_status_btn"),
                          {.enabled = one && session_->can_refresh(sid), .id = "refresh"})) {
        session_->refresh(sid);
    }
    if (ui::button(ctx, tr("contributions.copy_id_btn"), {.enabled = one, .id = "copy"})) {
        cui_set_clipboard_text(ctx, sid.c_str());
        session_->note_id_copied();
    }
    if (ui::button(ctx, tr("contributions.withdraw_btn"),
                   {.look = ui::Look::Danger, .enabled = one && session_->can_withdraw(sid), .id = "withdraw"}))
        withdraw(sid);
    ui::spacer(ctx);
    const auto receipts = ui::row(ctx, {.gap = 8});  // these two stay together on a new line
    if (ui::button(ctx, tr("contributions.save_receipt_btn"), {.enabled = free && !files_.open(), .id = "save"})) export_receipt(sid);
    if (ui::button(ctx, tr("contributions.restore_receipt_btn"), {.enabled = free && !files_.open(), .id = "restore"})) import_receipt();
}

void DataCollectionPage::withdraw(const std::string& sid) {
    const auto answer = [this, sid, alive = std::weak_ptr(alive_)](bool yes) {
        if (yes && !alive.expired()) session_->withdraw(sid);
    };
    dialogs::ask_yes_no(tr("contributions.withdraw_title"), tr("contributions.withdraw_question"), answer, true);
}

void DataCollectionPage::export_receipt(const std::string& sid) {
    if (sid.empty()) return session_->export_receipt(sid, {});  // it asks to select one
    files_.ask({.save = true,
                .title = tr("contributions.save_receipt_title"),
                .name = Session::receipt_file_name(sid),
                .type_name = tr("contributions.receipt_filetype"),
                .extension = "json"},
               [this, sid](const paths::fs::path& file) { session_->export_receipt(sid, file); });
}

void DataCollectionPage::import_receipt() {
    files_.ask({.title = tr("contributions.restore_receipt_title"), .type_name = tr("contributions.receipt_filetype"), .extension = "json"},
               [this](const paths::fs::path& file) { session_->import_receipt(file); });
}

}  // namespace etvr
