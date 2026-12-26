// What the settings pages share: edits that save themselves, the Advanced page behind its notice, and Clear settings
// (settings/base_settings.py, settings/modules/base_module.py, settings/modules/common_field_validators.py)
#pragma once
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/config.hpp"
#include "ui/page.hpp"
#include "ui/widgets.hpp"

namespace etvr::settings {

// ---- What a field accepts

// Turns typed text into the value to store. Throws std::invalid_argument with the reason
using Parse = std::function<Json(const std::string& typed)>;
Json parse_port(const std::string& typed);  // 1 to 65535
Json parse_int(const std::string& typed);
Json parse_float(const std::string& typed);  // finite, as Python's float() reads it
Json parse_ipv4(const std::string& typed);
Json parse_text(const std::string& typed);  // anything

// ---- Edits

struct EntryBinding {
    std::function<void(Settings&, const Json& value)> live;  // see SettingsForm::set_live
    const char* format = nullptr;                            // printf, for a number
};

// The user's edits to Settings fields, by field name. They are saved together once nothing changed for a moment.
// A field changed elsewhere meanwhile (an OSC command, another panel) wins over its edit. UI thread only
class SettingsForm {
public:
    using OnSaved = std::function<void(const Json& changes)>;

    // on_saved runs after each save with what it changed
    explicit SettingsForm(ConfigStore& config, OnSaved on_saved = {}, double save_delay_s = 0.45);
    ~SettingsForm();  // flush()
    SettingsForm(const SettingsForm&) = delete;

    // What the page shows: the edit that is not saved yet, else the setting. Throws for an unknown name
    const Json& value(const std::string& key);
    template <class T>
    T get(const std::string& key) {
        return value(key).get<T>();
    }
    void set(const std::string& key, Json value);
    // For what must act while it is dragged: apply writes the value into the configuration now, saving waits as with set()
    void set_live(const std::string& key, Json value, const std::function<void(Settings&)>& apply);
    // Saves now: call it from on_hide(), and before something that needs the new values
    void flush();
    // Forgets an edit, and text that was not accepted
    void revert(const std::string& key) { fields_.erase(key); }
    bool has_edits() const;

    // Controls bound to a setting. They return true, or an Edit, when the user changed it
    bool checkbox(cui_ctx* ctx, const char* key, ui::Text label, const ui::CheckOpts& opts = {});
    // Text that parse does not accept stays in the field, with a red border, and is not saved
    ui::Edit entry(cui_ctx* ctx, const char* key, const Parse& parse, ui::EntryOpts opts = {}, const EntryBinding& binding = {});

private:
    struct Field {
        std::optional<Json> value;        // not saved yet
        std::optional<std::string> text;  // as typed, while it is edited or not accepted
        std::string rejected;             // why text is not accepted
        Json base;  // the setting when the edit began
    };
    void sync();
    Field& field(const std::string& key);
    void schedule();

    ConfigStore& config_;
    OnSaved on_saved_;
    double save_delay_s_;
    ConfigPtr shown_;
    Json saved_;  // of shown_
    std::map<std::string, Field> fields_;
    double due_ = 0;
    std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

// ---- Widgets

// The width of the widest one, so that labels line up
float widest(cui_ctx* ctx, std::initializer_list<ui::Text> labels);
// The scrolling area of a settings page. Its edges line up with the shell's rows
ui::Scope page(cui_ctx* ctx, const char* id);
ui::Scope section(cui_ctx* ctx, ui::Text title);
// The content of a section, not so wide that a label gets far from its control
inline constexpr float kBodyWidth = 960;
ui::Scope body(cui_ctx* ctx, float gap = 12);
// Two equal columns, one where they would get narrower than min_width
ui::Scope columns(cui_ctx* ctx, float min_width = 290);
// Two columns of checkboxes with these labels, one where a label would not fit
ui::Scope check_columns(cui_ctx* ctx, std::initializer_list<ui::Text> labels);

struct StepperOpts {
    float step = 1;
    float bump = 0;  // what - and + add; 0: one step
    const char* format = "%.0f";
    ui::Text zero;  // shown for 0 instead of the number
    bool enabled = true;
    float label_width = 0;  // 0: as wide as the text
    float value_width = 38;  // at least, so that steppers under each other line up
    ui::Text tooltip;
};
// A label, a slider, and - value + to move it in steps. A value between two steps or out of range stays until the user moves it
bool stepper(cui_ctx* ctx, const char* id, ui::Text label, float& value, float min, float max, const StepperOpts& opts = {});
// The same for a setting: a whole number with a step of 1 or more
bool stepper(cui_ctx* ctx, SettingsForm& form, const char* key, ui::Text label, float min, float max, const StepperOpts& opts = {});

// ---- Pages

// Starts a fresh copy of the app with these extra arguments and closes this one
using Restart = std::function<void(const std::vector<std::string>& extra_args)>;
Restart restart_with(Navigator& navigator);

// Saves a setting that applies at startup, tells the user and restarts. title, note: for tr()
void change_and_restart(AppContext app, const char* key, const Json& value, const char* title, const char* note, Restart restart);
// Asks, then deletes the settings files and restarts on the defaults
void clear_settings(AppContext app, Restart restart);
// The settings pages' buttons in the bottom row: Advanced settings, which shows that page, and Clear settings.
// Without an advanced page the first one is left out
void bottom_buttons(cui_ctx* ctx, AppContext app, const char* advanced_page, const Restart& restart);

// The page behind a settings page. The first time it shows a notice, which is asked once for all of them
class AdvancedPage : public Page {
public:
    // owner: the id of the page its Back button leads to. title_key: for tr(), as the wizard can change the language
    AdvancedPage(AppContext app, std::string owner, std::string title_key, Restart restart = {});

    const std::string& title() const override;
    PageStyle style() const override { return {.navigation = false}; }
    void on_hide() override { form_.flush(); }
    void frame(cui_ctx* ctx) final;
    void bottom_row(cui_ctx* ctx) override;

protected:
    virtual void content(cui_ctx* ctx) = 0;  // the page's sections
    virtual void footer(cui_ctx*) {}         // beside Open Logs
    // False while the notice is shown instead of the content
    bool acknowledged() const { return app_.config.get()->settings.gui_advanced_acknowledged; }

    AppContext app_;
    SettingsForm form_;
    Restart restart_;

private:
    void notice(cui_ctx* ctx);

    std::string owner_, title_key_;
};

}  // namespace etvr::settings
