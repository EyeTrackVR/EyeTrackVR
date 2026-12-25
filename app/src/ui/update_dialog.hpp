// The "a new version is available" window, and the checks that open it (update_dialog.py)
#pragma once
#include <cui/cui.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "contrib/updater.hpp"
#include "core/config.hpp"
#include "core/sync.hpp"
#include "core/version.hpp"

namespace etvr {

// Lives as long as the main window. UI thread only; checks, downloads and the installer run on a thread of its own
class UpdateDialog {
public:
    struct Actions {
        std::function<void()> quit;      // closes the app, once the installer has started
        std::function<void()> to_front;  // brings the main window in front of other apps
    };
    // The work behind the window. Tests replace it. Runs on the worker thread, but for installable and open_page
    struct Engine {
        std::function<std::optional<updater::Update>(const std::string& installed, bool prereleases, const std::string& skipped)> check;
        std::function<paths::fs::path(const updater::Update&, const std::function<void(int64_t done, int64_t total)>& progress,
                                      const Event& cancel)>
            download;
        std::function<bool()> steamvr_running;
        std::function<void(const paths::fs::path& installer)> launch;
        std::function<bool(const updater::Update&)> installable;
        std::function<void(const std::string& url)> open_page;
        static Engine real();
    };

    UpdateDialog(ConfigStore& config, Actions actions, std::string installed = kAppName, Engine engine = Engine::real());
    // Stops a download. An installer that still waits for Windows' permission starts if the user allows it
    ~UpdateDialog();
    UpdateDialog(const UpdateDialog&) = delete;

    // Quiet unless there is a new version. Does nothing when gui_update_check is off. The caller waits for the setup wizard
    // and until the window is on screen
    void check_at_startup();
    // The user asked: also says when there is nothing new, or when it failed. Save gui_update_beta first
    void check_now();
    // Draws the window, if there is one. An overlay of the shell
    void frame(cui_ctx* ctx);
    bool shown() const;

private:
    struct Window;
    class Worker;

    void check(bool manual);
    void show_update(updater::Update update);
    void install();
    void run_installer(paths::fs::path installer, bool steamvr);
    void failed(const char* key);
    void close();
    void skip();
    void draw_notes(cui_ctx* ctx);
    std::function<void()> draw_buttons(cui_ctx* ctx);
    // Runs work on the UI thread later, unless this object is gone
    std::function<void(std::function<void()>)> poster() const;

    ConfigStore& config_;
    const Actions actions_;
    const std::string installed_;
    const std::shared_ptr<const Engine> engine_;
    const std::shared_ptr<char> alive_ = std::make_shared<char>();
    std::unique_ptr<Window> window_;
    std::unique_ptr<Worker> worker_;
    bool checking_ = false;  // a check the user asked for
    int next_id_ = 0;
};

namespace update_dialog {
// General settings' button: check_now() of the app's UpdateDialog. Nothing without one
void check_now();
}  // namespace update_dialog

}  // namespace etvr
