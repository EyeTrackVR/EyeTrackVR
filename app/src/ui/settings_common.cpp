#include "ui/settings_common.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <locale>
#include <regex>
#include <sstream>
#include <stdexcept>

#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "platform/relaunch.hpp"
#include "ui/dialogs.hpp"

namespace etvr::settings {

namespace {

const log::Logger logger("settings");

std::string trimmed(const std::string& text) {
    constexpr const char* kSpace = " \t\r\n\f\v";
    const size_t first = text.find_first_not_of(kSpace);
    return first == std::string::npos ? "" : text.substr(first, text.find_last_not_of(kSpace) - first + 1);
}

std::string shown_text(const Json& value, const char* format) {
    if (value.is_string()) return value.get<std::string>();
    if (!format) return value.dump();
    char number[48];
    std::snprintf(number, sizeof number, format, value.get<double>());
    return number;
}

}  // namespace

// ---- What a field accepts

Json parse_int(const std::string& typed) {
    static const std::regex whole(R"([+-]?\d{1,9}(\.0*)?)");
    const std::string text = trimmed(typed);
    if (!std::regex_match(text, whole)) throw std::invalid_argument("Please provide a whole number");
    return std::stoi(text);
}

Json parse_port(const std::string& typed) {
    const Json port = parse_int(typed);
    if (port < 1 || port > 65535) throw std::invalid_argument("A port is a number from 1 to 65535");
    return port;
}

Json parse_float(const std::string& typed) {
    static const std::regex number(R"([+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?)");
    const std::string text = trimmed(typed);
    double value = 0;
    if (std::regex_match(text, number)) {
        std::istringstream in(text);
        in.imbue(std::locale::classic());
        if (in >> value && std::isfinite(value)) return value;
    }
    throw std::invalid_argument("Please provide a proper number");
}

Json parse_ipv4(const std::string& typed) {
    static const std::regex address(R"(((25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)(\.(?!$)|$)){4})");
    if (!std::regex_match(typed, address)) throw std::invalid_argument("Please provide a valid IP Address");
    return typed;
}

Json parse_text(const std::string& typed) { return typed; }

// ---- Edits

SettingsForm::SettingsForm(ConfigStore& config, OnSaved on_saved, double save_delay_s)
    : config_(config), on_saved_(std::move(on_saved)), save_delay_s_(save_delay_s) {}

SettingsForm::~SettingsForm() { flush(); }

// Follows the configuration, and drops the edits of what changed there
void SettingsForm::sync() {
    ConfigPtr now = config_.get();
    if (now == shown_) return;
    shown_ = std::move(now);
    saved_ = settings_to_json(shown_->settings);
    std::erase_if(fields_, [&](const auto& entry) { return saved_.at(entry.first) != entry.second.base; });
}

SettingsForm::Field& SettingsForm::field(const std::string& key) {
    const auto [it, added] = fields_.try_emplace(key);
    if (added) it->second.base = saved_.at(key);
    return it->second;
}

const Json& SettingsForm::value(const std::string& key) {
    sync();
    const auto it = fields_.find(key);
    return it != fields_.end() && it->second.value ? *it->second.value : saved_.at(key);
}

void SettingsForm::set(const std::string& key, Json value) {
    sync();
    if (const auto it = fields_.find(key); it != fields_.end()) {  // it replaces what was typed
        it->second.text.reset();
        it->second.rejected.clear();
    }
    if (this->value(key) == value) return;
    Field& f = field(key);
    if (value == f.base)
        f.value.reset();
    else
        f.value = std::move(value);
    schedule();
}

void SettingsForm::set_live(const std::string& key, Json value, const std::function<void(Settings&)>& apply) {
    if (this->value(key) == value) return;
    config_.edit([&](Config& config) { apply(config.settings); });
    fields_.erase(key);
    sync();
    field(key).value = std::move(value);  // kept although the configuration has it now: it is not saved yet
    schedule();
}

void SettingsForm::schedule() {
    due_ = now_s() + save_delay_s_;
    ui_thread::post_after(save_delay_s_, [this, alive = std::weak_ptr<int>(alive_)] {
        // A later edit has moved the time and has its own call
        if (!alive.expired() && has_edits() && now_s() >= due_ - 0.001) flush();
    });
}

bool SettingsForm::has_edits() const {
    return std::any_of(fields_.begin(), fields_.end(), [](const auto& entry) { return entry.second.value.has_value(); });
}

void SettingsForm::flush() {
    sync();
    Json changes = Json::object();
    for (auto& [key, f] : fields_) {
        if (!f.value) continue;
        f.base = *f.value;  // so that sync() takes the save for ours
        changes[key] = std::move(*f.value);
        f.value.reset();
    }
    if (changes.empty()) return;
    try {
        config_.update(changes, true);
    } catch (const std::exception& e) {
        logger.error("Could not save the settings: {}", e.what());
    }
    sync();
    std::erase_if(fields_, [](const auto& entry) { return !entry.second.text; });
    if (on_saved_) on_saved_(changes);
}

bool SettingsForm::checkbox(cui_ctx* ctx, const char* key, ui::Text label, const ui::CheckOpts& opts) {
    bool on = get<bool>(key);
    ui::CheckOpts o = opts;
    if (!o.id) o.id = key;
    if (!ui::checkbox(ctx, label, on, o)) return false;
    set(key, on);
    return true;
}

ui::Edit SettingsForm::entry(cui_ctx* ctx, const char* key, const Parse& parse, ui::EntryOpts opts, const EntryBinding& binding) {
    sync();
    const auto known = fields_.find(key);
    std::string text = known != fields_.end() && known->second.text ? *known->second.text : shown_text(value(key), binding.format);
    opts.valid = known == fields_.end() || known->second.rejected.empty();
    const ui::Edit edit = ui::entry(ctx, key, text, opts);
    if (edit.changed) {
        try {
            const Json value = parse(text);
            if (binding.live)
                set_live(key, value, [&](Settings& settings) { binding.live(settings, value); });
            else
                set(key, value);
            field(key).rejected.clear();
        } catch (const std::invalid_argument& e) {
            Field& f = field(key);
            f.value.reset();
            f.rejected = e.what();
        }
        field(key).text = text;
    }
    if (const auto it = fields_.find(key); edit.done() && it != fields_.end()) {
        if (it->second.rejected.empty())
            it->second.text.reset();  // shows the value as it is stored
        else
            logger.warning("Setting not saved: {}: {}", key, it->second.rejected);
    }
    return edit;
}

// ---- Widgets

float widest(cui_ctx* ctx, std::initializer_list<ui::Text> labels) {
    float width = 0;
    for (const ui::Text& label : labels)
        width = std::max(width, cui_measure_text(ctx, CUI_FONT_BODY, cui_theme_get(ctx)->text_body, label.c_str(), -1).width);
    return std::ceil(width) + 1;
}

ui::Scope page(cui_ctx* ctx, const char* id) { return ui::page(ctx, id, {.side = 10, .gap = 16}); }

ui::Scope section(cui_ctx* ctx, ui::Text title) { return ui::section(ctx, title, {.gap = 14, .pad_x = 18, .pad_y = 16}); }

ui::Scope body(cui_ctx* ctx, float gap) { return ui::column(ctx, {.width = CUI_FILL, .max_width = kBodyWidth, .gap = gap}); }

ui::Scope columns(cui_ctx* ctx, float min_width) {
    return ui::grid(ctx, {.width = CUI_FILL, .gap = 8, .columns = 2, .min_column_width = min_width});
}

ui::Scope check_columns(cui_ctx* ctx, std::initializer_list<ui::Text> labels) {
    constexpr float kBox = 28;  // the box and its distance from the label
    return columns(ctx, widest(ctx, labels) + kBox);
}

bool stepper(cui_ctx* ctx, const char* id, ui::Text label, float& value, float min, float max, const StepperOpts& opts) {
    const auto scope = ui::id_scope(ctx, id);
    const auto on = ui::enabled(ctx, opts.enabled);
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 10});
    if (!label.empty()) ui::text(ctx, label, {.width = opts.label_width > 0 ? CUI_PX(opts.label_width) : cui_size{}, .tooltip = opts.tooltip});
    // Snapped as the slider does it, so that only the user's change counts as one
    float shown = std::clamp(min + std::round((value - min) / opts.step) * opts.step, min, max);
    const float before = shown;
    ui::slider(ctx, "slider", shown, min, max, {.step = opts.step, .format = nullptr, .tooltip = opts.tooltip});
    bool changed = shown != before;
    if (changed) value = shown;
    float steps = 0;
    if (ui::icon_button(ctx, "less", CUI_ICON_MINUS, {.small = true})) steps = -1;
    char number[48];
    const auto measured = [&](const char* text) {
        return cui_measure_text(ctx, CUI_FONT_BODY, cui_theme_get(ctx)->text_body, text, -1).width;
    };
    float width = std::max(opts.value_width, measured(opts.zero.c_str()));
    for (const float v : {min, max, value}) {
        std::snprintf(number, sizeof number, opts.format, static_cast<double>(v));
        width = std::max(width, measured(number));
    }
    ui::text(ctx, value == 0 && !opts.zero.empty() ? opts.zero : ui::Text(number),
             {.align = CUI_TEXT_CENTER, .nowrap = true, .tabular = true, .width = CUI_PX(std::ceil(width) + 6)});
    if (ui::icon_button(ctx, "more", CUI_ICON_PLUS, {.small = true})) steps = 1;
    if (steps != 0) {
        const float moved = value + steps * (opts.bump > 0 ? opts.bump : opts.step);
        value = std::clamp(std::round(moved / opts.step) * opts.step, min, max);
        changed = true;
    }
    return changed;
}

