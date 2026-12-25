#include "ui/wizard_page.hpp"

#include <algorithm>

#include "camera/quest_link.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "pipeline/eye_processor.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace {

const log::Logger logger("setup_wizard");

constexpr float kColumnWidth = 632;  // a comfortable reading width, centred on wide windows
constexpr float kPadding = 24;

struct HeadsetText {
    const std::string& name;
    const std::string& description;
};

HeadsetText headset_text(std::string_view headset) {
    if (headset == "bigscreen") return {tr("wizard.mode_bigscreen"), tr("wizard.mode_bigscreen_desc")};
    if (headset == "psvr") return {tr("wizard.mode_psvr"), tr("wizard.mode_psvr_desc")};
    if (headset == "frame") return {tr("tracking.setup_frame"), tr("wizard.mode_frame_desc")};
    return {tr("wizard.mode_etvr"), tr("wizard.mode_etvr_desc")};
}

const char* title_key(WizardStep step) {
    switch (step) {
        case WizardStep::Language: return "wizard.language_title";
        case WizardStep::Headset: return "wizard.headset_title";
        case WizardStep::Cameras: return "wizard.cameras_title";
        case WizardStep::Rotate: return "wizard.rotate_title";
        case WizardStep::Foveation: return "wizard.foveation_title";
        case WizardStep::Done: break;
    }
    return "wizard.done_title";
}

// The native name, with the English name beside it when they differ
std::string language_label(const i18n::Language& language) {
    const std::string& native = language.native_name.empty() ? language.code : language.native_name;
    return language.name.empty() || language.name == native ? native : native + " (" + language.name + ")";
}

ui::Scope content_column(cui_ctx* ctx, const cui_box& box) {
    const cui_box centre{.width = CUI_FILL, .pad_x = kPadding, .align = CUI_ALIGN_CENTER};
    cui_box_begin(ctx, &centre);
    cui_box column = box;
    column.width = CUI_FILL;
    column.max_width = kColumnWidth;
    cui_box_begin(ctx, &column);
    return {ctx, [](cui_ctx* c) {
                cui_box_end(c);
                cui_box_end(c);
            }};
}

}  // namespace

WizardPage::Run::Run(ConfigStore& config, TrackingController& tracking, bool psvr2_supported)
    : languages(i18n::available_languages()),
      headsets(tracking.headsets()),
      headset(tracking.headset()),
      cameras(config, tracking, psvr2_supported),
      rotate(config, tracking) {
    if (std::find(headsets.begin(), headsets.end(), headset) == headsets.end()) headset = headsets.front();
}

WizardPage::WizardPage(const AppContext& app, TrackingController& tracking, DfrController& dfr, WizardDeps deps)
    : app_(app), tracking_(tracking), psvr2_supported_(deps.psvr2_supported), foveation_(app.config, dfr, std::move(deps.foveation)) {}

WizardPage::~WizardPage() = default;

PageStyle WizardPage::style() const {
    const bool live = run_ && !paused_ && run_->step == WizardStep::Rotate && run_->rotate.any_camera();
    return {.navigation = false, .refresh_hz = live ? kRefreshHz : 0};
}

void WizardPage::on_show() {
    paused_ = false;
    if (!run_) {
        run_ = std::make_unique<Run>(app_.config, tracking_, psvr2_supported_);
        foveation_.reset();
    }
    show_step(run_->step);
}

void WizardPage::on_hide() {
    if (!run_) return;
    paused_ = true;
    run_->confetti.stop();
    run_->rotate.leave();
}

// ---- Navigation ----

void WizardPage::show_step(WizardStep step) {
    run_->step = step;
    run_->confetti.stop();
    run_->rotate.leave();
    if (step == WizardStep::Cameras) run_->cameras.enter(run_->headset);
    // Early, so that the answers are there when the step opens
    if (step == WizardStep::Language || step == WizardStep::Foveation) foveation_.look();
}

void WizardPage::next() {
    Run& run = *run_;
    // A choice that can't be saved still counts for this session
    try {
        if (run.step == WizardStep::Headset) {
            tracking_.choose_headset(run.headset);
        } else if (run.step == WizardStep::Cameras) {
            if (!run.cameras.can_apply()) return;
            const auto [left, right] = run.cameras.selected();
            tracking_.set_sources(left, right);
        } else if (run.step == WizardStep::Foveation) {
            foveation_.save_auto_choice();
        }
    } catch (const std::exception& e) {
        logger.warning("Could not save the choice: {}", e.what());
    }
    if (run.step == WizardStep::Done) {
        end();
        return;
    }
    int step = static_cast<int>(run.step) + 1;
    while (step < static_cast<int>(WizardStep::Done) && skipped(static_cast<WizardStep>(step))) step++;
    show_step(static_cast<WizardStep>(step));
    if (run.step == WizardStep::Done) run.confetti.burst();
}

