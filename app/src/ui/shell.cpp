#include "ui/shell.hpp"

#include <cui/cui_app.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>
#include <memory>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <optional>

#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "ui/dialogs.hpp"
#include "ui/native.hpp"
#include "ui/widgets.hpp"

#ifdef __APPLE__
extern "C" void* objc_autoreleasePoolPush();
extern "C" void objc_autoreleasePoolPop(void* pool);
#endif

namespace etvr {

namespace {

const log::Logger logger("ui");

constexpr int kMinWidth = 720, kMinHeight = 540;
constexpr float kUnfocusedHz = 10;
constexpr double kMinimizeS = 2;  // how long a window manager may take to minimize the window
constexpr float kPausedSize = 12;
constexpr float kSide = 24;  // the navigation's and bottom row's distance from the window's edge

std::optional<cui_window_placement> read_placement(const paths::fs::path& file) {
    if (file.empty() || !paths::fs::exists(file)) return std::nullopt;
    try {
        const Json saved = Json::parse(paths::read_file(file));
        cui_window_placement place{.x = saved.at("x"), .y = saved.at("y"), .width = saved.at("width"), .height = saved.at("height"),
                                   .state = saved.at("maximized") ? CUI_WINDOW_MAXIMIZED : CUI_WINDOW_NORMAL, .has_position = true};
        if (place.width >= kMinWidth && place.height >= kMinHeight) return place;
    } catch (const std::exception& e) {
        logger.warning("Could not read the window's place: {}", e.what());
    }
    return std::nullopt;
}

// In the space that a row's buttons leave: without its dashes when that is narrow. False when it does not fit at all
bool paused_label(cui_ctx* ctx, const char* id, cui_justify justify) {
    const auto row = ui::row(ctx, {.id = id, .width = CUI_FILL, .justify = justify});
    const float space = cui_get_rect(ctx, cui_make_id(ctx, id)).w;  // of the frame before
    std::string text = tr("tracking.interface_paused");
    const auto fits = [&] { return cui_measure_text(ctx, CUI_FONT_BODY, kPausedSize, text.c_str(), -1).width <= space; };
    if (!fits()) {
        const size_t begin = text.find_first_not_of("- "), end = text.find_last_not_of("- ");
        text = begin == std::string::npos ? "" : text.substr(begin, end - begin + 1);
        if (!fits()) return false;
    }
    ui::muted(ctx, text, {.size = kPausedSize, .nowrap = true});
    return true;
}

}  // namespace

Shell::Shell(ConfigStore& config, ShellOptions options)
    : config_(config), options_(std::move(options)), hidden_(options_.hidden) {}

Shell::~Shell() { close_pages(); }

void Shell::close_pages() {
    if (Page* page = find(current_)) guarded("a page's on_hide", [&] { page->on_hide(); });
    current_.clear();
    wanted_.clear();
    previous_.clear();
    pages_.clear();
    overlays_.clear();
    help_buttons_ = {};
    dialogs::clear();
}

void Shell::add_page(std::string id, std::unique_ptr<Page> page) {
    if (wanted_.empty()) wanted_ = id;
    pages_.push_back({std::move(id), std::move(page)});
}

Page* Shell::find(std::string_view id) const {
    const auto entry = std::find_if(pages_.begin(), pages_.end(), [&](const Entry& e) { return e.id == id; });
    return entry == pages_.end() ? nullptr : entry->page.get();
}

void Shell::show(std::string_view page) {
    if (!find(page)) {
        logger.error("There is no page {}", page);
        return;
    }
    wanted_ = page;
}

void Shell::back() {
    if (find(previous_)) wanted_ = previous_;
}

void Shell::quit() { cui_app_quit(nullptr); }

// A page's error must not end the program: tracking goes on, and the page may work again with the next frame
void Shell::guarded(const char* what, const std::function<void()>& build) {
    try {
        build();
    } catch (const std::exception& e) {
        const std::string error = std::string(what) + ": " + e.what();
        if (error != last_error_) logger.error("Error in {}", error);
        last_error_ = error;
    }
}

void Shell::change_page() {
    if (wanted_ == current_) return;
    if (Page* old = find(current_)) guarded("a page's on_hide", [&] { old->on_hide(); });
    previous_ = std::exchange(current_, wanted_);
    if (Page* page = find(current_)) guarded("a page's on_show", [&] { page->on_show(); });
    if (on_page_) guarded("a page change", [&] { on_page_(current_); });
}

void Shell::navigation(cui_ctx* ctx) {
    {
        const auto bar = ui::row(ctx, {.width = CUI_FILL, .pad_x = kSide, .pad_y = 11, .gap = 8, .wrap = true});
        for (const Entry& entry : pages_) {
            const PageStyle style = entry.page->style();
            if (!style.icon || !style.in_navigation) continue;
            const ui::Look look = entry.id == current_ ? ui::Look::Accent : ui::Look::Normal;
            if (ui::button(ctx, entry.page->title(), {.look = look, .icon = style.icon, .id = entry.id.c_str()})) show(entry.id);
        }
        if (!focused_ && paused_on_top_) paused_label(ctx, "paused on top", CUI_JUSTIFY_END);
    }
    ui::separator(ctx);
}

void Shell::bottom_row(cui_ctx* ctx, Page& page, const PageStyle& style) {
    const auto bar = ui::row(ctx, {.width = CUI_FILL, .min_height = 30, .pad_top = 8, .pad_right = kSide, .pad_bottom = 14,
                                   .pad_left = kSide, .gap = 8, .wrap = true, .justify = CUI_JUSTIFY_END});
    if (style.help_buttons && help_buttons_) help_buttons_(ctx);
    if (focused_) {
        ui::spacer(ctx);
        paused_on_top_ = false;
    } else if (const bool on_top = !paused_label(ctx, "paused", CUI_JUSTIFY_START); on_top != paused_on_top_) {
        paused_on_top_ = on_top;
        cui_request_redraw(ctx);
    }
    page.bottom_row(ctx);
}

void Shell::frame(cui_ctx* ctx) {
    woken_ = false;  // before drain(): work posted from here on wakes again
    set_up_window(ctx);
    focused_ = cui_window_focused(ctx);
    ui_thread::drain();
    update_window();
    if (tick_) guarded("the app's tick", tick_);
    change_page();
    if (Page* page = find(current_)) guarded("a page's tick", [&] { page->tick(); });

    const theme::Style style(config_.get()->settings);
    float refresh_hz = 0;
    {
        const ui::Frame root(ctx, style);
        if (visible()) refresh_hz = content(ctx);
    }
    const cui_color bar = theme::colors(ctx).bg;
    if (window_ && (!title_bar_ || std::memcmp(&*title_bar_, &bar, sizeof bar) != 0)) {
        native::set_title_bar(window_, bar, style.light);
        title_bar_ = bar;
    }
    if (window_ && !options_.placement_file.empty() && now_s() - placement_at_ > 1.0) save_placement();
    schedule(ctx, refresh_hz);
}

// Returns the page's refresh_hz
float Shell::content(cui_ctx* ctx) {
    float refresh_hz = 0;
    const auto window = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL});
    if (Page* page = find(current_)) {
        const PageStyle style = page->style();
        refresh_hz = style.refresh_hz;
        if (style.navigation) guarded("the navigation", [&] { navigation(ctx); });
        guarded(current_.c_str(), [&] {
            const auto content = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL, .clip = true});
            const auto scope = ui::id_scope(ctx, current_);
            page->frame(ctx);
        });
        if (style.bottom_row) guarded("the bottom row", [&] { bottom_row(ctx, *page, style); });
    }
    for (const auto& overlay : overlays_) guarded("an overlay", [&] { overlay(ctx); });
    dialogs::frame(ctx);
    return refresh_hz;
}

