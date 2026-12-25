// WebKitGTK, loaded at runtime: distributions ship it as one of three versions, or not at all. The system updates it, so it comes
// before the downloaded browser
#include <dlfcn.h>

#include <stdexcept>

#include "core/log.hpp"
#include "core/paths.hpp"
#include "platform/os.hpp"
#include "platform/webview_engine.hpp"
#include "platform/webview_engine_window.hpp"
#include "platform/webview_worker.hpp"

namespace etvr::webview {

namespace {

const log::Logger logger("webview");

// Types and constants of GLib, GTK, JavaScriptCore and WebKitGTK, all opaque here
struct Object;
using Callback = void (*)();
constexpr int kPriorityDefault = 0;
constexpr int kPolicyNavigation = 0, kPolicyNewWindow = 1, kPolicyResponse = 2;  // WebKitPolicyDecisionType

struct Library {
    void* handle = nullptr;
    bool gtk4 = false;

    // GLib
    int (*g_main_context_iteration)(void*, int) = nullptr;
    void (*g_main_context_wakeup)(void*) = nullptr;
    unsigned (*g_idle_add_full)(int, int (*)(void*), void*, void (*)(void*)) = nullptr;
    unsigned long (*g_signal_connect_data)(void*, const char*, Callback, void*, void*, int) = nullptr;
    unsigned (*g_signal_handlers_disconnect_matched)(void*, int, unsigned, unsigned, void*, void*, void*) = nullptr;
    void* (*g_object_new)(unsigned long, const char*, ...) = nullptr;
    void (*g_object_set)(void*, const char*, ...) = nullptr;
    void (*g_object_unref)(void*) = nullptr;
    void (*g_free)(void*) = nullptr;
    // GTK
    Object* (*gtk_settings_get_default)() = nullptr;
    void (*gtk_window_set_title)(Object*, const char*) = nullptr;
    void (*gtk_window_set_default_size)(Object*, int, int) = nullptr;
    void (*gtk_widget_set_size_request)(Object*, int, int) = nullptr;
    void (*gtk_window_present)(Object*) = nullptr;
    // JavaScriptCore
    int (*jsc_value_is_string)(Object*) = nullptr;
    char* (*jsc_value_to_string)(Object*) = nullptr;
    // WebKit
    unsigned long (*webkit_web_view_get_type)() = nullptr;
    void (*webkit_web_view_load_uri)(Object*, const char*) = nullptr;
    const char* (*webkit_web_view_get_uri)(Object*) = nullptr;
    void (*webkit_web_view_set_background_color)(Object*, const void*) = nullptr;
    Object* (*webkit_navigation_policy_decision_get_navigation_action)(Object*) = nullptr;
    Object* (*webkit_navigation_action_get_request)(Object*) = nullptr;
    const char* (*webkit_uri_request_get_uri)(Object*) = nullptr;
    int (*webkit_response_policy_decision_is_mime_type_supported)(Object*) = nullptr;
    void (*webkit_policy_decision_ignore)(Object*) = nullptr;
    void (*webkit_download_cancel)(Object*) = nullptr;
    // GTK 3 only
    int (*gtk3_init_check)(int*, char***) = nullptr;
    Object* (*gtk3_window_new)(int) = nullptr;
    void (*gtk_container_add)(Object*, Object*) = nullptr;
    void (*gtk_widget_show_all)(Object*) = nullptr;
    void (*gtk_widget_destroy)(Object*) = nullptr;
    int (*gtk_window_set_icon_from_file)(Object*, const char*, void*) = nullptr;
    Object* (*webkit_web_context_new_ephemeral)() = nullptr;
    // GTK 4 only
    int (*gtk4_init_check)() = nullptr;
    Object* (*gtk4_window_new)() = nullptr;
    void (*gtk_window_set_child)(Object*, Object*) = nullptr;
    void (*gtk_window_destroy)(Object*) = nullptr;
    Object* (*webkit_network_session_new_ephemeral)() = nullptr;
    // From 2.40, or the older pair
    void (*webkit_web_view_evaluate_javascript)(Object*, const char*, long, const char*, const char*, void*,
                                                void (*)(Object*, Object*, void*), void*) = nullptr;
    Object* (*webkit_web_view_evaluate_javascript_finish)(Object*, Object*, void*) = nullptr;
    void (*webkit_web_view_run_javascript)(Object*, const char*, void*, void (*)(Object*, Object*, void*), void*) = nullptr;
    Object* (*webkit_web_view_run_javascript_finish)(Object*, Object*, void*) = nullptr;
    Object* (*webkit_javascript_result_get_js_value)(Object*) = nullptr;
    void (*webkit_javascript_result_unref)(Object*) = nullptr;

