#include <windows.h>

#include <dwmapi.h>

#include <atomic>

#include "ui/native.hpp"

namespace etvr::native {

namespace {
std::atomic<HWND> wake_window{nullptr};

// Newer than some SDKs
constexpr DWORD kUseImmersiveDarkMode = 20;
constexpr DWORD kCaptionColor = 35;

constexpr UINT_PTR kMoveTimer = 0x4556;
constexpr UINT kMoveTimerMs = 33;
}  // namespace

std::optional<Mapping> map_file(const paths::fs::path& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    LARGE_INTEGER size{};
    void* data = nullptr;
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0) {
        if (const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_WRITECOPY, 0, 0, nullptr)) {
            data = MapViewOfFile(mapping, FILE_MAP_COPY, 0, 0, 0);
            CloseHandle(mapping);  // the view keeps it open
        }
    }
    CloseHandle(file);
    if (!data) return std::nullopt;
    return Mapping{static_cast<unsigned char*>(data), static_cast<size_t>(size.QuadPart)};
}

// While the user moves or resizes the window, Windows runs a loop of its own, and CUI only draws there when asked to paint
void CALLBACK on_move(HWINEVENTHOOK, DWORD event, HWND window, LONG, LONG, DWORD, DWORD) {
    if (window != wake_window) return;
    if (event == EVENT_SYSTEM_MOVESIZESTART)
        SetTimer(window, kMoveTimer, kMoveTimerMs, [](HWND moved, UINT, UINT_PTR, DWORD) { InvalidateRect(moved, nullptr, FALSE); });
    else
        KillTimer(window, kMoveTimer);
}

void set_wake_window(void* window) {
    static HWINEVENTHOOK move_hook = nullptr;
    wake_window = static_cast<HWND>(window);
    if (window && !move_hook) {
        move_hook = SetWinEventHook(EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND, nullptr, on_move, GetCurrentProcessId(),
                                    GetCurrentThreadId(), WINEVENT_OUTOFCONTEXT);
    } else if (!window && move_hook) {
        UnhookWinEvent(move_hook);
        move_hook = nullptr;
    }
}

void wake() {
    if (const HWND window = wake_window) PostMessageW(window, WM_NULL, 0, 0);
}

bool wants_window_icon() { return false; }

void set_window_icon(void*, const cv::Mat&) {}

void set_title_bar(void* window, cui_color color, bool light) {
    const HWND handle = static_cast<HWND>(window);
    const BOOL dark = !light;
    DwmSetWindowAttribute(handle, kUseImmersiveDarkMode, &dark, sizeof dark);
    // Windows 11; older versions answer with an error and keep the dark or light bar
    const COLORREF caption = RGB(color.r, color.g, color.b);
    DwmSetWindowAttribute(handle, kCaptionColor, &caption, sizeof caption);
}

void hide_window(void* window) { ShowWindow(static_cast<HWND>(window), SW_HIDE); }

void show_window(void* window, bool maximized) {
    const HWND handle = static_cast<HWND>(window);
    ShowWindow(handle, maximized ? SW_SHOWMAXIMIZED : IsIconic(handle) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(handle);
}

void show_minimized(void* window) { ShowWindow(static_cast<HWND>(window), SW_SHOWMINNOACTIVE); }

bool animations_enabled() {
    BOOL enabled = TRUE;
    if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0)) return true;
    return enabled != FALSE;
}

}  // namespace etvr::native
