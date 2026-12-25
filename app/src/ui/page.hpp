// What a page of the main window is, and what it can use. Engine objects go to the constructors of the pages that need them
#pragma once
#include <cui/cui.h>

#include <string>
#include <string_view>

#include "core/config.hpp"

namespace etvr {

class Navigator {
public:
    virtual ~Navigator() = default;
    // Shows a page by id, from the next frame on. Unknown ids are logged and ignored. UI thread only
    virtual void show(std::string_view page) = 0;
    // Shows the page that was shown before this one
    virtual void back() = 0;
    virtual const std::string& current() const = 0;
    // Closes the window; Shell::run() returns
    virtual void quit() = 0;
};

struct AppContext {
    ConfigStore& config;
    Navigator& navigator;
};

// How the shell shows a page. Asked for every frame, so it may change
struct PageStyle {
    const char* icon = nullptr;  // with one the page has a button in the top navigation
    bool in_navigation = true;   // false hides that button (the VRCFT page while the module is off)
    bool navigation = true;      // false hides the whole top row (wizard, data collection, bug report, advanced settings)
    bool help_buttons = true;    // the buttons on the left of the bottom row (Shell::set_help_buttons)
    bool bottom_row = true;
    float refresh_hz = 0;        // frames a second while shown even without input, for a live picture. 10 while unfocused
};

// All calls come from the UI thread
class Page {
public:
    virtual ~Page() = default;
    virtual const std::string& title() const = 0;  // the navigation button's text, e.g. tr("nav.tracking")
    virtual PageStyle style() const { return {}; }
    virtual void on_show() {}
    virtual void on_hide() {}
    // Builds the content in the space between the navigation and the bottom row. Not called while the window is hidden or minimized
    virtual void frame(cui_ctx* ctx) = 0;
    // Before every frame() while this is the page shown, and also while the window is hidden or minimized: at least
    // Shell::kTickHz times a second. For what must not wait for a visible window, like a save with a delay
    virtual void tick() {}
    // Buttons for the right end of the bottom row
    virtual void bottom_row(cui_ctx*) {}
};

}  // namespace etvr
