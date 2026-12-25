#include "ui/markdown.hpp"

#include <cui/cui_app.h>

#include <algorithm>
#include <optional>
#include <regex>
#include <vector>

namespace etvr::markdown {

namespace {

constexpr auto npos = std::string_view::npos;

bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_digit(char c) { return c >= '0' && c <= '9'; }
// Bytes over 127 belong to letters of other scripts
bool is_word(char c) { return is_alpha(c) || is_digit(c) || c == '_' || static_cast<unsigned char>(c) > 127; }
bool is_space(char c) { return c == ' ' || c == '\t'; }
bool is_punctuation(char c) { return c > ' ' && c < 127 && !is_alpha(c) && !is_digit(c); }

bool is_web(std::string_view url) {
    const auto starts = [&](std::string_view scheme) {
        return url.size() > scheme.size() && std::equal(scheme.begin(), scheme.end(), url.begin(),
                                                        [](char a, char b) { return a == (b >= 'A' && b <= 'Z' ? b + 32 : b); });
    };
    return starts("http://") || starts("https://");
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
    return s;
}

// GitHub shows a link to a pull request, a comparison or a commit by its short name
std::optional<std::string> short_name(std::string_view url) {
    static const std::regex github(
        R"(https?://github\.com/[\w.\-]+/[\w.\-]+/(?:(?:pull|issues|discussions)/(\d+)|compare/([^\s?#]+?)|commit/([0-9a-f]{7,40}))/?)");
    std::match_results<std::string_view::const_iterator> match;
    if (url.size() > 500 || !std::regex_match(url.begin(), url.end(), match, github)) return std::nullopt;
    if (match[1].matched) return "#" + match[1].str();
    if (match[3].matched) return match[3].str().substr(0, 7);
    return match[2].str();
}

std::string escaped(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == '*' || c == '_' || c == '~' || c == '`' || c == '[' || c == ']' || c == '\\') out += '\\';
        out += c;
    }
    return out;
}

std::string link(std::string_view url, bool in_link) {
    const auto name = short_name(url);
    if (in_link) return escaped(name ? *name : std::string(url));
    if (name) return "[" + escaped(*name) + "](" + std::string(url) + ")";
    return "<" + std::string(url) + ">";
}

// Without the punctuation of the sentence around it
std::string_view bare_url(std::string_view url) {
    while (!url.empty() && (std::string_view(".,;:!?'\"*_~").find(url.back()) != npos ||
                            (url.back() == ')' && std::count(url.begin(), url.end(), ')') > std::count(url.begin(), url.end(), '('))))
        url.remove_suffix(1);
    return url;
}

struct Target {
    std::string_view label, url;
    size_t end;
};

// [label](address "title") at the bracket. Brackets in the label and round ones in the address come in pairs
std::optional<Target> read_link(std::string_view text, size_t at) {
    int depth = 0;
    size_t close = at;
    for (; close < text.size(); close++) {
        if (text[close] == '[') depth++;
        if (text[close] == ']' && --depth == 0) break;
    }
    if (close + 1 >= text.size() || text[close + 1] != '(') return std::nullopt;
    const size_t start = close + 2;
    size_t end = start;
    for (depth = 0; end < text.size() && !is_space(text[end]); end++) {
        if (text[end] == '(') depth++;
        if (text[end] == ')' && --depth < 0) break;
    }
    const std::string_view url = text.substr(start, end - start);
    while (end < text.size() && is_space(text[end])) end++;
    if (end < text.size() && text[end] == '"') {
        end = text.find('"', end + 1);
        if (end != npos) end++;
    }
    if (end >= text.size() || text[end] != ')') return std::nullopt;
    return Target{text.substr(at + 1, close - at - 1), url, end + 1};
}

