#include "ui/update_dialog.hpp"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "platform/shell.hpp"
#include "ui/dialogs.hpp"
#include "ui/markdown.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace {

const log::Logger logger("update_dialog");

constexpr size_t kNotesMaxBytes = 20000;
constexpr double kModalRetryS = 1.0;
constexpr float kWidth = 640;
constexpr float kNotesMin = 96, kNotesMax = 440;

UpdateDialog* instance = nullptr;  // for update_dialog::check_now()

}  // namespace

// One thread that runs jobs in order, started with the first one. Jobs hold no pointer to the UpdateDialog
class UpdateDialog::Worker {
public:
    ~Worker() {
        if (!thread_.joinable()) return;
        {
            std::lock_guard lock(state_->mutex);
            state_->stop = true;
            state_->jobs.clear();
        }
        state_->cv.notify_one();
        if (abandon)
            thread_.detach();
        else
            thread_.join();
    }

    void run(std::function<void()> job) {
        {
            std::lock_guard lock(state_->mutex);
            state_->jobs.push_back(std::move(job));
        }
        state_->cv.notify_one();
        if (thread_.joinable()) return;
        thread_ = std::thread([state = state_] {
            log::set_thread_name("Update");
            std::unique_lock lock(state->mutex);
            while (true) {
                state->cv.wait(lock, [&] { return state->stop || !state->jobs.empty(); });
                if (state->stop) return;
                const std::function<void()> next = std::move(state->jobs.front());
                state->jobs.pop_front();
                lock.unlock();
                next();
                lock.lock();
            }
        });
    }

    bool abandon = false;  // the job waits for the user, who may never answer: do not wait for it at the end

private:
    struct State {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::function<void()>> jobs;
        bool stop = false;
    };
    const std::shared_ptr<State> state_ = std::make_shared<State>();
    std::thread thread_;
};

struct UpdateDialog::Window {
    int id = 0;
    updater::Update update;
    std::string notes;  // prepared Markdown
    bool installable = false;
    bool open = true;
    bool fresh = true;  // not drawn yet since it opened
    std::string status;
    bool problem = false;    // status says what went wrong
    bool busy = false;       // from Update now until it failed
    int percent = -1;        // of the download; -1 while there is none
    bool launching = false;  // Windows is starting the installer: until it answers, closing only hides the window
    bool kept = false;       // hidden, not closed
    std::optional<paths::fs::path> installer;  // downloaded and checked. A retry starts it without downloading again
    std::shared_ptr<Event> cancel = std::make_shared<Event>();
};

UpdateDialog::Engine UpdateDialog::Engine::real() {
    return {
        [](const std::string& installed, bool prereleases, const std::string& skipped) {
            return updater::check(installed, prereleases, skipped);
        },
        [](const updater::Update& update, const std::function<void(int64_t, int64_t)>& progress, const Event& cancel) {
            return updater::download_installer(update, updater::download_dir(), progress, &cancel);
        },
        updater::steamvr_running,
        updater::launch_installer,
        [](const updater::Update& update) { return update.installable(); },
        [](const std::string& url) { shell::open_url(url); },
    };
}

UpdateDialog::UpdateDialog(ConfigStore& config, Actions actions, std::string installed, Engine engine)
    : config_(config), actions_(std::move(actions)), installed_(std::move(installed)),
      engine_(std::make_shared<const Engine>(std::move(engine))), worker_(std::make_unique<Worker>()) {
    instance = this;
}

UpdateDialog::~UpdateDialog() {
    if (instance == this) instance = nullptr;
    if (window_) {
        window_->cancel->set();
        worker_->abandon = window_->launching;
    }
}

std::function<void(std::function<void()>)> UpdateDialog::poster() const {
    return [alive = std::weak_ptr(alive_)](std::function<void()> work) {
        ui_thread::post([alive, work = std::move(work)] {
            if (!alive.expired()) work();
        });
    };
}

bool UpdateDialog::shown() const { return window_ && window_->open; }

// ---- Checks ----

void UpdateDialog::check_at_startup() {
    if (config_.get()->settings.gui_update_check) check(false);
}

void UpdateDialog::check_now() {
    if (window_ && (window_->open || window_->kept)) {
        window_->open = true;
        return;
    }
    if (checking_) return;  // pressed again before the answer came
    checking_ = true;
    check(true);
}

