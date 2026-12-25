#include "ui/file_dialog.hpp"

#include <cui/cui_app.h>

#include <algorithm>
#include <system_error>
#include <utility>

#include "core/i18n.hpp"
#include "core/ui_thread.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace fs = paths::fs;

struct FileDialog::Impl {
    FileQuestion question;
    std::function<void(const fs::path&)> answer;
    std::shared_ptr<bool> asked;  // for an answer that comes after this object is gone
    std::unique_ptr<native::FileChooser> chooser;

    // The app's own dialog
    bool drawn = false, shown = false, valid = true;
    std::string path;

    void draw_own(const fs::path& file, bool usable = true) {
        drawn = shown = true;
        valid = usable;
        path = paths::to_utf8(file);
    }
    void draw_own() { draw_own(paths::home_dir() / paths::from_utf8(question.name)); }

    fs::path complete(fs::path file) const {
        if (question.save && !question.extension.empty() && !file.has_extension()) file += "." + question.extension;
        return file;
    }

    // The system's dialogs ask before they replace a file; here the name of an existing one is refused
    bool usable(const fs::path& file) const {
        std::error_code ignored;
        if (!file.is_absolute() || !file.has_filename()) return false;
        if (!question.save) return fs::is_regular_file(file, ignored);
        return fs::is_directory(file.parent_path(), ignored) && !fs::exists(file, ignored);
    }

    void finish(const fs::path& file) {
        if (const auto call = std::exchange(answer, nullptr)) call(file);
    }
};

FileDialog::FileDialog() : impl_(std::make_unique<Impl>()) {}
FileDialog::~FileDialog() = default;

bool FileDialog::open() const { return impl_->chooser || impl_->drawn; }

void FileDialog::ask(FileQuestion question, std::function<void(const fs::path& file)> answer) {
    if (open()) return;
    Impl* const impl = impl_.get();
    impl->question = std::move(question);
    impl->answer = std::move(answer);
    void* const window = cui_app_native_window(nullptr);
    if (!window) return impl->draw_own();
    impl->asked = std::make_shared<bool>(true);
    impl->chooser = native::choose_file(window, impl->question, [impl, asked = std::weak_ptr(impl->asked)](std::optional<fs::path> file) {
        ui_thread::post([impl, asked, file = std::move(file)] {
            if (asked.expired()) return;
            impl->chooser.reset();
            if (!file) return impl->draw_own();
            if (file->empty()) return;
            const fs::path full = impl->complete(*file);
            std::error_code ignored;
            // The system asked about the name without the extension only
            if (full != *file && fs::exists(full, ignored)) return impl->draw_own(full, false);
            impl->finish(full);
        });
    });
}

void FileDialog::frame(cui_ctx* ctx) {
    Impl& own = *impl_;
    if (!own.drawn) return;
    const cui_dialog_opts opts{.width = std::min(560.0f, cui_viewport_size(ctx).x - 40), .no_close_button = true, .persistent = true};
    const bool was_shown = own.shown;
    if (!cui_dialog_begin(ctx, (own.question.title + "###file").c_str(), &own.shown, &opts)) {
        own.drawn = false;  // it has faded out
        return;
    }
    const ui::Edit edit = ui::entry(ctx, "path", own.path, {.valid = own.valid, .focus = true, .max_length = 4096});
    if (edit.changed) own.valid = true;
    cui_dialog_footer_begin(ctx);
    const bool cancelled = ui::button(ctx, tr("dialog.cancel"), {.id = "cancel"});
    const bool accepted = ui::button(ctx, tr("dialog.ok"), {.look = ui::Look::Accent, .id = "ok"});
    cui_dialog_footer_end(ctx);
    cui_dialog_end(ctx);
    if (!was_shown) return;
    if (cancelled || cui_key_pressed(ctx, CUI_KEY_ESCAPE)) {
        own.shown = false;
    } else if (accepted || edit.submitted) {
        const fs::path file = own.complete(paths::from_utf8(own.path));
        own.valid = own.usable(file);
        if (!own.valid) return;
        own.shown = false;
        own.finish(file);
    }
}

}  // namespace etvr
