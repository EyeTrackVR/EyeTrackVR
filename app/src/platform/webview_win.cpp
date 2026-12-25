// WebView2, the browser engine that comes with Windows 11 and Edge. It is found and loaded here, as WebView2Loader.dll would,
// and its COM interfaces are called by position, so the app needs neither that file nor the SDK
#include "platform/win_util.hpp"

#include <dwmapi.h>
#include <objbase.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <type_traits>

#include "platform/private_files.hpp"
#include "platform/webview_worker.hpp"

namespace etvr::webview {

namespace {

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------- WebView2.h, as far as it is needed

struct Color {  // COREWEBVIEW2_COLOR
    BYTE a, r, g, b;
};

// Places in the interfaces' function tables, IUnknown's three included
namespace slot {
// ICoreWebView2Environment, from ...Environment10 on also with options
constexpr size_t kCreateController = 3, kCreateControllerOptions = 20, kCreateControllerWithOptions = 21;
// ICoreWebView2ControllerOptions
constexpr size_t kPutIsInPrivateModeEnabled = 6;
// ICoreWebView2Controller, ...Controller2
constexpr size_t kPutBounds = 6, kMoveFocus = 12, kNotifyParentWindowPositionChanged = 23, kClose = 24, kGetCoreWebView2 = 25,
                 kPutDefaultBackgroundColor = 27;
// ICoreWebView2, ICoreWebView2_4
constexpr size_t kGetSettings = 3, kGetSource = 4, kNavigate = 5, kAddNavigationStarting = 7, kExecuteScript = 29,
                 kGetBrowserProcessId = 37, kAddNewWindowRequested = 44, kAddDownloadStarting = 75;
// ICoreWebView2Settings, ...Settings3
constexpr size_t kPutIsStatusBarEnabled = 10, kPutAreDevToolsEnabled = 12, kPutAreDefaultContextMenusEnabled = 14,
                 kPutAreBrowserAcceleratorKeysEnabled = 24;
// The events' arguments
constexpr size_t kNavigationGetUri = 3, kNavigationPutCancel = 8, kNewWindowPutHandled = 6, kDownloadPutCancel = 5, kDownloadPutHandled = 9;
}  // namespace slot

constexpr IID kEnvironment10 = {0xee0eb9df, 0x6f12, 0x46ce, {0xb5, 0x3f, 0x3f, 0x47, 0xb9, 0xc9, 0x28, 0xe0}};
constexpr IID kController2 = {0xc979903e, 0xd4ca, 0x4228, {0x92, 0xeb, 0x47, 0xee, 0x3f, 0xa9, 0x6e, 0xab}};
constexpr IID kWebView4 = {0x20d02d59, 0x6df2, 0x42dc, {0xbd, 0x06, 0xf9, 0x8a, 0x69, 0x4b, 0x13, 0x02}};
constexpr IID kSettings3 = {0xfdb5ab74, 0xaf33, 0x4854, {0x84, 0xf0, 0x0a, 0x63, 0x1d, 0xeb, 0x5e, 0xba}};
constexpr IID kEnvironmentHandler = {0x4e8a3389, 0xc9d8, 0x4bd2, {0xb6, 0xb5, 0x12, 0x4f, 0xee, 0x6c, 0xc1, 0x4d}};
constexpr IID kControllerHandler = {0x6c4819f3, 0xc9b7, 0x4260, {0x81, 0x27, 0xc9, 0xf5, 0xbd, 0xe7, 0xf6, 0x8c}};
constexpr IID kScriptHandler = {0x49511172, 0xcc67, 0x4bca, {0x99, 0x23, 0x13, 0x71, 0x12, 0xf4, 0xc4, 0xcc}};
constexpr IID kNavigationHandler = {0x9adbe429, 0xf36d, 0x432b, {0x9d, 0xdc, 0xf8, 0x88, 0x1f, 0xbd, 0x76, 0xe3}};
constexpr IID kNewWindowHandler = {0xd4c185fe, 0xc81c, 0x4989, {0x97, 0xaf, 0x2d, 0x3f, 0xa7, 0xab, 0x56, 0x51}};
constexpr IID kDownloadHandler = {0xefedc989, 0xc396, 0x41ca, {0x83, 0xf7, 0x07, 0xf8, 0x45, 0xa5, 0x57, 0x24}};

// The argument types must be exactly those of the interface
template <class... Args> HRESULT call(IUnknown* object, size_t place, Args... args) {
    using Method = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, Args...);
    void* const* const table = *reinterpret_cast<void***>(object);
    return reinterpret_cast<Method>(table[place])(object, args...);
}

// An object with one method, Invoke
template <class... Args> class Handler final : public IUnknown {
public:
    Handler(const IID& iid, std::function<void(Args...)> function) : iid_(iid), function_(std::move(function)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        const bool known = IsEqualIID(iid, iid_) || IsEqualIID(iid, IID_IUnknown);
        *out = known ? this : nullptr;
        if (known) AddRef();
        return known ? S_OK : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --references_;
        if (!left) delete this;
        return left;
    }
    virtual HRESULT STDMETHODCALLTYPE Invoke(Args... args) {
        function_(args...);
        return S_OK;
    }

private:
    ~Handler() = default;
    const IID iid_;
    const std::function<void(Args...)> function_;
    std::atomic<ULONG> references_{1};
};

template <class... Args> ComPtr<IUnknown> handler(const IID& iid, std::type_identity_t<std::function<void(Args...)>> function) {
    ComPtr<IUnknown> object;
    object.Attach(new Handler<Args...>(iid, std::move(function)));
    return object;
}

std::string take_text(LPWSTR text) {
    const std::string out = text ? win::utf8(text) : std::string();
    CoTaskMemFree(text);
    return out;
}

// ---------------------------------------------------------------- finding the engine

// The DLL of the installed WebView2 runtime, "" when there is none
std::wstring find_engine() {
#if defined(_M_ARM64) || defined(__aarch64__)
    constexpr const wchar_t* kArchitecture = L"arm64";
#elif defined(_WIN64)
    constexpr const wchar_t* kArchitecture = L"x64";
#else
    constexpr const wchar_t* kArchitecture = L"x86";
#endif
    constexpr const wchar_t* kKey = L"SOFTWARE\\Microsoft\\EdgeUpdate\\ClientState\\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}";
    for (const HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        wchar_t folder[MAX_PATH] = {};
        DWORD bytes = sizeof folder;
        if (RegGetValueW(root, kKey, L"EBWebView", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, nullptr, folder, &bytes) != ERROR_SUCCESS)
            continue;
        const auto dll = paths::fs::path(folder) / L"EBWebView" / kArchitecture / L"EmbeddedBrowserWebView.dll";
        std::error_code ignored;
        if (paths::fs::is_regular_file(dll, ignored)) return dll.wstring();
    }
    return {};
}

HRESULT create_environment(const std::wstring& data_folder, IUnknown* completed) {
    using Create = HRESULT(STDMETHODCALLTYPE*)(bool check_running_instance, int runtime_type, PCWSTR data_folder, IUnknown* options,
                                               IUnknown* completed);
    const std::wstring dll = find_engine();
    if (dll.empty()) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    const HMODULE engine = LoadLibraryW(dll.c_str());  // stays loaded: its threads outlive the window
    if (!engine) return HRESULT_FROM_WIN32(GetLastError());
    const auto create = reinterpret_cast<Create>(
        reinterpret_cast<void*>(GetProcAddress(engine, "CreateWebViewEnvironmentWithOptionsInternal")));
    if (!create) return HRESULT_FROM_WIN32(GetLastError());
    constexpr int kInstalledRuntime = 0;
    return create(true, kInstalledRuntime, data_folder.c_str(), nullptr, completed);
}

// ---------------------------------------------------------------- the window

constexpr const wchar_t* kWindowClass = L"EyeTrackVRWebView";
constexpr UINT kRunWork = WM_APP + 1;

COLORREF color_ref(uint32_t rgb) { return RGB((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF); }

void style_title_bar(HWND window, bool light) {
    // Names newer than some SDKs. Windows 10 answers the colours with an error and keeps the dark or light bar
    constexpr DWORD kDarkMode = 20, kCaptionColor = 35, kTextColor = 36;
    const BOOL dark = !light;
    const COLORREF caption = color_ref(light ? 0xFAF9F7 : 0x202020), text = color_ref(light ? 0x1F1D26 : 0xEEEEEE);
    DwmSetWindowAttribute(window, kDarkMode, &dark, sizeof dark);
    DwmSetWindowAttribute(window, kCaptionColor, &caption, sizeof caption);
    DwmSetWindowAttribute(window, kTextColor, &text, sizeof text);
}

class WebView2Window final : public WindowBase {
public:
    explicit WebView2Window(const Options& options)
        : options_(options), thread_(GetCurrentThreadId()), background_(CreateSolidBrush(color_ref(options.background))) {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);  // fails when the program's manifest has done it
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW window_class{};
        window_class.cbSize = sizeof window_class;
        window_class.lpfnWndProc = &WebView2Window::window_proc;
        window_class.hInstance = instance;
        window_class.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));  // the program's
        window_class.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
        window_class.lpszClassName = kWindowClass;
        RegisterClassExW(&window_class);
        const UINT dpi = GetDpiForSystem();
        const int width = MulDiv(options.width, static_cast<int>(dpi), 96), height = MulDiv(options.height, static_cast<int>(dpi), 96);
        RECT screen{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &screen, 0);
        const int x = std::max<int>(screen.left, (screen.left + screen.right - width) / 2);
        const int y = std::max<int>(screen.top, (screen.top + screen.bottom - height) / 2);
        const HWND window = CreateWindowExW(0, kWindowClass, win::wide(options.title).c_str(), WS_OVERLAPPEDWINDOW, x, y, width, height,
                                            nullptr, nullptr, instance, this);
        if (!window) throw std::runtime_error("CreateWindowExW failed: " + win::last_error().message());
        style_title_bar(window, options.light);
        ShowWindow(window, SW_SHOWNORMAL);
        SetForegroundWindow(window);

