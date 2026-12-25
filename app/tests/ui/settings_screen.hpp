// One settings page on a screen of its own, with a configuration in a temporary folder
#pragma once
#include <functional>
#include <string>
#include <vector>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/ui_thread.hpp"
#include "ui/dialogs.hpp"
#include "ui/page.hpp"
#include "ui/shot.hpp"

namespace etvr::test {

struct SettingsFolder {
    paths::fs::path path;
    SettingsFolder() {
        static int count = 0;
        path = paths::fs::temp_directory_path() / ("etvr-settings-" + std::to_string(now_s()) + "-" + std::to_string(count++));
        paths::fs::create_directories(path);
    }
    ~SettingsFolder() {
        std::error_code ignored;
        paths::fs::remove_all(path, ignored);
    }
};

struct Pages final : Navigator {
    std::string page;
    bool closed = false;
    void show(std::string_view id) override { page = id; }
    void back() override {}
    const std::string& current() const override { return page; }
    void quit() override { closed = true; }
};

struct SettingsScreen {
    SettingsFolder folder;
    ConfigStore config{folder.path};
    Pages pages;
    std::vector<std::vector<std::string>> restarts;
    std::function<void(const std::vector<std::string>&)> restart = [this](const std::vector<std::string>& args) { restarts.push_back(args); };
    AppContext app{config, pages};
    Shot shot;
    Shot::Build build;  // what the screen shows

    explicit SettingsScreen(const ShotOptions& options = {}) : shot(options) {
        dialogs::clear();
        ui_thread::drain();
    }
    ~SettingsScreen() { dialogs::clear(); }
    void show(Page& page) {
        build = [&page](cui_ctx* ctx) {
            {
                const auto window = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL});
                {
                    const auto content = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL, .clip = true});
                    page.frame(ctx);
                }
                const auto bottom = ui::row(ctx, {.width = CUI_FILL, .pad = 10, .gap = 8});
                page.bottom_row(ctx);
            }
            dialogs::frame(ctx);
        };
        page.on_show();
        frames(3);
    }
    void frames(int count = 1) {
        for (int i = 0; i < count; i++) {
            ui_thread::drain();
            shot.frames(build);
        }
    }
    // Until done, with the work of other threads; false after two seconds
    bool wait(const std::function<bool()>& done) {
        for (const double end = now_s() + 2; now_s() < end; sleep_s(0.005)) {
            frames();
            if (done()) return true;
        }
        return false;
    }
    void click(cui_id control) {
        shot.click(cui_get_rect(shot.ctx(), control), build);
        frames(2);
    }
    // Buttons, entries and selects, by id. Nothing is there when it has no size
    cui_id control(const std::string& id) { return cui_make_id(shot.ctx(), id.c_str()); }
    cui_id button(const std::string& id) { return control("###" + id); }
    cui_id checkbox(const std::string& id) { return button(id) ^ 0xC0EC0001u; }  // as cui_checkbox_ex makes it
    // "yes" or "no" of the dialog that is up, 0 without one. Its ids are as dialogs::frame and cui_dialog_begin make them
    cui_id dialog_button(const std::string& id) {
        cui_ctx* ctx = shot.ctx();
        for (int i = 1; i < 2000; i++) {
            const cui_id dialog = control("###dialog" + std::to_string(i)) ^ 0xD1A106u;
            const auto scope = ui::id_scope(ctx, static_cast<int>(dialog));
            if (const cui_id found = button(id); shown(found)) return found;
        }
        return 0;
    }
    bool shown(cui_id id) {
        const cui_rect r = cui_get_rect(shot.ctx(), id);
        return r.w > 0 && r.h > 0;
    }
    // Replaces the text of an entry
    void type(const std::string& id, const std::string& text) {
        click(control(id));
        for (int i = 0; i < 40; i++) {
            cui_input_key(shot.ctx(), CUI_KEY_DELETE, true, 0);
            cui_input_key(shot.ctx(), CUI_KEY_BACKSPACE, true, 0);
            shot.frames(build);
        }
        if (!text.empty()) shot.type(text.c_str());
        frames(2);
    }
    const Settings& settings() { return (seen_ = config.get())->settings; }

private:
    ConfigPtr seen_;
};

}  // namespace etvr::test