void WizardPage::back() {
    int step = static_cast<int>(run_->step) - 1;
    while (step > 0 && skipped(static_cast<WizardStep>(step))) step--;
    show_step(static_cast<WizardStep>(std::max(step, 0)));
}

void WizardPage::end() {
    try {
        tracking_.finish_setup();
    } catch (const std::exception& e) {
        logger.warning("Could not save the setup wizard state: {}", e.what());
    }
    run_.reset();
    app_.navigator.show("tracking");
}

// A Bigscreen Beyond, or a PSVR2 running in its mode
bool WizardPage::bigscreen_mode() const { return tracking_.setup_mode() == "bigscreen"; }

// The Quest app tracks: there is no picture here to turn
bool WizardPage::quest_tracks() const {
    const ConfigPtr config = app_.config.get();
    bool any = false;
    for (const CaptureSource* source : {&config->left_eye.capture_source, &config->right_eye.capture_source}) {
        if (!has_source(*source)) continue;
        if (!is_quest_source(*source)) return false;
        any = true;
    }
    return any;
}

// Steps with nothing to do here
bool WizardPage::skipped(WizardStep step) const {
    if (step == WizardStep::Rotate) return bigscreen_mode() || quest_tracks();
    return step == WizardStep::Foveation && !foveation_.supported();
}

void WizardPage::pick_language(const std::string& code) {
    // After this frame: its texts are still in use
    ui_thread::post([this, code, alive = std::weak_ptr(alive_)] {
        if (alive.expired()) return;
        try {
            if (app_.config.get()->settings.gui_language != code) app_.config.update({{"gui_language", code}}, true);
        } catch (const std::exception& e) {
            logger.warning("Could not save the language: {}", e.what());
        }
        i18n::init(code);
    });
}

// ---- The page ----

void WizardPage::frame(cui_ctx* ctx) {
    if (!run_) return;
    Action action;
    {
        const auto page = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL});
        header(ctx);
        body(ctx);
        action = footer(ctx);
    }
    // At the end: these replace what the frame is built from
    if (action == Action::Skip) end();
    if (action == Action::Back) back();
    if (action == Action::Next) next();
    if (action != Action::None) cui_request_redraw(ctx);
}

void WizardPage::header(cui_ctx* ctx) {
    // Steps this machine never has don't count, nor does rotation in Bigscreen mode
    const int step = static_cast<int>(run_->step);
    int current = step + 1, total = kWizardSteps;
    const auto leave_out = [&](WizardStep absent) {
        total--;
        if (static_cast<int>(absent) < step) current--;
    };
    if (!foveation_.supported()) leave_out(WizardStep::Foveation);
    if (bigscreen_mode()) leave_out(WizardStep::Rotate);

    const auto column = content_column(ctx, {.pad_top = 18, .pad_bottom = 6, .gap = 6});
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 12});
        ui::muted(ctx, tr("wizard.title"), {.width = CUI_FILL});
        ui::muted(ctx, tr("wizard.step_of", {{"current", std::to_string(current)}, {"total", std::to_string(total)}}), {.nowrap = true});
    }
    ui::progress(ctx, static_cast<double>(current) / total, 3);
    ui::gap(ctx, 2);
    ui::heading(ctx, tr(title_key(run_->step)), 20);
}

void WizardPage::body(cui_ctx* ctx) {
    const auto area = ui::stack(ctx, {.width = CUI_FILL, .height = CUI_FILL});
    run_->confetti.frame(ctx);
    const auto id = ui::id_scope(ctx, static_cast<int>(run_->step));
    const cui_id scroll = cui_make_id(ctx, "step");
    const auto page = ui::page(ctx, "step", {.pad = 0, .gap = 0});
    const auto column = content_column(ctx, {.id = "content", .pad_y = 6, .gap = 12});
    switch (run_->step) {
        case WizardStep::Language: language_step(ctx); break;
        case WizardStep::Headset: headset_step(ctx); break;
        case WizardStep::Cameras: run_->cameras.frame(ctx); break;
        case WizardStep::Rotate:
            run_->rotate.frame(ctx, app_mode(run_->headset), cui_get_rect(ctx, scroll).h - cui_get_rect(ctx, cui_make_id(ctx, "content")).h);
            break;
        case WizardStep::Foveation: foveation_.frame(ctx); break;
        case WizardStep::Done: done_step(ctx); break;
    }
}

WizardPage::Action WizardPage::footer(cui_ctx* ctx) {
    const auto column = content_column(ctx, {.pad_top = 6, .pad_bottom = 6, .gap = 12});
    ui::separator(ctx);
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 8});
    Action action = Action::None;
    if (ui::button(ctx, tr("wizard.skip_btn"), {.id = "skip"})) action = Action::Skip;
    ui::spacer(ctx);
    if (ui::button(ctx, tr("wizard.back_btn"), {.enabled = run_->step != WizardStep::Language, .id = "back"})) action = Action::Back;
    const bool ready = run_->step != WizardStep::Cameras || run_->cameras.can_apply();
    const std::string& forward = tr(run_->step == WizardStep::Done ? "wizard.finish_btn" : "wizard.next_btn");
    if (ui::button(ctx, forward, {.look = ui::Look::Accent, .enabled = ready, .id = "next"})) action = Action::Next;
    return action;
}

