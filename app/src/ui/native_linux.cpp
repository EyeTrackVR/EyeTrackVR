#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#include "ui/native.hpp"

namespace etvr::native {

namespace {

// Xlib connections must not be shared with CUI's thread without locks, so this one is our own
std::mutex mutex;
Display* display = nullptr;
Window wake_target = 0;

// Xlib's own handler ends the program. A wake that comes while the window closes is harmless
int ignore_error(Display*, XErrorEvent*) { return 0; }

Window window_id(void* window) { return static_cast<Window>(reinterpret_cast<uintptr_t>(window)); }

// The state a window opens in; the window manager reads it when the window is mapped
void set_initial_state(Window window, int state) {
    XWMHints hints{};
    if (XWMHints* const old = XGetWMHints(display, window)) {
        hints = *old;
        XFree(old);
    }
    hints.flags |= StateHint;
    hints.initial_state = state;
    XSetWMHints(display, window, &hints);
}

void ask_for_state(Window window, const char* message, long first, long second = 0, long third = 0) {
    XEvent event;
    std::memset(&event, 0, sizeof event);
    event.xclient.type = ClientMessage;
    event.xclient.window = window;
    event.xclient.message_type = XInternAtom(display, message, False);
    event.xclient.format = 32;
    event.xclient.data.l[0] = first;
    event.xclient.data.l[1] = second;
    event.xclient.data.l[2] = third;
    event.xclient.data.l[3] = 1;  // from an application
    XSendEvent(display, DefaultRootWindow(display), False, SubstructureRedirectMask | SubstructureNotifyMask, &event);
}

}  // namespace

void set_wake_window(void* window) {
    std::lock_guard lock(mutex);
    wake_target = window_id(window);
    if (wake_target && !display) {
        XSetErrorHandler(ignore_error);
        display = XOpenDisplay(nullptr);
    }
    if (!wake_target && display) {
        XCloseDisplay(display);
        display = nullptr;
    }
}

void wake() {
    std::lock_guard lock(mutex);
    if (!display || !wake_target) return;
    XEvent event;
    std::memset(&event, 0, sizeof event);
    event.xclient.type = ClientMessage;
    event.xclient.window = wake_target;
    event.xclient.message_type = XInternAtom(display, "_ETVR_WAKE", False);
    event.xclient.format = 32;
    XSendEvent(display, wake_target, False, NoEventMask, &event);
    XFlush(display);
}

bool wants_window_icon() { return true; }

void set_window_icon(void* window, const cv::Mat& rgba) {
    std::lock_guard lock(mutex);
    if (!display || !window || rgba.type() != CV_8UC4) return;
    // Xlib takes 32-bit properties as an array of long
    std::vector<unsigned long> data{static_cast<unsigned long>(rgba.cols), static_cast<unsigned long>(rgba.rows)};
    data.reserve(2 + rgba.total());
    for (int y = 0; y < rgba.rows; y++) {
        const unsigned char* p = rgba.ptr(y);
        for (int x = 0; x < rgba.cols; x++, p += 4)
            data.push_back(static_cast<unsigned long>(p[3]) << 24 | static_cast<unsigned long>(p[0]) << 16 |
                           static_cast<unsigned long>(p[1]) << 8 | p[2]);
    }
    XChangeProperty(display, window_id(window), XInternAtom(display, "_NET_WM_ICON", False), XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(data.data()), static_cast<int>(data.size()));
    XFlush(display);
}

// Asks for the dark or light window frame (GNOME and others that read this GTK hint)
void set_title_bar(void* window, cui_color, bool light) {
    std::lock_guard lock(mutex);
    if (!display || !window) return;
    const char* variant = light ? "light" : "dark";
    XChangeProperty(display, window_id(window), XInternAtom(display, "_GTK_THEME_VARIANT", False),
                    XInternAtom(display, "UTF8_STRING", False), 8, PropModeReplace, reinterpret_cast<const unsigned char*>(variant),
                    static_cast<int>(std::strlen(variant)));
    XFlush(display);
}

void hide_window(void* window) {
    std::lock_guard lock(mutex);
    if (!display || !window) return;
    XWithdrawWindow(display, window_id(window), DefaultScreen(display));
    XFlush(display);
}

void show_window(void* window, bool maximized) {
    std::lock_guard lock(mutex);
    if (!display || !window) return;
    const Window id = window_id(window);
    set_initial_state(id, NormalState);
    XMapRaised(display, id);
    ask_for_state(id, "_NET_ACTIVE_WINDOW", 1);
    if (maximized)
        ask_for_state(id, "_NET_WM_STATE", 1, static_cast<long>(XInternAtom(display, "_NET_WM_STATE_MAXIMIZED_HORZ", False)),
                      static_cast<long>(XInternAtom(display, "_NET_WM_STATE_MAXIMIZED_VERT", False)));
    XFlush(display);
}

void show_minimized(void* window) {
    std::lock_guard lock(mutex);
    if (!display || !window) return;
    set_initial_state(window_id(window), IconicState);
    XMapWindow(display, window_id(window));
    XFlush(display);
}

bool animations_enabled() { return true; }

}  // namespace etvr::native
