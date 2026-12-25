// A small browser window for the contribution check (pywebview in contributions/verification.run_helper). It runs in a process
// of its own that does nothing else: `EyeTrackVR --contribution-verification`
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>

namespace etvr::webview {

struct Options {
    std::string title;
    std::string url;
    int width = 620, height = 480;  // before display scaling
    int min_width = 480, min_height = 380;
    uint32_t background = 0x202020;  // 0xRRGGBB, shown until the page has loaded
    // The title bar on Windows (native.dark_titlebar): #202020 with #eeeeee text, light #faf9f7 with #1f1d26
    bool light = false;
};

// Used by the control function on its worker thread. Calls block until the window's thread has answered
class Window {
public:
    virtual ~Window() = default;
    // Waits up to seconds; true once the window is closed, by the user or by close()
    virtual bool wait_closed(double seconds) = 0;
    virtual std::optional<std::string> current_url() = 0;  // nullopt before the first page and once closed
    // Runs a JavaScript expression in the page without eval(), which its CSP blocks. A string result, else nullopt.
    // Throws std::runtime_error when the page is not ready
    virtual std::optional<std::string> run_js(const std::string& expression) = 0;
    virtual void close() = 0;  // more than once is fine
};

// Linux: neither WebKitGTK nor the browser that webview_engine.hpp downloads is here
class NoEngine : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// False when this system has no usable engine (WebView2, WKWebView, WebKitGTK or the downloaded browser)
bool available();
// Opens the window and blocks until it is closed and control has returned. Call it on the main thread. Nothing is kept on disk
// (private mode); links to new windows, downloads, file addresses and developer tools are off. control runs on a worker
// thread and may return early; the window then stays open until closed. Throws std::runtime_error when no window can be made,
// NoEngine among them
void run(const Options& options, const std::function<void(Window&)>& control);

}  // namespace etvr::webview