// Every language in plain sight, each in its own name
void WizardPage::language_step(cui_ctx* ctx) {
    ui::text(ctx, tr("wizard.language_intro"), {.width = CUI_FILL});
    int chosen = -1;
    for (size_t i = 0; i < run_->languages.size(); i++)
        if (run_->languages[i].code == i18n::active_language()) chosen = static_cast<int>(i);
    const auto grid = ui::grid(ctx, {.width = CUI_FILL, .gap = 12, .columns = 2, .min_column_width = 230});
    for (size_t i = 0; i < run_->languages.size(); i++) {
        const i18n::Language& language = run_->languages[i];
        const auto cell = ui::row(ctx, {.id = language.code.c_str(), .width = CUI_FILL});
        if (ui::radio(ctx, language_label(language), chosen, static_cast<int>(i), {.id = language.code.c_str()})) pick_language(language.code);
    }
}

// One card each. Not CUI's radio cards, which only wrap at spaces: Japanese has none
void WizardPage::headset_step(cui_ctx* ctx) {
    ui::text(ctx, tr("wizard.headset_intro"), {.width = CUI_FILL});
    const auto list = ui::column(ctx, {.width = CUI_FILL, .gap = 8});
    int chosen = 0;
    for (size_t i = 0; i < run_->headsets.size(); i++)
        if (run_->headsets[i] == run_->headset) chosen = static_cast<int>(i);
    const int before = chosen;
    for (int i = 0; i < static_cast<int>(run_->headsets.size()); i++) {
        const HeadsetText text = headset_text(run_->headsets[static_cast<size_t>(i)]);
        const auto id = ui::id_scope(ctx, i);
        const bool on = i == before;
        const auto card = ui::stack(ctx, {.id = "card", .width = CUI_FILL, .bg = on ? CUI_COLOR_ACCENT_SUBTLE : CUI_COLOR_SURFACE,
                                          .border_color = on ? CUI_COLOR_ACCENT : CUI_COLOR_BORDER, .border = 1, .radius = 8});
        // The whole card takes the click
        const auto area = cui_canvas(ctx, "area", CUI_FILL, CUI_FILL, [](cui_ctx*, cui_rect, void*) {}, nullptr, 0);
        if (area.hovered) cui_set_cursor(ctx, CUI_CURSOR_HAND);
        if (area.clicked) chosen = i;
        const auto content = ui::column(ctx, {.width = CUI_FILL, .pad_x = 14, .pad_y = 9, .gap = 2});
        {
            const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 10});
            ui::radio(ctx, "", chosen, i, {.id = "choice"});
            ui::text(ctx, text.name, {.bold = true, .width = CUI_FILL});
        }
        const auto indent = ui::column(ctx, {.width = CUI_FILL, .pad_left = 28});
        ui::text(ctx, text.description, {.size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .width = CUI_FILL});
    }
    if (chosen == before) return;
    run_->headset = run_->headsets[static_cast<size_t>(chosen)];
    cui_request_redraw(ctx);
}

void WizardPage::done_step(cui_ctx* ctx) {
    const ConfigPtr config = app_.config.get();
    const std::string_view mode = app_mode(run_->headset);
    const auto camera = [&](const CaptureSource& source) {
        return has_source(source) ? run_->cameras.label_for(source) : tr("wizard.cameras_not_used");
    };
    {
        const auto box = ui::section(ctx, "", {.gap = 6});
        ui::text(ctx, tr("wizard.done_headset", {{"headset", headset_text(run_->headset).name}}), {.width = CUI_FILL});
        if (mode == "bigscreen") {
            ui::text(ctx, tr("wizard.done_camera", {{"camera", camera(config->left_eye.capture_source)}}), {.width = CUI_FILL});
        } else if (mode != "frame") {
            ui::text(ctx, tr("wizard.done_left", {{"camera", camera(config->left_eye.capture_source)}}), {.width = CUI_FILL});
            ui::text(ctx, tr("wizard.done_right", {{"camera", camera(config->right_eye.capture_source)}}), {.width = CUI_FILL});
        }
        ui::text(ctx, tr("wizard.done_tracker", {{"tracker", std::string(tracker_name(config->settings))}}), {.width = CUI_FILL});
    }
    ui::text(ctx, tr("wizard.done_where", {{"calibrate", tr("tracking.start_calibration")}}), {.width = CUI_FILL});
    ui::muted(ctx, tr("wizard.done_reopen", {{"button", tr("wizard.open_btn")}}), {.width = CUI_FILL});
}

}  // namespace etvr
