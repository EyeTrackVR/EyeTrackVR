// What the window needs from the operating system and CUI does not offer
#pragma once
#include <cui/cui.h>

#include <cstddef>
#include <opencv2/core/mat.hpp>
#include <optional>

#include "core/paths.hpp"

namespace etvr::native {

struct Mapping {
    unsigned char* data;
    size_t size;
};
// The file's bytes, read when touched. Writes stay in memory. Never unmapped: fonts are used until the end
std::optional<Mapping> map_file(const paths::fs::path& path);

// The windows below are cui_app_native_window()'s

// wake() ends the wait for input of this window's event loop, from any thread. nullptr: it does nothing
void set_wake_window(void* window);
void wake();

// False when the system shows the icon in the program file or the app bundle
bool wants_window_icon();
// RGBA
void set_window_icon(void* window, const cv::Mat& rgba);
// The title bar's colour, where the system lets a program choose it
void set_title_bar(void* window, cui_color color, bool light);
// Off the screen and the taskbar, with whatever state it has
void hide_window(void* window);
// From hidden or minimized to where it was, on top and with the keyboard. maximized: open it so
void show_window(void* window, bool maximized);
// From hidden to the taskbar or dock
void show_minimized(void* window);
// False when the user turned animations off in the system settings
bool animations_enabled();

}  // namespace etvr::native