bool Shell::visible() const {
    if (hidden_ || now_s() < minimized_until_) return false;
    return !minimized_;
}

void Shell::hide_window() {
    hidden_ = true;
    if (window_) native::hide_window(window_);
}

void Shell::show_window() {
    if (window_) native::show_window(window_, hidden_ && std::exchange(open_maximized_, false));
    hidden_ = minimized_ = false;
    minimized_until_ = 0;
}

void Shell::show_minimized() {
    if (!hidden_) return;
    hidden_ = false;
    minimized_until_ = now_s() + kMinimizeS;
    if (window_) native::show_minimized(window_);
}

void Shell::update_window() {
    minimized_ = window_ && cui_app_window_state(nullptr) == CUI_WINDOW_MINIMIZED;  // asks the system, which takes a while
    if (minimized_ && !hidden_) {
        minimized_until_ = 0;
        if (minimize_to_tray_) hide_window();
    }
    if (on_first_visible_ && visible()) guarded("the first show", std::exchange(on_first_visible_, {}));
}

// CUI draws again after input. The rest is asked for here: live pictures, and work with a time
void Shell::schedule(cui_ctx* ctx, float refresh_hz) {
    if (wanted_ != current_) cui_request_redraw(ctx);
    if (window_) cui_request_wakeup(ctx, static_cast<float>(1 / kTickHz));
    const double now = now_s();
    if (!focused_) refresh_hz = std::min(refresh_hz, kUnfocusedHz);
    if (refresh_hz > 0) {
        // From the last one's time, not its end, so the rate does not depend on how long drawing takes
        next_refresh_ += 1.0 / refresh_hz;
        if (next_refresh_ < now || next_refresh_ > now + 1.0 / refresh_hz) next_refresh_ = now + 1.0 / refresh_hz;
        cui_request_wakeup(ctx, static_cast<float>(next_refresh_ - now));
    }
    if (const double due = ui_thread::next_due(); due >= 0) cui_request_wakeup(ctx, static_cast<float>(due));
    if (window_ && !can_wake_) cui_request_wakeup(ctx, 1.0f / kUnfocusedHz);
}

