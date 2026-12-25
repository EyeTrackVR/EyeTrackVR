#include "ui/wizard_foveation.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "ui/dialogs.hpp"
#include "ui/widgets.hpp"
#include "vr/dfr.hpp"
#include "vr/quad_views.hpp"
#include "vr/xr_runtime.hpp"

namespace etvr {

namespace {

const log::Logger logger("setup_wizard");

constexpr const char* kPimax = "PimaxMagic4All";
constexpr const char* kQuadViews = "Quad-Views-Foveated";

}  // namespace

FoveationFacts FoveationFacts::look(const paths::fs::path& tool_dir) {
    FoveationFacts facts;
    facts.has_routes = os::kIsWindows || os::kIsLinux;
    if (!facts.has_routes) return facts;
    facts.steamvr = facts.pimax_applies = foveation_support::steamvr_installed();
    try {
        const auto runtime = xr_runtime::active_runtime();
        facts.runtime = runtime && runtime->exists ? runtime->name : "";
        facts.runtime_steamvr = runtime && runtime->kind == xr_runtime::Kind::SteamVr;
    } catch (const std::exception& e) {
        logger.warning("Could not find the OpenXR runtime: {}", e.what());
    }
    if (!os::kIsWindows) return facts;
    try {
        facts.pimax_installed = dfr::tool_missing_files(tool_dir).empty() && dfr::system_files_installed(tool_dir);
        facts.quad_views_installed = quad_views::installed();
    } catch (const std::exception& e) {
        logger.warning("Could not check the foveated rendering tools: {}", e.what());
    }
    return facts;
}

WizardFoveation::WizardFoveation(ConfigStore& config, DfrController& dfr, WizardFoveationDeps deps)
    : config_(config), dfr_(dfr), deps_(std::move(deps)) {}

WizardFoveation::~WizardFoveation() {
    if (look_thread_.joinable()) look_thread_.join();
}

void WizardFoveation::reset() {
    // On for new games in a first setup; someone who runs setup again keeps their setting
    const ConfigPtr config = config_.get();
    auto_choice_ = !config->settings.gui_setup_wizard_done || config->settings.gui_dfr_auto_enable;
    failure_.reset();
}

// ---- Background work ----

void WizardFoveation::look() {
    if (!supported()) return;
    if (looking_) {
        look_again_ = true;
        return;
    }
    if (look_thread_.joinable()) look_thread_.join();  // it has ended
    looking_ = true;
    look_thread_ = std::thread([this, alive = std::weak_ptr(alive_), tool_dir = std::exchange(installed_, std::nullopt)] {
        log::set_thread_name("WizardDfrLook");
        const bool replace_settings = tool_dir && finish_install(*tool_dir);
        FoveationFacts facts;
        try {
            facts = deps_.look(dfr_.tool_dir());
        } catch (const std::exception& e) {
            logger.warning("Could not check where gaze goes: {}", e.what());
        }
        ui_thread::post([this, alive, facts = std::move(facts), finished = tool_dir.has_value(), replace_settings] {
            if (alive.expired()) return;
            facts_ = facts;
            looking_ = false;
            if (finished) install_ = Install::Idle;
            if (replace_settings)
                dialogs::ask_yes_no(tr("dfr.section"), tr("dfr.qvf_settings_replace"), [](bool yes) {
                    if (yes) quad_views::apply_settings(true);
                });
            if (std::exchange(look_again_, false)) look();
        });
    });
}

// Makes the new tools count. True: Quad-Views-Foveated has settings of the user's own, so ask before replacing them
bool WizardFoveation::finish_install(const paths::fs::path& tool_dir) {
    try {
        dfr_setup::finish(dfr_, tool_dir);
        if (!quad_views::installed()) return false;
        if (quad_views::settings_owner() == quad_views::SettingsOwner::User) return true;
        quad_views::apply_settings(false);
    } catch (const std::exception& e) {
        logger.warning("Could not finish the foveated rendering setup: {}", e.what());
    }
    return false;
}

// Downloads and installs both tools, with one Windows prompt
void WizardFoveation::install() {
    if (install_ != Install::Idle) return;
    install_ = Install::Starting;
    failure_.reset();
    // Takes minutes at worst and can't be stopped, so nobody waits for this thread: the app's exit must go on to turn foveated
    // rendering off in a running game. It touches nothing of this object, only posts to it while it is there
    std::thread([this, alive = std::weak_ptr(alive_), install = deps_.install, tool_dir = dfr_.tool_dir()] {
        log::set_thread_name("WizardDfrSetup");
        const auto tell = [this, alive](std::function<void(WizardFoveation&)> what) {
            ui_thread::post([this, alive, what = std::move(what)] {
                if (!alive.expired()) what(*this);
            });
        };
        dfr_setup::Failure failure = dfr_setup::Failure::DownloadFailed;
        try {
            const paths::fs::path done = install(tool_dir, [&](dfr_setup::Step step) {
                tell([step](WizardFoveation& w) {
                    w.install_ = step == dfr_setup::Step::Download            ? Install::Download
                                 : step == dfr_setup::Step::DownloadQuadViews ? Install::DownloadQuadViews
                                                                              : Install::SystemFiles;
                    w.look();
                });
            });
            return tell([done](WizardFoveation& w) {
                w.installed_ = done;
                w.look();
            });
        } catch (const dfr_setup::SetupError& e) {
            failure = e.reason;
        } catch (const std::exception& e) {
            logger.error("Foveated rendering setup failed: {}", e.what());
        }
        tell([failure](WizardFoveation& w) {
            w.install_ = Install::Idle;
            w.failure_ = failure;
            w.look();
        });
    }).detach();
}

// ---- The step ----

bool WizardFoveation::auto_choice_shown() const {
    return deps_.installable && config_.get()->settings.gui_foveation_gaze && facts_ && facts_->pimax_applies;
}

void WizardFoveation::save_auto_choice() {
    if (auto_choice_shown() && config_.get()->settings.gui_dfr_auto_enable != auto_choice_)
        config_.update({{"gui_dfr_auto_enable", auto_choice_}}, true);
}

void WizardFoveation::reach(cui_ctx* ctx) {
    const FoveationFacts& facts = *facts_;
    const auto box = ui::section(ctx, tr("wizard.foveation_reach"), {.gap = 6});
    const auto line = [&](bool reached, const std::string& text) {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_START});
        {
            const auto mark = ui::row(ctx, {.height = CUI_PX(18)});  // on the first line of the text
            ui::icon(ctx, reached ? CUI_ICON_CHECK : CUI_ICON_X, 14, reached ? CUI_COLOR_SUCCESS : CUI_COLOR_TEXT_MUTED);
        }
        ui::text(ctx, text, {.color = reached ? cui_color{} : CUI_COLOR_TEXT_MUTED, .width = CUI_FILL});
    };
    line(facts.steamvr, tr(facts.steamvr ? "wizard.foveation_steamvr_ok" : "wizard.foveation_steamvr_missing"));
    if (facts.runtime.empty())
        line(false, tr("wizard.foveation_openxr_missing"));
    else if (facts.runtime_steamvr)
        line(true, tr("wizard.foveation_openxr_steamvr"));
    else
        line(true, tr("wizard.foveation_openxr_ok", {{"runtime", facts.runtime}}));
    if (!deps_.installable) ui::muted(ctx, tr("wizard.foveation_linux_hint"), {.width = CUI_FILL});
}