void UpdateDialog::check(bool manual) {
    const ConfigPtr config = config_.get();
    // A manual check shows a version the user chose to skip again
    std::string skipped = manual ? "" : config->settings.gui_update_skip_version;
    worker_->run([this, manual, post = poster(), engine = engine_, installed = installed_, skipped = std::move(skipped),
                  prereleases = config->settings.gui_update_beta] {
        std::optional<updater::Update> update;
        bool offline = false;
        try {
            update = engine->check(installed, prereleases, skipped);
        } catch (const std::exception& e) {
            offline = true;
            logger.info("Could not check for updates: {}", e.what());
        }
        post([this, manual, offline, update = std::move(update)] {
            if (manual) checking_ = false;
            if (update) {
                logger.info("Update available: {} (installed: {})", update->version, installed_);
                show_update(*update);
            } else if (manual && offline) {
                dialogs::show_message(tr("update.title"), tr("update.check_failed"));
            } else if (manual) {
                dialogs::show_message(tr("update.title"), tr("update.up_to_date", {{"version", installed_}}));
            } else {
                logger.info("No newer release than {}.", installed_);
            }
        });
    });
}

void UpdateDialog::show_update(updater::Update update) {
    if (window_ && (window_->open || window_->kept)) {
        window_->open = true;  // one window, however many checks find the update
        return;
    }
    if (dialogs::active()) {  // a question the user is answering comes first
        ui_thread::post_after(kModalRetryS, [this, alive = std::weak_ptr(alive_), update = std::move(update)] {
            if (!alive.expired()) show_update(update);
        });
        return;
    }
    auto window = std::make_unique<Window>();
    window->id = ++next_id_;
    window->installable = engine_->installable(update);
    if (window->installable) window->status = tr("update.install_hint");
    if (!update.notes.empty()) window->notes = markdown::prepare(markdown::shorten(update.notes, kNotesMaxBytes));
    window->update = std::move(update);
    window_ = std::move(window);
}

// ---- What the buttons do ----

void UpdateDialog::skip() {
    config_.update({{"gui_update_skip_version", window_->update.version}}, true);
    close();
}

void UpdateDialog::close() {
    window_->cancel->set();  // stops a download in progress
    window_->open = false;
    window_->fresh = true;
    // The installer still starts if the user allows it: keep its file, and this window for a retry
    window_->kept = window_->launching;
}

void UpdateDialog::install() {
    Window& window = *window_;
    if (window.busy) return;
    window.busy = true;
    window.cancel = std::make_shared<Event>();
    if (!window.installer) {
        window.percent = 0;
        window.status = tr("update.downloading", {{"percent", "0"}});
        window.problem = false;
    }
    const int id = window.id;
    worker_->run([this, id, post = poster(), engine = engine_, update = window.update, installer = window.installer, cancel = window.cancel] {
        // For the window that asked, unless it is gone
        const auto tell = [&](std::function<void(Window&)> what) {
            post([this, id, cancel, what = std::move(what)] {
                if (window_ && window_->id == id && !cancel->is_set()) what(*window_);
            });
        };
        paths::fs::path path;
        try {
            std::error_code ignored;
            if (installer && paths::fs::is_regular_file(*installer, ignored)) {
                path = *installer;
            } else {
                int last = -1;
                const auto progress = [&](int64_t done, int64_t total) {
                    const int percent = total > 0 ? static_cast<int>(done * 100 / total) : 0;
                    if (percent == last) return;  // one UI update per percent, not per chunk
                    last = percent;
                    tell([percent](Window& w) {
                        w.percent = percent;
                        w.status = tr("update.downloading", {{"percent", std::to_string(percent)}});
                    });
                };
                path = engine->download(update, progress, *cancel);
            }
        } catch (const updater::Cancelled&) {
            return;
        } catch (const std::exception& e) {
            logger.warning("Update download failed: {}", e.what());
            tell([this](Window&) { failed("update.download_failed"); });
            return;
        }
        // Asked here, not before the download: SteamVR may have started since
        const bool steamvr = engine->steamvr_running();
        tell([this, path, steamvr](Window&) { run_installer(path, steamvr); });
    });
}

void UpdateDialog::failed(const char* key) {
    window_->busy = false;
    window_->percent = -1;
    window_->status = tr(key);
    window_->problem = true;
}

void UpdateDialog::run_installer(paths::fs::path installer, bool steamvr) {
    window_->installer = installer;
    if (steamvr) {
        logger.info("Update held back: SteamVR is running.");
        failed("update.close_steamvr");
        // A popup too: the line in the window is easy to miss
        if (actions_.to_front) actions_.to_front();
        dialogs::show_message(tr("update.title"), tr("update.close_steamvr"));
        return;
    }
    window_->launching = true;
    window_->percent = -1;
    window_->problem = false;
    window_->status = tr("update.waiting_permission");
    // Windows' permission prompt opens behind other windows for an app in the background
    if (actions_.to_front) actions_.to_front();
    worker_->run([this, post = poster(), engine = engine_, installer = std::move(installer), version = window_->update.version] {
        try {
            engine->launch(installer);
        } catch (const std::exception& e) {  // e.g. the permission prompt was declined
            logger.warning("Could not start the installer: {}", e.what());
            post([this] {
                window_->launching = false;
                failed("update.download_failed");
            });
            return;
        }
        logger.info("Installer started for {}; closing the app.", version);
        post([this] {
            window_.reset();  // first: closing the app takes a few seconds
            if (actions_.quit) actions_.quit();
        });
    });
}