    template <class F> bool get(F& function, const char* name) {
        function = reinterpret_cast<F>(dlsym(handle, name));  // finds the libraries it depends on too
        return function != nullptr;
    }

    bool load(const char* file, bool is_gtk4) {
        handle = dlopen(file, RTLD_LAZY | RTLD_GLOBAL);
        if (!handle) {
            // Installed, but something that it needs is not
            const std::string error = dlerror();
            if (error.rfind(std::string(file) + ":", 0) != 0) logger.warning("{} can't be used: {}", file, error);
            return false;
        }
        gtk4 = is_gtk4;
#define ETVR_GET(name) get(name, #name)
        bool ok = ETVR_GET(g_main_context_iteration) && ETVR_GET(g_main_context_wakeup) && ETVR_GET(g_idle_add_full) &&
                  ETVR_GET(g_signal_connect_data) && ETVR_GET(g_signal_handlers_disconnect_matched) && ETVR_GET(g_object_new) &&
                  ETVR_GET(g_object_set) && ETVR_GET(g_object_unref) && ETVR_GET(g_free) && ETVR_GET(gtk_settings_get_default) &&
                  ETVR_GET(gtk_window_set_title) && ETVR_GET(gtk_window_set_default_size) && ETVR_GET(gtk_widget_set_size_request) &&
                  ETVR_GET(gtk_window_present) && ETVR_GET(jsc_value_is_string) && ETVR_GET(jsc_value_to_string) &&
                  ETVR_GET(webkit_web_view_get_type) && ETVR_GET(webkit_web_view_load_uri) && ETVR_GET(webkit_web_view_get_uri) &&
                  ETVR_GET(webkit_web_view_set_background_color) && ETVR_GET(webkit_navigation_policy_decision_get_navigation_action) &&
                  ETVR_GET(webkit_navigation_action_get_request) && ETVR_GET(webkit_uri_request_get_uri) &&
                  ETVR_GET(webkit_response_policy_decision_is_mime_type_supported) && ETVR_GET(webkit_policy_decision_ignore) &&
                  ETVR_GET(webkit_download_cancel);
        if (gtk4)
            ok = ok && get(gtk4_init_check, "gtk_init_check") && get(gtk4_window_new, "gtk_window_new") && ETVR_GET(gtk_window_set_child) &&
                 ETVR_GET(gtk_window_destroy) && ETVR_GET(webkit_network_session_new_ephemeral);
        else
            ok = ok && get(gtk3_init_check, "gtk_init_check") && get(gtk3_window_new, "gtk_window_new") && ETVR_GET(gtk_container_add) &&
                 ETVR_GET(gtk_widget_show_all) && ETVR_GET(gtk_widget_destroy) && ETVR_GET(gtk_window_set_icon_from_file) &&
                 ETVR_GET(webkit_web_context_new_ephemeral);
        if (!ETVR_GET(webkit_web_view_evaluate_javascript) || !ETVR_GET(webkit_web_view_evaluate_javascript_finish)) {
            webkit_web_view_evaluate_javascript = nullptr;
            ok = ok && ETVR_GET(webkit_web_view_run_javascript) && ETVR_GET(webkit_web_view_run_javascript_finish) &&
                 ETVR_GET(webkit_javascript_result_get_js_value) && ETVR_GET(webkit_javascript_result_unref);
        }
#undef ETVR_GET
        return ok;
    }
};

// nullptr when the system has none. Stays loaded: GTK can't be unloaded
const Library* library() {
    static const std::unique_ptr<const Library> loaded = []() -> std::unique_ptr<const Library> {
        // GTK 3 and 4 don't mix in one process, so the first that opens decides
        for (const auto& [file, gtk4] : {std::pair("libwebkit2gtk-4.1.so.0", false), std::pair("libwebkitgtk-6.0.so.4", true),
                                         std::pair("libwebkit2gtk-4.0.so.37", false)}) {
            auto library = std::make_unique<Library>();
            if (library->load(file, gtk4)) return library;
            if (library->handle) return nullptr;
        }
        return nullptr;
    }();
    return loaded.get();
}

class GtkWindow final : public WindowBase {
public:
    GtkWindow(const Library& library, const Options& options) : lib_(library) {
        // Buffers shared with the graphics card leave the page blank with some drivers
        os::set_env("WEBKIT_DISABLE_DMABUF_RENDERER", "1", false);
        if (!(lib_.gtk4 ? lib_.gtk4_init_check() : lib_.gtk3_init_check(nullptr, nullptr)))
            throw std::runtime_error("GTK could not open the display");
        if (Object* settings = lib_.gtk_settings_get_default())
            lib_.g_object_set(settings, "gtk-application-prefer-dark-theme", options.light ? 0 : 1, nullptr);
        window_ = lib_.gtk4 ? lib_.gtk4_window_new() : lib_.gtk3_window_new(0);
        lib_.gtk_window_set_title(window_, options.title.c_str());
        lib_.gtk_window_set_default_size(window_, options.width, options.height);
        lib_.gtk_widget_set_size_request(window_, options.min_width, options.min_height);

        // Neither cookies nor a cache are kept
        session_ = lib_.gtk4 ? lib_.webkit_network_session_new_ephemeral() : lib_.webkit_web_context_new_ephemeral();
        connect(session_, "download-started", reinterpret_cast<Callback>(&GtkWindow::on_download));
        view_ = static_cast<Object*>(lib_.g_object_new(lib_.webkit_web_view_get_type(), lib_.gtk4 ? "network-session" : "web-context",
                                                       static_cast<void*>(session_), nullptr));
        set_background(options.background);
        connect(view_, "decide-policy", reinterpret_cast<Callback>(&GtkWindow::on_policy));
        connect(view_, "context-menu", reinterpret_cast<Callback>(&GtkWindow::on_context_menu));
        connect(window_, "destroy", reinterpret_cast<Callback>(&GtkWindow::on_destroy));
        if (lib_.gtk4) {
            lib_.gtk_window_set_child(window_, view_);
        } else {
            lib_.gtk_window_set_icon_from_file(window_, paths::resource("assets/images/logo.png").c_str(), nullptr);
            lib_.gtk_container_add(window_, view_);
            lib_.gtk_widget_show_all(window_);
        }
        lib_.gtk_window_present(window_);
        lib_.webkit_web_view_load_uri(view_, options.url.c_str());
    }
    ~GtkWindow() override {
        close_window();
        disconnect(session_);
        lib_.g_object_unref(session_);
    }

