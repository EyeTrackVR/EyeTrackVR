#include "ui/dfr_panel.hpp"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>
#include <thread>
#include <vector>

#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "ui/dialogs.hpp"
#include "ui/settings_common.hpp"
#include "ui/widgets.hpp"
#include "vr/quad_views.hpp"

namespace etvr {

namespace {

const log::Logger logger("dfr_panel");

constexpr dfr::Method kMethods[] = {dfr::Method::Inject, dfr::Method::Native, dfr::Method::OpenXr, dfr::Method::None};

const std::string& method_label(dfr::Method method) {
    if (method == dfr::Method::Auto) method = dfr::Method::None;
    return tr(std::string("dfr.method_") + dfr::method_key(method));
}

// Another sentence, after a space where the language has them
void add_sentence(std::string& text, const std::string& more) {
    constexpr std::string_view kFullStop = "\xE3\x80\x82";  // of Chinese and Japanese
    const bool wide = text.size() >= kFullStop.size() && text.compare(text.size() - kFullStop.size(), kFullStop.size(), kFullStop) == 0;
    text += (wide ? "" : " ") + more;
}

}  // namespace

// Controller calls that may take a moment, one after the other
class DfrPanel::Worker {
public:
    ~Worker() {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    void add(std::function<void()> job) {
        {
            std::lock_guard lock(mutex_);
            jobs_.push_back(std::move(job));
        }
        wake_.notify_all();
        if (!thread_.joinable()) thread_ = std::thread([this] { work(); });
    }

private:
    // Finishes what the user asked for before it ends
    void work() {
        log::set_thread_name("DfrPanel");
        std::unique_lock lock(mutex_);
        while (true) {
            wake_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
            if (jobs_.empty()) return;
            const auto job = std::move(jobs_.front());
            jobs_.pop_front();
            lock.unlock();
            try {
                job();
            } catch (const std::exception& e) {
                logger.error("Foveated rendering: {}", e.what());
            }
            lock.lock();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> jobs_;
    bool stop_ = false;
    std::thread thread_;
};

DfrPanel::DfrPanel(DfrController& controller, ConfigStore& config, std::function<bool()> gaze_on, std::function<void()> enable_gaze,
                   DfrPanelDeps deps)
    : controller_(controller),
      config_(config),
      gaze_on_(std::move(gaze_on)),
      enable_gaze_(std::move(enable_gaze)),
      deps_(std::move(deps)),
      worker_(std::make_unique<Worker>()) {}

DfrPanel::~DfrPanel() = default;

void DfrPanel::run(std::function<void()> job) {
    jobs_++;
    worker_->add([this, job = std::move(job), alive = std::weak_ptr<int>(alive_)] {
        // Posted whatever happens to the job: the controls follow the controller again
        struct Done {
            DfrPanel* panel;
            std::weak_ptr<int> alive;
            ~Done() {
                ui_thread::post([panel = panel, alive = alive] {
                    if (alive.expired() || --panel->jobs_ > 0) return;
                    panel->changes_ = {};
                    panel->auto_enable_.reset();
                });
            }
        } done{this, alive};
        job();
    });
}

// ---- Actions

void DfrPanel::change_game(const std::string& key, const DfrController::GameChange& change) {
    if (key.empty()) return;
    if (key != changed_game_) changes_ = {};
    changed_game_ = key;
    if (change.enabled) changes_.enabled = change.enabled;
    if (change.mode) changes_.mode = change.mode;
    if (change.invert_y) changes_.invert_y = change.invert_y;
    if (change.method) changes_.method = change.method;
    run([this, key, change] { controller_.set_game(key, change); });
}

void DfrPanel::turn_on_gaze() {
    if (!gaze_on_()) enable_gaze_();
}

void DfrPanel::set_up() {
    if (setting_up_) return;
    setting_up_ = true;
    step_.reset();
    // Downloads and the Windows prompt take minutes at worst and can't be stopped, so nobody waits for this thread.
    // It touches nothing of this object: what it has to say goes to the UI thread, if the panel is still there
    std::thread([this, alive = std::weak_ptr<int>(alive_), set_up = deps_.set_up, tool_dir = controller_.tool_dir()] {
        log::set_thread_name("DfrSetup");
        const auto tell = [this, alive](std::function<void(DfrPanel&)> what) {
            ui_thread::post([this, alive, what = std::move(what)] {
                if (!alive.expired()) what(*this);
            });
        };
        dfr_setup::Failure failure = dfr_setup::Failure::DownloadFailed;
        try {
            const paths::fs::path done = set_up(tool_dir, [&](dfr_setup::Step step) { tell([step](DfrPanel& p) { p.step_ = step; }); });
            return tell([done](DfrPanel& p) { p.set_up_done(done); });
        } catch (const dfr_setup::SetupError& e) {
            failure = e.reason;
        } catch (const std::exception& e) {
            logger.error("DFR setup failed: {}", e.what());
        }
        tell([failure](DfrPanel& p) { p.set_up_failed(failure); });
    }).detach();
}

void DfrPanel::set_up_done(const paths::fs::path& tool_dir) {
    turn_on_gaze();
    run([this, tool_dir, alive = std::weak_ptr<int>(alive_)] {
        bool quad_views = false, users_own = false;
        try {
            dfr_setup::finish(controller_, tool_dir);
            quad_views = quad_views::installed();
            users_own = quad_views && quad_views::settings_owner() == quad_views::SettingsOwner::User;
            if (quad_views && !users_own) quad_views::apply_settings(false);
        } catch (const std::exception& e) {
            logger.error("Finishing the DFR setup failed: {}", e.what());
        }
        ui_thread::post([this, alive, quad_views, users_own] {
            if (alive.expired()) return;
            setting_up_ = false;
            if (users_own)
                dialogs::ask_yes_no(tr("dfr.section"), tr("dfr.qvf_settings_replace"), [this, alive](bool yes) {
                    if (yes && !alive.expired()) run([] { quad_views::apply_settings(true); });
                });
            // PimaxMagic4All is ready either way; only OpenXR games miss out
            if (!quad_views) dialogs::show_warning(tr("dfr.section"), tr("dfr.setup_quad_views_failed"));
        });
    });
}

void DfrPanel::set_up_failed(dfr_setup::Failure reason) {
    setting_up_ = false;
    run([this] { controller_.recheck_setup(); });
    dialogs::show_warning(tr("dfr.section"), tr(std::string("dfr.setup_") + dfr_setup::failure_key(reason)));
}

// ---- What is shown

dfr::Status DfrPanel::shown_status() const {
    dfr::Status status = deps_.status ? deps_.status() : controller_.status();
    if (status.game_key == changed_game_) {
        status.enabled = changes_.enabled.value_or(status.enabled);
        status.mode = changes_.mode.value_or(status.mode);
        status.invert_y = changes_.invert_y.value_or(status.invert_y);
        status.method_choice = changes_.method.value_or(status.method_choice);
    }
    return status;
}

std::string DfrPanel::text_of(const dfr::Status& status) const {
    if (setting_up_) {
        if (step_ == dfr_setup::Step::Download) return tr("dfr.setup_downloading");
        if (step_ == dfr_setup::Step::DownloadQuadViews) return tr("dfr.setup_downloading_quad_views");
        return tr("dfr.setup_installing");
    }
    std::string text = dfr::status_text(status);
    // Idle on Linux: say what will follow the eyes, since no tool is installed here
    if (status.state == dfr::State::NoGame && deps_.linux_pc) add_sentence(text, tr("wizard.foveation_linux_hint"));
    if (!status.quad_views && !dfr::can_set_up(status.state)) add_sentence(text, tr("dfr.quad_views_missing"));
    return text;
}

void DfrPanel::game_rows(cui_ctx* ctx, const dfr::Status& status, bool usable) {
    const float labels = settings::widest(ctx, {tr("dfr.quality"), tr("dfr.method_label")});
    std::vector<std::string> methods{tr("dfr.method_auto", {{"method", method_label(status.method)}})};
    for (const dfr::Method method : kMethods) methods.push_back(method_label(method));
    float select_width = 200;  // the same for both, and wide enough for any method
    for (const auto& name : methods) select_width = std::max(select_width, settings::widest(ctx, {name}) + 54);
    if (usable) {
        bool enabled = status.enabled;
        if (ui::checkbox(ctx, tr("dfr.enable_for_game"), enabled, {.id = "enable", .tooltip = tr("dfr.enable_for_game_tip")})) {
            if (enabled) turn_on_gaze();  // the game needs the gaze before it is attached
            change_game(status.game_key, {.enabled = enabled, .mode = status.mode});
        }

        static const std::vector<std::string> qualities = dfr::user_qualities();
        std::vector<std::string> names;
        for (const auto& quality : qualities) names.push_back(tr("dfr.quality_" + quality));
        auto at = std::find(qualities.begin(), qualities.end(), status.mode);
        if (at == qualities.end()) at = std::find(qualities.begin(), qualities.end(), dfr::kDefaultQuality);
        int index = static_cast<int>(at - qualities.begin());
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 12, .wrap = true});
        ui::text(ctx, tr("dfr.quality"), {.width = CUI_PX(labels)});
        if (ui::select(ctx, "quality", names, index, {.width = CUI_PX(select_width), .tooltip = tr("dfr.quality_tip")}))
            change_game(status.game_key, {.mode = qualities[static_cast<size_t>(index)], .invert_y = status.invert_y});
        bool invert = status.invert_y;
        if (ui::checkbox(ctx, tr("dfr.invert_y"), invert, {.id = "invert", .tooltip = tr("dfr.invert_y_tip")}))
            change_game(status.game_key, {.mode = status.mode, .invert_y = invert});
    }
    if (status.state != dfr::State::Blocked && !status.xr_only) {
        const auto chosen = std::find(std::begin(kMethods), std::end(kMethods), status.method_choice);
        int index = chosen == std::end(kMethods) ? 0 : static_cast<int>(chosen - std::begin(kMethods)) + 1;
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 12});
        ui::text(ctx, tr("dfr.method_label"), {.width = CUI_PX(labels), .tooltip = tr("dfr.method_tip")});
        if (ui::select(ctx, "method", methods, index, {.width = CUI_PX(select_width), .tooltip = tr("dfr.method_tip")}))
            change_game(status.game_key, {.method = index == 0 ? dfr::Method::Auto : kMethods[index - 1]});
    }
}