bool stepper(cui_ctx* ctx, SettingsForm& form, const char* key, ui::Text label, float min, float max, const StepperOpts& opts) {
    float value = form.get<float>(key);
    if (!stepper(ctx, key, label, value, min, max, opts)) return false;
    if (opts.step >= 1)
        form.set(key, static_cast<int>(std::lround(value)));
    else
        form.set(key, std::round(static_cast<double>(value) * 1e4) / 1e4);
    return true;
}

// ---- Pages

Restart restart_with(Navigator& navigator) {
    return [&navigator](const std::vector<std::string>& extra_args) {
        if (relaunch::spawn(extra_args)) logger.info("Restarting EyeTrackVR");
        navigator.quit();
    };
}

void change_and_restart(AppContext app, const char* key, const Json& value, const char* title, const char* note, Restart restart) {
    app.config.update({{key, value}}, true);
    dialogs::show_info(tr(title), tr(note), [restart = std::move(restart)] { restart({}); });
}

void clear_settings(AppContext app, Restart restart) {
    // The message's first line is the question, the rest what it does
    const std::string& message = tr("settings_base.delete_config_message");
    const size_t line = message.find('\n');
    dialogs::ask_confirm(message.substr(0, line), line == std::string::npos ? "" : message.substr(line + 1),
                         tr("settings_base.delete_config_title"), [app, restart = std::move(restart)](bool confirmed) {
                             if (!confirmed) return;
                             app.config.disable_saving();  // nothing may bring the files back
                             std::string removed;
                             for (const auto& file : {app.config.file(), app.config.backup_file()}) {
                                 std::error_code error;
                                 if (paths::fs::remove(file, error))
                                     removed += (removed.empty() ? "" : ", ") + paths::to_utf8(file.filename());
                                 else if (error)
                                     logger.error("Could not delete {}: {}", paths::to_utf8(file), error.message());
                             }
                             logger.info("Deleted config file(s): {}", removed.empty() ? "none found" : removed);
                             restart({relaunch::kClearedArg});
                         });
}