void Shell::set_up_window(cui_ctx* ctx) {
    if (window_) return;
    window_ = cui_app_native_window(nullptr);
    if (!window_) return;  // drawn without a window
    logger.info("The window is drawn on the {}", cui_app_is_software(nullptr) ? "CPU" : "GPU");
    const std::string_view backend = cui_app_backend(nullptr);
    can_wake_ = backend == "win32" || backend == "cocoa" || backend == "x11";
    if (can_wake_) {
        native::set_wake_window(window_);
        if (native::wants_window_icon()) guarded("the window's icon", [&] {
#ifdef __APPLE__
            const cv::Mat icon = icons::logo_tile(paths::resource("assets/images/logo.png"), 512);
#else
            const std::string file = paths::read_file(paths::resource("assets/images/logo.png"));
            cv::Mat icon = cv::imdecode(std::vector<char>(file.begin(), file.end()), cv::IMREAD_UNCHANGED);
            cv::cvtColor(icon, icon, icon.channels() == 4 ? cv::COLOR_BGRA2RGBA : cv::COLOR_BGR2RGBA);
            cv::resize(icon, icon, {128, 128}, 0, 0, cv::INTER_AREA);
#endif
            native::set_window_icon(window_, icon);
        });
    }
    cui_set_reduced_motion(ctx, !native::animations_enabled());
}

void Shell::save_placement() {
    placement_at_ = now_s();
    if (!visible()) return;  // a hidden window forgets that it was maximized
    cui_window_placement place{};
    if (!cui_app_placement(nullptr, &place) || !place.has_position) return;
    const Json now{{"x", place.x}, {"y", place.y}, {"width", place.width}, {"height", place.height},
                   {"maximized", place.state == CUI_WINDOW_MAXIMIZED}};
    std::string text = now.dump();
    if (text == placement_) return;
    placement_ = std::move(text);
    guarded("saving the window's place", [&] { paths::atomic_write(options_.placement_file, placement_); });
}

bool Shell::run() {
    const Settings settings = config_.get()->settings;
    const auto placement = read_placement(options_.placement_file);
    open_maximized_ = hidden_ && placement && placement->state == CUI_WINDOW_MAXIMIZED;
    const cui_app_desc desc{.title = options_.title.c_str(),
                            .width = options_.width,
                            .height = options_.height,
                            .min_width = kMinWidth,
                            .min_height = kMinHeight,
                            .hidden = hidden_,
                            // Auto draws in software too when the GPU cannot
                            .renderer = settings.gui_gpu_drawing ? CUI_RENDERER_AUTO : CUI_RENDERER_SOFTWARE,
                            .theme = theme::Style(settings).light ? CUI_THEME_LIGHT : CUI_THEME_DARK,
                            .accent = theme::kAccent,
                            .app_id = "eyetrackvr",
                            .placement = placement ? &*placement : nullptr};
    ui_thread::set_wake([this] {
        if (!woken_.exchange(true)) native::wake();
    });
    const auto draw = [](cui_ctx* ctx, void* self) {
#ifdef __APPLE__
        // CUI has none around the frame, and what AppKit leaves behind at every look at the window would pile up
        const std::unique_ptr<void, decltype(&objc_autoreleasePoolPop)> pool(objc_autoreleasePoolPush(), objc_autoreleasePoolPop);
#endif
        static_cast<Shell*>(self)->frame(ctx);
    };
    const int result = cui_app_run(&desc, draw, this);
    ui_thread::set_wake({});
    native::set_wake_window(nullptr);
    window_ = nullptr;
    return result == 0;
}

}  // namespace etvr
