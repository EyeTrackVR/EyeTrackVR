// The per-game part of the "Foveated rendering" section of General settings (settings/dfr_panel.py)
#pragma once
#include <cui/cui.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "platform/os.hpp"
#include "vr/dfr.hpp"
#include "vr/dfr_setup.hpp"

namespace etvr {

// The seams for tests
struct DfrPanelDeps {
    bool windows = os::kIsWindows;
    bool linux_pc = os::kIsLinux;
    std::function<dfr::Status()> status;  // empty: the controller's
    // Blocks, on a thread of its own
    std::function<paths::fs::path(const paths::fs::path& tool_dir, const std::function<void(dfr_setup::Step)>& progress)> set_up =
        [](const paths::fs::path& tool_dir, const std::function<void(dfr_setup::Step)>& progress) {
            return dfr_setup::run(tool_dir, progress);
        };
};

class DfrPanel {
public:
    // gaze_on: "Foveated rendering support" is ticked; enable_gaze ticks and saves it
    DfrPanel(DfrController& controller, ConfigStore& config, std::function<bool()> gaze_on, std::function<void()> enable_gaze,
             DfrPanelDeps deps = {});
    ~DfrPanel();
    DfrPanel(const DfrPanel&) = delete;

    void frame(cui_ctx* ctx);

private:
    class Worker;

    dfr::Status shown_status() const;
    std::string text_of(const dfr::Status& status) const;
    void change_game(const std::string& key, const DfrController::GameChange& change);
    void game_rows(cui_ctx* ctx, const dfr::Status& status, bool usable);
    void action_row(cui_ctx* ctx, const dfr::Status& status);
    void turn_on_gaze();
    void set_up();
    void set_up_done(const paths::fs::path& tool_dir);
    void set_up_failed(dfr_setup::Failure reason);
    void run(std::function<void()> job);

    DfrController& controller_;
    ConfigStore& config_;
    const std::function<bool()> gaze_on_;
    const std::function<void()> enable_gaze_;
    const DfrPanelDeps deps_;

    // The user's choices, shown until the controller has taken them
    std::string changed_game_;
    DfrController::GameChange changes_;
    std::optional<bool> auto_enable_;
    int jobs_ = 0;

    bool setting_up_ = false;
    std::optional<dfr_setup::Step> step_;
    std::shared_ptr<int> alive_ = std::make_shared<int>(0);
    std::unique_ptr<Worker> worker_;
};

}  // namespace etvr