    void run_loop() {
        while (!finished()) lib_.g_main_context_iteration(nullptr, 1);
    }
    void wake() override { lib_.g_main_context_wakeup(nullptr); }

protected:
    void on_window_thread(std::function<void()> work) override {
        lib_.g_idle_add_full(
            kPriorityDefault,
            [](void* data) {
                (*static_cast<std::function<void()>*>(data))();
                return 0;
            },
            new std::function<void()>(std::move(work)), [](void* data) { delete static_cast<std::function<void()>*>(data); });
    }

    std::optional<std::string> page_url() override {
        const char* url = view_ ? lib_.webkit_web_view_get_uri(view_) : nullptr;
        return url && *url ? std::optional<std::string>(url) : std::nullopt;
    }

    void evaluate(const std::string& expression, ScriptDone done) override {
        if (!view_) return done({});
        auto* request = new Script{lib_, std::move(done)};
        if (lib_.webkit_web_view_evaluate_javascript)
            lib_.webkit_web_view_evaluate_javascript(view_, expression.c_str(), -1, nullptr, nullptr, nullptr, &GtkWindow::on_evaluated,
                                                     request);
        else
            lib_.webkit_web_view_run_javascript(view_, expression.c_str(), nullptr, &GtkWindow::on_evaluated, request);
    }

