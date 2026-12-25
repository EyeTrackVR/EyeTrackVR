// The main window: navigation on top, the current page, and a row of buttons at the bottom
#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/paths.hpp"
#include "ui/page.hpp"

namespace etvr {

struct ShellOptions {
    std::string title = "EyeTrackVR";
    int width = 900, height = 760;
    // Remembers the window's size and place between runs. Empty: it always opens at the size above
    paths::fs::path placement_file;
    bool hidden = false;  // starts off the screen, until show_window() or show_minimized()
};

class Shell final : public Navigator {
public:
    static constexpr double kTickHz = 4;

    explicit Shell(ConfigStore& config, ShellOptions options = {});
    ~Shell() override;
    Shell(const Shell&) = delete;

    AppContext context() { return {config_, *this}; }

    // In the order of their navigation buttons. Also possible while the window is open
    void add_page(std::string id, std::unique_ptr<Page> page);
    // The buttons on the left of the bottom row
    void set_help_buttons(std::function<void(cui_ctx*)> build) { help_buttons_ = std::move(build); }
    // Drawn on top of every page: update window, popups
    void add_overlay(std::function<void(cui_ctx*)> build) { overlays_.push_back(std::move(build)); }
    // Runs before every frame, also while the window is hidden or minimized: at least kTickHz times a second
    void set_tick(std::function<void()> tick) { tick_ = std::move(tick); }
    // Runs after another page was shown, with its id; for the first page too
    void set_on_page(std::function<void(const std::string& page)> on_page) { on_page_ = std::move(on_page); }
    // Runs once: when the window is first on the screen
    void set_on_first_visible(std::function<void()> run) { on_first_visible_ = std::move(run); }

    // Opens the window and blocks until it closes. False when the system gave no window. The pages stay until close_pages()
    bool run();
    // Hides the current page and destroys all pages and overlays: they end what they run
    void close_pages();
    // One frame of the window's content, between cui_begin_frame and cui_end_frame
    void frame(cui_ctx* ctx);

    void show(std::string_view page) override;
    void back() override;
    const std::string& current() const override { return current_; }
    void quit() override;

    // ---- The window. UI thread, while run() runs; without a window it counts as visible and focused ----

    bool visible() const;  // on the screen: not hidden and not minimized. Other windows may cover it
    bool focused() const { return focused_; }
    void hide_window();     // gone from the screen and the taskbar. Frames go on, without content
    void show_window();     // from hidden or minimized: on top, with the keyboard
    void show_minimized();  // from hidden: on the taskbar
    // Minimizing hides the window. Set it while something else can bring the window back
    void set_minimize_to_tray(bool on) { minimize_to_tray_ = on; }

private:
    struct Entry {
        std::string id;
        std::unique_ptr<Page> page;
    };

    Page* find(std::string_view id) const;
    void change_page();
    void navigation(cui_ctx* ctx);
    void bottom_row(cui_ctx* ctx, Page& page, const PageStyle& style);
    void guarded(const char* what, const std::function<void()>& build);
    void set_up_window(cui_ctx* ctx);
    void update_window();
    float content(cui_ctx* ctx);
    void schedule(cui_ctx* ctx, float refresh_hz);
    void save_placement();

    ConfigStore& config_;
    ShellOptions options_;
    std::vector<Entry> pages_;
    std::function<void(cui_ctx*)> help_buttons_;
    std::vector<std::function<void(cui_ctx*)>> overlays_;
    std::function<void()> tick_, on_first_visible_;
    std::function<void(const std::string&)> on_page_;
    std::string current_, wanted_, previous_;
    std::string last_error_;
    double next_refresh_ = 0;
    double placement_at_ = 0;  // when it was last looked up
    std::string placement_;    // as in the file
    void* window_ = nullptr;
    bool can_wake_ = false;
    int title_bar_light_ = -1;
    bool hidden_ = false;
    bool minimized_ = false;  // at the start of the frame
    bool minimize_to_tray_ = false;
    bool open_maximized_ = false;  // for the first show of a window that started hidden
    bool focused_ = true;
    bool paused_on_top_ = false;  // Interface Paused goes beside the navigation: the bottom row has no room for it
    double minimized_until_ = 0;  // counts as minimized until then: X11 carries it out some moments later
    std::atomic<bool> woken_{false};
};

}  // namespace etvr