        const auto completed = handler<HRESULT, IUnknown*>(
            kEnvironmentHandler, [this](HRESULT error, IUnknown* environment) { on_environment(error, environment); });
        const HRESULT result = create_environment(data_folder_.path().wstring(), completed.Get());
        if (FAILED(result)) {
            DestroyWindow(window);
            throw std::runtime_error(error_text(result));
        }
    }
    ~WebView2Window() override {
        if (const HWND window = window_) DestroyWindow(window);
        environment_.Reset();
        // Its files can only be deleted once it has ended
        if (browser_) WaitForSingleObject(browser_.get(), 3000);
        DeleteObject(background_);
    }

    void run_loop() {
        MSG message;
        while (!finished()) {
            // With a limit: a wake() that comes while the user moves or resizes the window is lost
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 500, QS_ALLINPUT);
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
    }
    void wake() override { PostThreadMessageW(thread_, WM_NULL, 0, 0); }
    // Why the engine did not start, "" when it did
    const std::string& failure() const { return failure_; }

protected:
    void on_window_thread(std::function<void()> work) override {
        auto* const item = new std::function<void()>(std::move(work));
        const HWND window = window_;
        if (!window || !PostMessageW(window, kRunWork, 0, reinterpret_cast<LPARAM>(item))) delete item;
    }

    std::optional<std::string> page_url() override {
        LPWSTR url = nullptr;
        if (!page_ || FAILED(call(page_.Get(), slot::kGetSource, &url))) return std::nullopt;
        return take_text(url);
    }

    void evaluate(const std::string& expression, ScriptDone done) override {
        const auto shared = std::make_shared<ScriptDone>(std::move(done));
        const auto completed = handler<HRESULT, LPCWSTR>(kScriptHandler, [shared](HRESULT error, LPCWSTR text) {
            if (FAILED(error) || !text) return (*shared)({});
            const auto value = nlohmann::json::parse(win::utf8(text), nullptr, false);
            if (value.is_string()) return (*shared)({ScriptResult::Kind::Text, value.get<std::string>()});
            (*shared)({ScriptResult::Kind::Other, {}});
        });
        const std::wstring script = win::wide(expression);
        if (!page_ || FAILED(call(page_.Get(), slot::kExecuteScript, script.c_str(), completed.Get()))) (*shared)({});
    }

    void close_window() override {
        if (const HWND window = window_) DestroyWindow(window);
    }