void bottom_buttons(cui_ctx* ctx, AppContext app, const char* advanced_page, const Restart& restart) {
    const auto together = ui::row(ctx, {.gap = 8});  // both go to a new line where the row is too narrow
    if (advanced_page && ui::button(ctx, tr("settings_base.show_advanced"), {.id = "advanced"})) app.navigator.show(advanced_page);
    if (ui::button(ctx, tr("tracking.delete_config_btn"), {.id = "clear"})) clear_settings(app, restart);
}

AdvancedPage::AdvancedPage(AppContext app, std::string owner, std::string title_key, Restart restart)
    : app_(app),
      form_(app.config),
      restart_(restart ? std::move(restart) : restart_with(app.navigator)),
      owner_(std::move(owner)),
      title_key_(std::move(title_key)) {}

const std::string& AdvancedPage::title() const { return tr(title_key_); }

void AdvancedPage::frame(cui_ctx* ctx) {
    if (!acknowledged()) return notice(ctx);
    const auto page = settings::page(ctx, "advanced");
    {
        const auto header = ui::row(ctx, {.width = CUI_FILL, .gap = 12});
        if (ui::button(ctx, tr("wizard.back_btn"), {.look = ui::Look::Accent, .icon = CUI_ICON_CHEVRON_LEFT, .id = "back"}))
            app_.navigator.show(owner_);
        ui::text(ctx, title(), {.size = 16, .bold = true, .width = CUI_FILL});
    }
    content(ctx);
    const auto diagnostics = ui::row(ctx, {.width = CUI_FILL, .gap = 16, .wrap = true});
    if (ui::button(ctx, tr("settings_base.open_logs"), {.id = "logs"})) log::open_logs();
    footer(ctx);
}

void AdvancedPage::notice(cui_ctx* ctx) {
    const auto page = ui::page(ctx, "notice", {.max_width = 560});
    ui::gap(ctx, 34);
    ui::heading(ctx, tr("settings_base.advanced_notice_title"));
    ui::text(ctx, tr("settings_base.advanced_notice_body"), {.width = CUI_FILL});
    ui::gap(ctx, 6);
    const auto buttons = ui::row(ctx, {.width = CUI_FILL, .gap = 8, .wrap = true});
    if (ui::button(ctx, tr("settings_base.advanced_notice_back"), {.look = ui::Look::Accent, .id = "back"})) app_.navigator.show(owner_);
    if (ui::button(ctx, tr("settings_base.advanced_notice_ack"), {.id = "accept"}))
        app_.config.update({{"gui_advanced_acknowledged", true}}, true);
}

void AdvancedPage::bottom_row(cui_ctx* ctx) { bottom_buttons(ctx, app_, nullptr, restart_); }

}  // namespace etvr::settings