// ---- Drawing ----

void UpdateDialog::draw_notes(cui_ctx* ctx) {
    const theme::Palette& p = theme::colors(ctx);
    // Room for the title, the texts, the buttons and the edges; longer notes scroll
    const float most = std::clamp(cui_viewport_size(ctx).y - 300, kNotesMin, kNotesMax);
    const auto box = ui::column(ctx, {.id = "notes-box", .width = CUI_FILL, .max_height = most, .pad_x = 14, .pad_y = 12, .bg = p.text_bg,
                                      .border_color = CUI_COLOR_BORDER_SUBTLE, .border = 1, .radius = 8, .scroll_y = true});
    markdown::view(ctx, "notes", window_->notes);
}

// What the pressed button does, to call once the window is drawn
std::function<void()> UpdateDialog::draw_buttons(cui_ctx* ctx) {
    std::function<void()> pressed;
    const Window& window = *window_;
    const bool downloading = window.percent >= 0;
    // Putting it off on the left; the way to the update on the right, the main one in the accent colour
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 8, .wrap = true});
    if (ui::button(ctx, tr("update.skip"), {.enabled = !window.busy, .id = "skip"})) pressed = [this] { skip(); };
    if (ui::button(ctx, tr(downloading ? "update.cancel" : "update.later"), {.id = "later"})) pressed = [this] { close(); };
    ui::spacer(ctx);
    const ui::Look page_look = window.installable ? ui::Look::Normal : ui::Look::Accent;
    if (ui::button(ctx, tr("update.open_page"), {.look = page_look, .id = "page"}))
        pressed = [this] { engine_->open_page(window_->update.page_url.empty() ? updater::kReleasesPage : window_->update.page_url); };
    if (window.installable &&
        ui::button(ctx, tr("update.install"), {.look = ui::Look::Accent, .enabled = !window.busy, .id = "install"}))
        pressed = [this] { install(); };
    return pressed;
}

void UpdateDialog::frame(cui_ctx* ctx) {
    if (!window_) return;
    // The button or text field behind it would go on hearing the keyboard
    if (window_->open && std::exchange(window_->fresh, false)) ui::drop_focus(ctx);
    const Window& window = *window_;
    const std::string title = tr("update.title") + "###update" + std::to_string(window.id);
    cui_color& text = cui_theme_get(ctx)->colors[CUI_TOKEN_FOREGROUND];
    const cui_color body = std::exchange(text, theme::colors(ctx).heading);  // CUI draws the title in the text colour
    const cui_dialog_opts opts{.width = kWidth, .no_close_button = true, .persistent = true};
    const bool drawn = cui_dialog_begin(ctx, title.c_str(), &window_->open, &opts);
    text = body;
    if (!drawn) {  // it has faded out
        if (!window_->kept) window_.reset();
        return;
    }
    {
        const auto head = ui::column(ctx, {.width = CUI_FILL, .gap = 4});
        ui::text(ctx, tr("update.available", {{"version", window.update.version}}), {.size = 15, .bold = true, .width = CUI_FILL});
        std::string detail = tr("update.installed", {{"version", installed_}});
        if (window.update.prerelease) detail += "  " + tr("update.prerelease_note");
        ui::text(ctx, detail, {.color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL});
    }
    if (!window.notes.empty()) draw_notes(ctx);
    if (!window.status.empty())
        ui::text(ctx, window.status, {.color = window.problem ? CUI_COLOR_DANGER : cui_color{}, .tabular = true, .width = CUI_FILL});
    if (window.percent >= 0) ui::progress(ctx, window.percent / 100.0);
    std::function<void()> pressed = draw_buttons(ctx);
    cui_dialog_end(ctx);
    // A download only ends with its Cancel button
    if (!pressed && window.open && window.percent < 0 && !dialogs::active() && cui_key_pressed(ctx, CUI_KEY_ESCAPE))
        pressed = [this] { close(); };
    if (!pressed) return;
    cui_request_redraw(ctx);
    if (window.open) pressed();
}

void update_dialog::check_now() {
    if (instance) instance->check_now();
}

}  // namespace etvr
