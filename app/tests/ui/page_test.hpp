// For tests that press what is on a page
#pragma once
#include <cui/cui.h>

#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>
#include <variant>

#include "ui/page.hpp"

namespace etvr::test {

// A configuration in a folder of its own, gone at the end
class TempConfig {
public:
    explicit TempConfig(const std::string& name) : path_(std::filesystem::temp_directory_path() / ("etvr-ui-" + name)), config(emptied(path_)) {}
    ~TempConfig() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

private:
    static const std::filesystem::path& emptied(const std::filesystem::path& path) {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
        return path;
    }
    std::filesystem::path path_;

public:
    ConfigStore config;
    // What a new start of the app would read
    Settings saved() const {
        ConfigStore again(path_);
        again.load();
        return again.get()->settings;
    }
};

// Remembers where a page wanted to go
struct FakeNavigator final : Navigator {
    std::string page;
    bool ended = false;
    void show(std::string_view next) override { page = next; }
    void back() override { page = "back"; }
    const std::string& current() const override { return page; }
    void quit() override { ended = true; }
};

// Where a widget was drawn: the id scopes around it, then its own id
using ScopeId = std::variant<const char*, int>;
inline cui_rect widget_rect(cui_ctx* ctx, std::initializer_list<ScopeId> scopes, const char* id, cui_id salt = 0) {
    for (const ScopeId& scope : scopes) {
        if (const auto* text = std::get_if<const char*>(&scope))
            cui_push_id(ctx, *text);
        else
            cui_push_id_int(ctx, std::get<int>(scope));
    }
    const cui_rect rect = cui_get_rect(ctx, cui_make_id(ctx, id) ^ salt);
    for (size_t i = 0; i < scopes.size(); i++) cui_pop_id(ctx);
    return rect;
}
inline constexpr cui_id kCheckboxId = 0xC0EC0001u;  // CUI mixes it into the id of a checkbox

}  // namespace etvr::test