std::string inline_text(std::string_view text, bool in_link = false) {
    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        const std::string_view rest = text.substr(i);
        if (c == '\\' && i + 1 < text.size() && is_punctuation(text[i + 1])) {
            out += rest.substr(0, 2);
            i += 2;
            continue;
        }
        if (c == '`') {  // code is shown as written
            const size_t ticks = std::min(rest.find_first_not_of('`'), rest.size());
            size_t close = rest.find(rest.substr(0, ticks), ticks);
            while (close != npos && close + ticks < rest.size() && rest[close + ticks] == '`') {
                close = rest.find_first_not_of('`', close);
                close = close == npos ? npos : rest.find(rest.substr(0, ticks), close);
            }
            const size_t length = close == npos ? ticks : close + ticks;
            out += rest.substr(0, length);
            i += length;
            continue;
        }
        const bool image = rest.substr(0, 2) == "![";
        if (c == '[' || image) {
            if (const auto target = read_link(text, i + image)) {
                const std::string label = image ? std::string(target->label) : inline_text(target->label, true);
                if (!target->label.empty()) out += is_web(target->url) && !in_link ? "[" + label + "](" + std::string(target->url) + ")" : label;
                i = target->end;
                continue;
            }
        }
        if (c == '<') {
            const size_t close = rest.find('>');
            const std::string_view inside = close == npos ? std::string_view() : rest.substr(1, close - 1);
            if (is_web(inside) && inside.find(' ') == npos) {
                out += link(inside, in_link);
                i += close + 1;
                continue;
            }
            const size_t name = !inside.empty() && inside[0] == '/' ? 1 : 0;
            if (inside.size() > name && is_alpha(inside[name]) && inside.find('<') == npos) {
                const std::string_view tag = trim(inside.substr(0, inside.size() - (inside.back() == '/')));
                if (tag == "br") out += "<br>";
                i += close + 1;
                continue;
            }
        }
        if (c == 'h' && is_web(rest)) {
            const std::string_view url = bare_url(rest.substr(0, rest.find_first_of(" \t<>\"`")));
            if (is_web(url)) {
                out += link(url, in_link);
                i += url.size();
                continue;
            }
        }
        if (c == '@' && (i == 0 || (!is_word(text[i - 1]) && std::string_view("@/.").find(text[i - 1]) == npos))) {
            size_t end = 1;
            while (end < rest.size() && (is_alpha(rest[end]) || is_digit(rest[end]) || rest[end] == '-')) end++;
            const bool stands_alone = end == rest.size() || (!is_word(rest[end]) && rest[end] != '@' && rest[end] != '/');
            if (end > 1 && end <= 40 && rest[1] != '-' && rest[end - 1] != '-' && stands_alone) {
                const std::string user(rest.substr(1, end - 1));
                out += in_link ? "@" + user : "[@" + user + "](https://github.com/" + user + ")";
                i += end;
                continue;
            }
        }
        out += c;
        i++;
    }
    return out;
}

std::string clean(std::string_view markdown) {
    std::string out;
    size_t column = 0;
    for (size_t i = 0; i < markdown.size(); i++) {
        if (markdown.compare(i, 4, "<!--") == 0) {
            if (const size_t end = markdown.find("-->", i + 4); end != npos) {
                i = end + 2;
                continue;
            }
        }
        const char c = markdown[i];
        if (c == '\r') {
            if (i + 1 < markdown.size() && markdown[i + 1] == '\n') continue;
            out += '\n';
            column = 0;
        } else if (c == '\t') {
            do out += ' ';
            while (++column % 4 != 0);
        } else {
            out += c;
            column = c == '\n' ? 0 : column + 1;
        }
    }
    return out;
}

bool is_rule(std::string_view line) {
    const char mark = line.empty() ? ' ' : line[0];
    if (mark != '-' && mark != '*' && mark != '_') return false;
    return std::all_of(line.begin(), line.end(), [mark](char c) { return c == mark || is_space(c); }) &&
           std::count(line.begin(), line.end(), mark) >= 3;
}

// The length of "- " or "12. ", else 0
size_t list_marker(std::string_view line) {
    size_t end = 0;
    if (!line.empty() && std::string_view("-*+").find(line[0]) != npos) {
        end = 1;
    } else {
        while (end < line.size() && end < 9 && is_digit(line[end])) end++;
        if (end == 0 || end >= line.size() || (line[end] != '.' && line[end] != ')')) return 0;
        end++;
    }
    const size_t marker = end;
    while (end < line.size() && is_space(line[end])) end++;
    return end > marker ? end : 0;
}

bool is_heading(std::string_view line) {
    const size_t level = line.find_first_not_of('#');
    return level != npos && level >= 1 && level <= 6 && is_space(line[level]);
}

std::string quote_text(std::string_view text) {
    if (text.size() > 3 && text.substr(0, 2) == "[!" && text.back() == ']') {
        for (const char* name : {"Note", "Tip", "Important", "Warning", "Caution"}) {
            const std::string_view word(name), alert = text.substr(2, text.size() - 3);
            if (alert.size() == word.size() && std::equal(word.begin(), word.end(), alert.begin(), [](char a, char b) {
                    return (a >= 'a' && a <= 'z' ? a - 32 : a) == b;
                }))
                return "**" + std::string(word) + "**";
        }
    }
    return inline_text(text);
}