private:
    static std::string error_text(HRESULT result) {
        return "WebView2 did not start: " + std::system_category().message(static_cast<int>(result));
    }

    void fail(HRESULT result) {
        failure_ = error_text(result);
        close_window();
    }

    void on_environment(HRESULT error, IUnknown* environment) {
        const HWND window = window_;
        if (!window) return;
        if (FAILED(error) || !environment) return fail(FAILED(error) ? error : E_FAIL);
        environment_ = environment;
        const auto completed = handler<HRESULT, IUnknown*>(
            kControllerHandler, [this](HRESULT result, IUnknown* controller) { on_controller(result, controller); });
        // In private mode, from Edge 104 on. The data folder is deleted in any case
        ComPtr<IUnknown> with_options, options;
        HRESULT result = E_NOINTERFACE;
        if (SUCCEEDED(environment->QueryInterface(kEnvironment10, reinterpret_cast<void**>(with_options.GetAddressOf()))) &&
            SUCCEEDED(call(with_options.Get(), slot::kCreateControllerOptions, options.GetAddressOf()))) {
            call(options.Get(), slot::kPutIsInPrivateModeEnabled, BOOL{TRUE});
            result = call(with_options.Get(), slot::kCreateControllerWithOptions, window, options.Get(), completed.Get());
        }
        if (FAILED(result)) result = call(environment, slot::kCreateController, window, completed.Get());
        if (FAILED(result)) fail(result);
    }

    void on_controller(HRESULT error, IUnknown* controller) {
        if (!window_) {
            if (controller) call(controller, slot::kClose);
            return;
        }
        if (FAILED(error) || !controller) return fail(FAILED(error) ? error : E_FAIL);
        controller_ = controller;
        if (const HRESULT result = call(controller, slot::kGetCoreWebView2, page_.ReleaseAndGetAddressOf()); FAILED(result) || !page_)
            return fail(FAILED(result) ? result : E_FAIL);
        UINT32 browser = 0;
        if (SUCCEEDED(call(page_.Get(), slot::kGetBrowserProcessId, &browser)))
            browser_ = win::own(OpenProcess(SYNCHRONIZE, FALSE, browser));

        ComPtr<IUnknown> controller2;
        if (SUCCEEDED(controller_.CopyTo(kController2, reinterpret_cast<void**>(controller2.GetAddressOf())))) {
            const uint32_t rgb = options_.background;
            call(controller2.Get(), slot::kPutDefaultBackgroundColor,
                 Color{255, static_cast<BYTE>(rgb >> 16), static_cast<BYTE>(rgb >> 8), static_cast<BYTE>(rgb)});
        }
        ComPtr<IUnknown> settings, settings3;
        if (SUCCEEDED(call(page_.Get(), slot::kGetSettings, settings.GetAddressOf()))) {
            for (const size_t setting :
                 {slot::kPutIsStatusBarEnabled, slot::kPutAreDevToolsEnabled, slot::kPutAreDefaultContextMenusEnabled})
                call(settings.Get(), setting, BOOL{FALSE});
            if (SUCCEEDED(settings.CopyTo(kSettings3, reinterpret_cast<void**>(settings3.GetAddressOf()))))
                call(settings3.Get(), slot::kPutAreBrowserAcceleratorKeysEnabled, BOOL{FALSE});
        }

        const auto listen = [](IUnknown* page, size_t event, const IID& iid, std::function<void(IUnknown*, IUnknown*)> on_event) {
            INT64 token = 0;  // EventRegistrationToken
            call(page, event, handler<IUnknown*, IUnknown*>(iid, std::move(on_event)).Get(), &token);
        };
        listen(page_.Get(), slot::kAddNavigationStarting, kNavigationHandler, [](IUnknown*, IUnknown* event) {
            LPWSTR url = nullptr;
            call(event, slot::kNavigationGetUri, &url);
            if (take_text(url).rfind("file:", 0) == 0) call(event, slot::kNavigationPutCancel, BOOL{TRUE});
        });
        listen(page_.Get(), slot::kAddNewWindowRequested, kNewWindowHandler,
               [](IUnknown*, IUnknown* event) { call(event, slot::kNewWindowPutHandled, BOOL{TRUE}); });
        ComPtr<IUnknown> page4;
        if (SUCCEEDED(page_.CopyTo(kWebView4, reinterpret_cast<void**>(page4.GetAddressOf()))))
            listen(page4.Get(), slot::kAddDownloadStarting, kDownloadHandler, [](IUnknown*, IUnknown* event) {
                call(event, slot::kDownloadPutCancel, BOOL{TRUE});
                call(event, slot::kDownloadPutHandled, BOOL{TRUE});
            });

        fit_page();
        const std::wstring url = win::wide(options_.url);
        if (const HRESULT result = call(page_.Get(), slot::kNavigate, url.c_str()); FAILED(result)) return fail(result);
        focus_page();
    }

    void fit_page() {
        RECT area{};
        if (controller_ && GetClientRect(window_, &area)) call(controller_.Get(), slot::kPutBounds, area);
    }
    void focus_page() {
        constexpr int kProgrammatic = 0;
        if (controller_) call(controller_.Get(), slot::kMoveFocus, kProgrammatic);
    }

    LRESULT handle_message(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        switch (message) {
            case kRunWork: {
                const std::unique_ptr<std::function<void()>> work(reinterpret_cast<std::function<void()>*>(lparam));
                (*work)();
                return 0;
            }
            case WM_SIZE:
                if (wparam != SIZE_MINIMIZED) fit_page();
                return 0;
            case WM_MOVE:
                if (controller_) call(controller_.Get(), slot::kNotifyParentWindowPositionChanged);
                return 0;
            case WM_SETFOCUS: focus_page(); return 0;
            case WM_ERASEBKGND: {
                RECT area{};
                GetClientRect(window, &area);
                FillRect(reinterpret_cast<HDC>(wparam), &area, background_);
                return 1;
            }
            case WM_GETMINMAXINFO: {
                const int dpi = static_cast<int>(GetDpiForWindow(window));
                auto* const limits = reinterpret_cast<MINMAXINFO*>(lparam);
                limits->ptMinTrackSize = {MulDiv(options_.min_width, dpi, 96), MulDiv(options_.min_height, dpi, 96)};
                return 0;
            }
            case WM_DPICHANGED: {
                const RECT& area = *reinterpret_cast<const RECT*>(lparam);
                SetWindowPos(window, nullptr, area.left, area.top, area.right - area.left, area.bottom - area.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                return 0;
            }
            case WM_DESTROY:
                if (controller_) call(controller_.Get(), slot::kClose);
                page_.Reset();
                controller_.Reset();
                window_ = nullptr;
                mark_closed();
                return 0;
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }

    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<WebView2Window*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<WebView2Window*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->window_ = window;
        }
        return self ? self->handle_message(window, message, wparam, lparam) : DefWindowProcW(window, message, wparam, lparam);
    }

    const Options options_;
    const DWORD thread_;
    const HBRUSH background_;
    const private_files::TempDir data_folder_{"EyeTrackVR-webview-"};
    std::atomic<HWND> window_{nullptr};  // nullptr once closed
    ComPtr<IUnknown> environment_, controller_, page_;
    win::Handle browser_;
    std::string failure_;
};

struct ComApartment {
    const HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ~ComApartment() {
        if (SUCCEEDED(result)) CoUninitialize();
    }
};

}  // namespace

bool available() { return !find_engine().empty(); }

void run(const Options& options, const std::function<void(Window&)>& control) {
    const ComApartment apartment;
    WebView2Window window(options);
    {
        Worker worker(window, control);
        window.run_loop();
        worker.finish();
    }
    if (!window.failure().empty()) throw std::runtime_error(window.failure());
}

}  // namespace etvr::webview
