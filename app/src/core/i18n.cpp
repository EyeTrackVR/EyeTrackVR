#include "core/i18n.hpp"

#include <algorithm>
#include <atomic>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

#include <toml++/toml.hpp>

#include "core/log.hpp"
#include "core/paths.hpp"

namespace etvr::i18n {
namespace {

namespace fs = std::filesystem;
const log::Logger logger("localization");

using Catalog = std::map<std::string, std::string, std::less<>>;

struct Texts {
    Catalog english, active;
    std::string code = "en";
};

// The language can change while other threads read texts, and text() returns references: old texts are kept
struct State {
    std::mutex init_mutex;
    std::vector<std::unique_ptr<const Texts>> loaded;
    const Texts none;
    std::atomic<const Texts*> current = &none;
    std::mutex missing_mutex;
    std::set<std::string, std::less<>> missing;  // warned about once; also what text() returns for them
};
State& state() {
    static State s;
    return s;
}
const Texts& texts() { return *state().current.load(std::memory_order_acquire); }

void flatten(const toml::table& table, const std::string& prefix, Catalog& out) {
    for (const auto& [key, node] : table) {
        const std::string name = prefix + std::string(key.str());
        if (const auto* child = node.as_table()) flatten(*child, name + ".", out);
        else if (const auto text = node.value_exact<std::string>()) out.emplace(name, *text);
    }
}

Catalog load(const fs::path& path) {
    Catalog out;
    try {
        flatten(toml::parse(paths::read_file(path)), "", out);
    } catch (const std::exception& e) {
        logger.warning("Could not load language file {}: {}", paths::to_utf8(path), e.what());
    }
    return out;
}

// The [meta] table at the top of a language file, without parsing the rest
Catalog load_meta(const fs::path& path) {
    std::ifstream file(path);
    std::string line, head;
    while (std::getline(file, line)) {
        const auto start = line.find_first_not_of(" \t");
        const bool table = start != std::string::npos && line[start] == '[';
        if (table && (!head.empty() || line.compare(start, 6, "[meta]") != 0)) break;
        if (table || !head.empty()) head += line + "\n";
    }
    Catalog out;
    try {
        flatten(toml::parse(head), "", out);
    } catch (const std::exception&) {
        return load(path);
    }
    return out;
}

const std::string& missing(std::string_view key) {
    State& s = state();
    std::lock_guard lock(s.missing_mutex);
    const auto [it, added] = s.missing.emplace(key);
    if (added) logger.warning("Missing translation key: {}", key);
    return *it;
}

}  // namespace

void init(std::string_view language_code) {
    State& all = state();
    std::lock_guard lock(all.init_mutex);
    auto next = std::make_unique<Texts>();
    Texts& s = *next;
    const fs::path dir = paths::resource("lang");
    s.english = load(dir / "en.toml");
    if (s.english.empty()) logger.error("English catalog (en.toml) missing or empty; UI text will fall back to raw keys.");
    s.code = language_code.empty() ? "en" : std::string(language_code);
    if (s.code != "en") {
        const fs::path path = dir / paths::from_utf8(s.code + ".toml");
        std::error_code ec;
        const bool safe = s.code.find_first_of("/\\.") == std::string::npos;
        if (safe && fs::exists(path, ec)) {
            s.active = load(path);
        } else {
            logger.warning("Language '{}' not found; using English.", s.code);
            s.code = "en";
        }
    }
    logger.info("Localization initialized: language={}", s.code);
    all.current.store(next.get(), std::memory_order_release);
    all.loaded.push_back(std::move(next));
}

const std::string& active_language() { return texts().code; }

std::vector<Language> available_languages() {
    std::vector<Language> languages;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(paths::resource("lang"), ec)) {
        const std::string stem = paths::to_utf8(entry.path().stem());
        if (entry.path().extension() != ".toml" || stem.empty() || stem[0] == '_') continue;
        const Catalog meta = load_meta(entry.path());
        const auto get = [&](const char* key, const std::string& fallback) {
            const auto it = meta.find(key);
            return it == meta.end() || it->second.empty() ? fallback : it->second;
        };
        Language language;
        language.code = get("meta.code", stem);
        language.name = get("meta.name", language.code);
        language.native_name = get("meta.native_name", language.name);
        languages.push_back(std::move(language));
    }
    if (std::none_of(languages.begin(), languages.end(), [](const Language& l) { return l.code == "en"; }))
        languages.push_back({"en", "English", "English"});
    std::sort(languages.begin(), languages.end(), [](const Language& a, const Language& b) {
        return std::pair(a.code != "en", a.native_name) < std::pair(b.code != "en", b.native_name);
    });
    return languages;
}

const std::string& text(std::string_view key) {
    const Texts& s = texts();
    if (const auto it = s.active.find(key); it != s.active.end()) return it->second;
    return text_english(key);
}
const std::string& text_english(std::string_view key) {
    const Texts& s = texts();
    if (const auto it = s.english.find(key); it != s.english.end()) return it->second;
    return missing(key);
}

std::string substitute(std::string_view text, std::initializer_list<Arg> args) {
    std::string out;
    out.reserve(text.size() + 32);
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if ((c == '{' || c == '}') && i + 1 < text.size() && text[i + 1] == c) {
            out += c;
            ++i;
            continue;
        }
        if (c == '{') {
            const size_t end = text.find('}', i);
            if (end != std::string_view::npos) {
                const std::string_view name = text.substr(i + 1, end - i - 1);
                const auto arg = std::find_if(args.begin(), args.end(), [&](const Arg& a) { return a.name == name; });
                if (arg != args.end()) {
                    out += arg->value;
                    i = end;
                    continue;
                }
            }
        }
        out += c;
    }
    return out;
}

}  // namespace etvr::i18n