bool visible(std::string_view text) { return trim(text).size() > 0; }

}  // namespace

std::string prepare(std::string_view markdown) {
    enum class Line { Blank, Text, Item, Quote, Table, Other };
    const std::string text = clean(markdown);
    std::string out, fence;
    Line before = Line::Blank;
    bool in_list = false;
    // Two spaces at a line's end keep the break. A blank line keeps a paragraph from joining what comes before it
    const auto add = [&](Line kind, const std::string& line) {
        const bool same_list = in_list && (kind == Line::Item || kind == Line::Text);
        const bool joins = kind == before || same_list;
        if (before != Line::Blank && !joins && kind != Line::Blank) out += '\n';
        const bool breaks = kind == Line::Text || kind == Line::Item || kind == Line::Quote;
        out += line + (breaks ? "  \n" : "\n");
        before = kind;
    };
    size_t start = 0;
    while (start <= text.size()) {
        const size_t end = std::min(text.find('\n', start), text.size());
        const std::string_view line = std::string_view(text).substr(start, end - start), stripped = trim(line);
        start = end + 1;
        const size_t spaces = std::min(line.find_first_not_of(' '), line.size());
        if (!fence.empty()) {
            const bool closes = stripped.substr(0, fence.size()) == fence && stripped.find_first_not_of(fence[0]) == npos;
            out += std::string(closes ? stripped : line) + "\n";
            if (closes) fence.clear();
            continue;
        }
        if (stripped.empty()) {
            if (before != Line::Blank) add(Line::Blank, "");
            continue;
        }
        if (spaces <= 3 && (stripped.substr(0, 3) == "```" || stripped.substr(0, 3) == "~~~")) {
            fence = std::string(stripped.substr(0, std::min(stripped.find_first_not_of(stripped[0]), stripped.size())));
            in_list = false;
            add(Line::Other, std::string(stripped));
            continue;
        }
        if (spaces <= 3 && is_heading(stripped)) {
            const size_t level = stripped.find(' ');
            const std::string title = inline_text(trim(stripped.substr(level)));
            in_list = false;
            if (visible(title)) add(Line::Other, std::string(stripped.substr(0, level)) + " " + title);
            continue;
        }
        if (spaces <= 3 && is_rule(stripped)) {
            in_list = false;
            add(Line::Other, "---");
            continue;
        }
        if (const size_t marker = list_marker(stripped)) {
            // One kind of bullet: another would start a new list
            const std::string bullet = is_digit(stripped[0]) ? std::string(stripped.substr(0, marker)) : "-" + std::string(marker - 1, ' ');
            add(Line::Item, std::string(in_list ? spaces : 0, ' ') + bullet + inline_text(stripped.substr(marker)));
            in_list = true;
            continue;
        }
        if (in_list && spaces >= 2) {  // a further line of the item above
            const std::string more = inline_text(stripped);
            if (visible(more)) add(Line::Text, std::string(spaces, ' ') + more);
            continue;
        }
        in_list = false;
        if (stripped[0] == '>') {
            const std::string quote = quote_text(trim(stripped.substr(1)));
            if (visible(quote)) add(Line::Quote, "> " + quote);
        } else if (stripped[0] == '|') {
            add(Line::Table, inline_text(stripped));
        } else if (const std::string plain = inline_text(stripped); visible(plain)) {
            add(Line::Text, plain);
        }
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return out;
}

std::string shorten(std::string_view markdown, size_t limit) {
    if (markdown.size() <= limit) return std::string(markdown);
    size_t cut = limit > 0 ? markdown.rfind('\n', limit - 1) : 0;
    if (cut == npos || cut == 0) {
        cut = limit;
        while (cut > 0 && (static_cast<unsigned char>(markdown[cut]) & 0xC0) == 0x80) cut--;  // not inside a character
    }
    std::string_view kept = markdown.substr(0, cut);
    while (!kept.empty() && (is_space(kept.back()) || kept.back() == '\n' || kept.back() == '\r')) kept.remove_suffix(1);
    return std::string(kept) + "\n\n\xE2\x80\xA6";
}

void view(cui_ctx* ctx, const char* id, const std::string& prepared) {
    const cui_markdown_opts opts{.width = CUI_FILL, .compact = true};
    const cui_markdown_result result = cui_markdown_ex(ctx, id, prepared.c_str(), &opts);
    if (result.link && is_web(result.link)) cui_app_open_url(result.link);
}

}  // namespace etvr::markdown