void WizardFoveation::tools(cui_ctx* ctx) {
    const FoveationFacts& facts = *facts_;
    const bool pimax = facts.pimax_applies;  // without SteamVR neither it nor its automatic switch does
    const auto box = ui::section(ctx, "", {.gap = 6});
    const float size = cui_theme_get(ctx)->text_body;
    const float width = std::ceil(cui_measure_text(ctx, CUI_FONT_MEDIUM, size, kQuadViews, -1).width) + 12;
    const auto tool = [&](const char* name, bool installed) {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 8});
        ui::text(ctx, name, {.bold = true, .width = CUI_PX(width)});
        ui::icon(ctx, installed ? CUI_ICON_CHECK : CUI_ICON_X, 14, installed ? CUI_COLOR_SUCCESS : CUI_COLOR_TEXT_MUTED);
        ui::text(ctx, tr(installed ? "wizard.foveation_installed" : "wizard.foveation_missing"),
                 {.color = installed ? cui_color{} : CUI_COLOR_TEXT_MUTED, .width = CUI_FILL});
    };
    const bool busy = install_ != Install::Idle;
    const bool complete = facts.quad_views_installed && (!pimax || facts.pimax_installed);
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 12});
        {
            const auto column = ui::column(ctx, {.width = CUI_FILL, .gap = 6});
            if (pimax) tool(kPimax, facts.pimax_installed);
            tool(kQuadViews, facts.quad_views_installed);
        }
        if ((busy || !complete) && ui::button(ctx, tr("wizard.foveation_install_btn"),
                                              {.look = ui::Look::Accent, .icon = CUI_ICON_DOWNLOAD, .busy = busy, .id = "install"}))
            install();
    }
    if (busy)
        ui::muted(ctx, tr(install_ == Install::Download            ? "dfr.setup_downloading"
                          : install_ == Install::DownloadQuadViews ? "dfr.setup_downloading_quad_views"
                                                                   : "dfr.setup_installing"),
                  {.width = CUI_FILL});
    else if (failure_ && !complete)
        ui::muted(ctx, tr(std::string("dfr.setup_") + dfr_setup::failure_key(*failure_)), {.width = CUI_FILL});
    else if (!complete)
        ui::muted(ctx, tr("wizard.foveation_hint"), {.width = CUI_FILL});
}

void WizardFoveation::frame(cui_ctx* ctx) {
    ui::text(ctx, tr("wizard.foveation_intro"), {.width = CUI_FILL});
    bool on = config_.get()->settings.gui_foveation_gaze;
    if (ui::checkbox(ctx, tr("dfr.support"), on, {.id = "support"})) {
        try {
            config_.update({{"gui_foveation_gaze", on}}, true);
        } catch (const std::exception& e) {
            logger.warning("Could not save the foveated rendering setting: {}", e.what());
        }
        look();
    }
    if (!on || !facts_) return;
    if (facts_->has_routes) reach(ctx);
    if (!deps_.installable) return;
    tools(ctx);
    if (!auto_choice_shown()) return;
    const auto column = ui::column(ctx, {.width = CUI_FILL, .gap = 4});
    ui::checkbox(ctx, tr("dfr.auto_enable"), auto_choice_, {.id = "auto"});
    const auto indent = ui::column(ctx, {.width = CUI_FILL, .pad_left = 28});
    ui::muted(ctx, tr("dfr.auto_enable_tip"), {.width = CUI_FILL});
}

}  // namespace etvr
