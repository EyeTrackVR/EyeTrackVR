// UI text from lang/*.toml (localization.py). English is the fallback for missing keys
#pragma once
#include <fmt/format.h>

#include <string>
#include <string_view>
#include <vector>

namespace etvr::i18n {

struct Language {
    std::string code, name, native_name;
};

// Loads English and the chosen language. Safe to call again; not while other threads translate
void init(std::string_view language_code);
const std::string& active_language();
std::vector<Language> available_languages();

// The text for a dotted key ("tracking.scan_btn"); the key itself when missing. The reference stays valid until init()
const std::string& text(std::string_view key);
const std::string& text_english(std::string_view key);

struct Arg {
    std::string_view name;
    std::string value;
};
// {name} placeholders replaced
std::string substitute(std::string_view text, std::initializer_list<Arg> args);

}  // namespace etvr::i18n

namespace etvr {

inline const std::string& tr(std::string_view key) { return i18n::text(key); }
// tr("status.x", {{"name", device.name}, {"count", std::to_string(n)}})
inline std::string tr(std::string_view key, std::initializer_list<i18n::Arg> args) { return i18n::substitute(i18n::text(key), args); }
inline std::string tr_english(std::string_view key, std::initializer_list<i18n::Arg> args = {}) {
    return i18n::substitute(i18n::text_english(key), args);
}

}  // namespace etvr