void DfrPanel::action_row(cui_ctx* ctx, const dfr::Status& status) {
    // Quad-Views-Foveated alone can be added any time, game running or not
    const bool can_set_up = dfr::can_set_up(status.state) || !status.quad_views || status.setup_needed;
    const bool can_retry = status.state == dfr::State::AttachFailed;
    const bool gaze_missing = status.state == dfr::State::GazeOff && !gaze_on_();
    if (!can_set_up && !can_retry && !gaze_missing) return;
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 8, .wrap = true});
    if (can_set_up && ui::button(ctx, tr("dfr.set_up"), {.busy = setting_up_, .id = "set up", .tooltip = tr("dfr.set_up_tip")})) set_up();
    if (can_retry && ui::button(ctx, tr("dfr.retry"), {.id = "retry"})) run([this] { controller_.retry_attach(); });
    if (gaze_missing && ui::button(ctx, tr("dfr.turn_on_gaze"), {.id = "gaze"})) turn_on_gaze();
}

void DfrPanel::frame(cui_ctx* ctx) {
    const auto scope = ui::id_scope(ctx, "dfr");
    const dfr::Status status = shown_status();
    const bool setup_state = dfr::is_setup_state(status.state);
    const bool has_game = !status.game_key.empty() && !setup_state;

    // Injection is the only method with a switch to turn on by itself
    if (deps_.windows && status.injection && !setup_state) {
        bool on = auto_enable_.value_or(config_.get()->settings.gui_dfr_auto_enable);
        if (ui::checkbox(ctx, tr("dfr.auto_enable"), on, {.id = "auto", .tooltip = tr("dfr.auto_enable_tip")})) {
            auto_enable_ = on;
            run([this, on] {
                config_.update({{"gui_dfr_auto_enable", on}}, true);
                controller_.tick();
            });
        }
    }
    if (has_game) {
        ui::gap(ctx, 2);  // apart from what applies to all games
        ui::text(ctx, status.game_name, {.bold = true, .width = CUI_FILL});
        game_rows(ctx, status, !dfr::has_no_switch(status.state));
    }
    ui::text(ctx, text_of(status), {.color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL});
    action_row(ctx, status);
}

}  // namespace etvr
