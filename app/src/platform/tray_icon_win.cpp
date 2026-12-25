#include "platform/win_util.hpp"

#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <thread>

#include "core/log.hpp"
#include "core/sync.hpp"
#include "platform/tray_icon.hpp"

namespace etvr {

namespace {

const log::Logger logger("tray_icon");

// Python releases of the app use the same class and messages, so either finds the other
constexpr const wchar_t* kWindowClass = L"EyeTrackVRTrayWindow";
constexpr UINT kTray = WM_APP + 1;        // the icon's mouse messages
constexpr UINT kTrayUpdate = WM_APP + 2;  // the tooltip changed
constexpr UINT kTrayShow = WM_APP + 3;    // another copy of the app asks this one to show its window
constexpr size_t kTipMax = 127;           // szTip holds 128 units with the terminator
constexpr UINT kIconId = 1;
constexpr UINT_PTR kOpen = 1, kStatus = 2, kQuit = 3;

std::wstring tip_text(const std::string& text) {
    std::wstring tip = win::wide(text);
    if (tip.size() > kTipMax) {
        tip.resize(kTipMax);
        if (IS_HIGH_SURROGATE(tip.back())) tip.pop_back();
    }
    return tip;
}

}  // namespace

// Shared with the icon's thread, which can outlast the TrayIcon while a callback runs
struct TrayIcon::Impl {
    std::wstring icon_file;
    std::wstring open_label, quit_label;
    std::function<void()> on_open, on_quit;

    std::atomic<HWND> window{nullptr};
    std::atomic<bool> stopping{false};
    Event ready, ended;

    std::mutex thread_mutex;
    std::thread thread;
    bool started = false;

    std::mutex text_mutex;  // the two texts. Held only briefly: set_status() must not wait for Explorer
    std::wstring tooltip, status;
    // Recursive: while Shell_NotifyIconW waits for Explorer, the message about a new taskbar can come in on the same thread
    std::recursive_mutex icon_mutex;
    bool added = false;

    // Only set by the icon's thread, before it adds the icon
    HICON icon = nullptr;
    bool own_icon = false;
    UINT taskbar_created = 0;

    void run() {
        log::set_thread_name("TrayIcon");
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSW window_class{};
        window_class.lpfnWndProc = &Impl::window_proc;
        window_class.hInstance = instance;
        window_class.lpszClassName = kWindowClass;
        if (!RegisterClassW(&window_class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return give_up("RegisterClassW");
        // A top-level window, never shown: message-only ones don't hear about a new taskbar
        const HWND handle = CreateWindowExW(0, kWindowClass, L"EyeTrackVR", 0, 0, 0, 0, 0, nullptr, nullptr, instance, this);
        if (!handle) return give_up("CreateWindowExW");
        taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
        load_icon();
        window = handle;
        if (stopping)
            PostMessageW(handle, WM_CLOSE, 0, 0);
        else if (!add_icon())
            logger.warning("Could not add the tray icon");
        ready.set();
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        delete_icon();
        window = nullptr;
        if (own_icon) DestroyIcon(icon);
        ended.set();
    }

    void give_up(const char* what) {
        logger.error("Could not create the tray icon: {}: {}", what, win::last_error().message());
        ended.set();
        ready.set();
    }

    void load_icon() {
        icon = static_cast<HICON>(LoadImageW(nullptr, icon_file.c_str(), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                             GetSystemMetrics(SM_CYSMICON), LR_LOADFROMFILE));
        own_icon = icon != nullptr;
        // IDI_APPLICATION, which follows UNICODE and is no wide string in every SDK
        if (!icon) icon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
    }

    // With icon_mutex held
    bool notify(DWORD action) {
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof data;
        data.hWnd = window;
        data.uID = kIconId;
        if (action != NIM_DELETE) {
            data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
            data.uCallbackMessage = kTray;
            data.hIcon = icon;
            std::lock_guard lock(text_mutex);
            std::copy(tooltip.begin(), tooltip.end(), data.szTip);
        }
        return Shell_NotifyIconW(action, &data) != FALSE;
    }

    bool add_icon() {
        std::lock_guard lock(icon_mutex);
        // A busy Explorer may add it and still answer with an error: then it can be changed
        added = !stopping && (notify(NIM_ADD) || notify(NIM_MODIFY));
        return added;
    }

    void delete_icon() {
        std::lock_guard lock(icon_mutex);
        if (added && window) notify(NIM_DELETE);
        added = false;
    }

    bool shown() {
        std::lock_guard lock(icon_mutex);
        return added;
    }

    static void call(const std::function<void()>& action) {
        try {
            if (action) action();
        } catch (const std::exception& error) {
            logger.error("Tray icon action failed: {}", error.what());
        }
    }

    void show_menu(HWND handle) {
        std::wstring status_line;
        {
            std::lock_guard lock(text_mutex);
            status_line = status;
        }
        const HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, kOpen, open_label.c_str());
        SetMenuDefaultItem(menu, static_cast<UINT>(kOpen), FALSE);
        if (!status_line.empty()) AppendMenuW(menu, MF_STRING | MF_GRAYED, kStatus, status_line.c_str());
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kQuit, quit_label.c_str());
        POINT point{};
        GetCursorPos(&point);
        // Without this the menu doesn't close when clicking elsewhere (KB135788)
        SetForegroundWindow(handle);
        const auto command = static_cast<UINT_PTR>(
            TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_NONOTIFY | TPM_RETURNCMD, point.x, point.y, 0, handle, nullptr));
        PostMessageW(handle, WM_NULL, 0, 0);
        DestroyMenu(menu);
        if (command == kOpen) call(on_open);
        if (command == kQuit) call(on_quit);
    }