    void close_window() override {
        if (!window_) return;
        if (lib_.gtk4)
            lib_.gtk_window_destroy(window_);
        else
            lib_.gtk_widget_destroy(window_);
    }

private:
    struct Script {
        const Library& lib;
        ScriptDone done;
    };

    void connect(Object* object, const char* signal, Callback callback) {
        lib_.g_signal_connect_data(object, signal, callback, this, nullptr, 0);
    }
    void disconnect(Object* object) {
        constexpr int kMatchData = 1 << 4;
        lib_.g_signal_handlers_disconnect_matched(object, kMatchData, 0, 0, nullptr, nullptr, this);
    }

    void set_background(uint32_t rgb) {
        const auto part = [rgb](int shift) { return ((rgb >> shift) & 0xFF) / 255.0; };
        // GdkRGBA changed from double to float in GTK 4
        const double wide[4] = {part(16), part(8), part(0), 1.0};
        const float narrow[4] = {static_cast<float>(wide[0]), static_cast<float>(wide[1]), static_cast<float>(wide[2]), 1.0f};
        lib_.webkit_web_view_set_background_color(view_, lib_.gtk4 ? static_cast<const void*>(narrow) : wide);
    }

    static void on_destroy(Object*, void* data) {
        auto* self = static_cast<GtkWindow*>(data);
        self->window_ = self->view_ = nullptr;
        self->mark_closed();
    }
    // No menu. Its other arguments differ between the versions
    static int on_context_menu(Object*) { return 1; }
    static void on_download(Object*, Object* download, void* data) { static_cast<GtkWindow*>(data)->lib_.webkit_download_cancel(download); }

    static int on_policy(Object*, Object* decision, int type, void* data) {
        const Library& lib = static_cast<GtkWindow*>(data)->lib_;
        bool refuse = type == kPolicyNewWindow;
        if (type == kPolicyNavigation) {
            Object* action = lib.webkit_navigation_policy_decision_get_navigation_action(decision);
            const char* url = lib.webkit_uri_request_get_uri(lib.webkit_navigation_action_get_request(action));
            refuse = url && std::string_view(url).substr(0, 5) == "file:";
        } else if (type == kPolicyResponse) {
            refuse = !lib.webkit_response_policy_decision_is_mime_type_supported(decision);
        }
        if (refuse) lib.webkit_policy_decision_ignore(decision);
        return refuse;
    }

    static void on_evaluated(Object* view, Object* result, void* data) {
        const std::unique_ptr<Script> request(static_cast<Script*>(data));
        const Library& lib = request->lib;
        Object* wrapper = nullptr;
        Object* value = nullptr;
        if (lib.webkit_web_view_evaluate_javascript) {
            value = lib.webkit_web_view_evaluate_javascript_finish(view, result, nullptr);
        } else {
            wrapper = lib.webkit_web_view_run_javascript_finish(view, result, nullptr);
            if (wrapper) value = lib.webkit_javascript_result_get_js_value(wrapper);
        }
        ScriptResult answer;
        if (value) {
            answer.kind = ScriptResult::Kind::Other;
            if (lib.jsc_value_is_string(value)) {
                char* text = lib.jsc_value_to_string(value);
                answer = {ScriptResult::Kind::Text, text ? text : ""};
                lib.g_free(text);
            }
        }
        if (wrapper)
            lib.webkit_javascript_result_unref(wrapper);  // owns the value
        else if (value)
            lib.g_object_unref(value);
        request->done(std::move(answer));
    }

    const Library& lib_;
    Object* session_ = nullptr;
    // The window owns the view. nullptr once closed
    Object* window_ = nullptr;
    Object* view_ = nullptr;
};

paths::fs::path downloaded_engine() {
    const auto release = engine_release(os::machine());
    return release ? installed_engine(*release, engine_home()) : paths::fs::path();
}

}  // namespace

bool available() { return library() || !downloaded_engine().empty(); }

void run(const Options& options, const std::function<void(Window&)>& control) {
    const Library* const lib = library();
    if (!lib) {
        const paths::fs::path program = downloaded_engine();
        if (program.empty()) throw NoEngine("WebKitGTK is not installed");
        return run_engine(program, options, control);
    }
    GtkWindow window(*lib, options);
    Worker worker(window, control);
    window.run_loop();
    worker.finish();
}

}  // namespace etvr::webview
