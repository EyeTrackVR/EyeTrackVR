// A notification area icon with an Open / status / Quit menu, on Windows (utils/tray_icon.py)
#pragma once
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace etvr {

class TrayIcon {
public:
    struct Labels {
        std::string open = "Open";
        std::string quit = "Quit";
    };

    static bool supported();
    // Asks the tray icon of a running copy (this or a Python release) to open its window. False when there is none
    static bool signal_existing();

    // on_open also runs for signal_existing(). Both run on the icon's own thread: pass them on with ui_thread::post
    TrayIcon(std::string tooltip, std::filesystem::path icon_file, std::function<void()> on_open, std::function<void()> on_quit,
             Labels labels);
    ~TrayIcon();  // stop()
    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    // Shows the icon; it comes back by itself when Explorer restarts. Blocks up to timeout_s. False when it isn't there
    bool start(double timeout_s = 3.0);
    // Takes the icon away at once and ends its thread. Any thread, also from a callback; more than once is fine
    void stop();
    bool running() const;
    // The menu's status line ("": none) and the hover text, cut to 127 UTF-16 units. Any thread
    void set_status(const std::string& status, const std::string& tooltip);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace etvr