    std::optional<LRESULT> handle_message(HWND handle, UINT message, LPARAM lparam) {
        switch (message) {
            case kTray:
                switch (LOWORD(lparam)) {
                    case WM_LBUTTONUP: call(on_open); break;
                    case WM_RBUTTONUP:
                    case WM_CONTEXTMENU: show_menu(handle); break;
                }
                return 0;
            case kTrayUpdate: {
                std::lock_guard lock(icon_mutex);
                if (added) notify(NIM_MODIFY);
                return 0;
            }
            case kTrayShow: call(on_open); return 0;
            case WM_CLOSE:
                EndMenu();
                DestroyWindow(handle);
                return 0;
            case WM_DESTROY: PostQuitMessage(0); return 0;
        }
        if (taskbar_created && message == taskbar_created) {
            add_icon();  // Explorer restarted: every icon must be added again
            return 0;
        }
        return std::nullopt;
    }

    static LRESULT CALLBACK window_proc(HWND handle, UINT message, WPARAM wparam, LPARAM lparam) {
        if (message == WM_NCCREATE)
            SetWindowLongPtrW(handle, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams));
        if (auto* impl = reinterpret_cast<Impl*>(GetWindowLongPtrW(handle, GWLP_USERDATA))) {
            if (const auto result = impl->handle_message(handle, message, lparam)) return *result;
        }
        return DefWindowProcW(handle, message, wparam, lparam);
    }
};

bool TrayIcon::supported() { return true; }

bool TrayIcon::signal_existing() {
    const HWND window = FindWindowW(kWindowClass, nullptr);
    if (!window) return false;
    AllowSetForegroundWindow(ASFW_ANY);  // so it may bring its window to the front
    return PostMessageW(window, kTrayShow, 0, 0) != FALSE;
}

TrayIcon::TrayIcon(std::string tooltip, std::filesystem::path icon_file, std::function<void()> on_open, std::function<void()> on_quit,
                   Labels labels)
    : impl_(std::make_shared<Impl>()) {
    impl_->tooltip = tip_text(tooltip);
    impl_->icon_file = icon_file.wstring();
    impl_->on_open = std::move(on_open);
    impl_->on_quit = std::move(on_quit);
    impl_->open_label = win::wide(labels.open);
    impl_->quit_label = win::wide(labels.quit);
}

TrayIcon::~TrayIcon() { stop(); }

bool TrayIcon::start(double timeout_s) {
    {
        std::lock_guard lock(impl_->thread_mutex);
        if (impl_->stopping) return false;
        if (!impl_->started) {
            impl_->started = true;
            impl_->thread = std::thread([impl = impl_] { impl->run(); });
        }
    }
    impl_->ready.wait_for(timeout_s);
    return running() && impl_->shown();
}

void TrayIcon::stop() {
    impl_->stopping = true;
    std::thread thread;
    {
        std::lock_guard lock(impl_->thread_mutex);
        thread = std::move(impl_->thread);
    }
    if (!thread.joinable()) return;
    impl_->delete_icon();
    if (const HWND window = impl_->window) PostMessageW(window, WM_CLOSE, 0, 0);
    // A callback may be running, or be what called us. The thread owns what it still needs
    if (thread.get_id() != std::this_thread::get_id() && impl_->ended.wait_for(1.0))
        thread.join();
    else
        thread.detach();
}

bool TrayIcon::running() const { return impl_->window != nullptr; }

void TrayIcon::set_status(const std::string& status, const std::string& tooltip) {
    std::wstring tip = tip_text(tooltip);
    {
        std::lock_guard lock(impl_->text_mutex);
        impl_->status = win::wide(status);
        if (impl_->tooltip == tip) return;
        impl_->tooltip = std::move(tip);
    }
    if (const HWND window = impl_->window) PostMessageW(window, kTrayUpdate, 0, 0);
}

}  // namespace etvr
