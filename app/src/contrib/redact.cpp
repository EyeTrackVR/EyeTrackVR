// bundles.redact(): Python's expressions as hand-written matchers, each linear in the text
#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "contrib/bundles.hpp"
#include "contrib/unicode_text.hpp"

namespace etvr::contrib {
namespace {

using Text = std::u32string;
using unicode::is_decimal;
using unicode::is_space;
using unicode::is_word;

bool is_slash(char32_t c) { return c == '/' || c == '\\'; }
bool is_hex(char32_t c) { return (c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'f'); }
bool is_ascii_letter(char32_t c) { return (c | 0x20) >= 'a' && (c | 0x20) <= 'z'; }
bool is_zone(char32_t c) { return is_word(c) || c == '.' || c == '-'; }

// With re.IGNORECASE four other characters stand for a letter. letter is lower case
bool is_letter(char32_t c, char letter) {
    if (c < 0x80) return (c >= 'A' && c <= 'Z' ? c | 0x20 : c) == static_cast<char32_t>(letter);
    return (letter == 's' && c == 0x17F) || (letter == 'k' && c == 0x212A) || (letter == 'i' && (c == 0x130 || c == 0x131));
}

// One place in the text to try. Positions may be at the end, where no test holds
class At {
public:
    At(const Text& text, size_t position) : text_(text), at(position) {}
    template <class Test> bool is(Test test) const { return at < text_.size() && test(text_[at]); }
    bool is(char c) const { return at < text_.size() && text_[at] == static_cast<char32_t>(c); }
    bool take(char c) {
        if (!is(c)) return false;
        ++at;
        return true;
    }
    template <class Test> size_t take_all(Test test, size_t limit = Text::npos) {
        size_t count = 0;
        for (; count < limit && is(test); ++count) ++at;
        return count;
    }
    // word in lower case, matched in any
    bool take_word(std::string_view word) {
        if (text_.size() - std::min(at, text_.size()) < word.size()) return false;
        for (size_t i = 0; i < word.size(); ++i)
            if (!is_letter(text_[at + i], word[i])) return false;
        at += word.size();
        return true;
    }
    bool after_word() const { return at > 0 && is_word(text_[at - 1]); }
    bool boundary() const { return after_word() != is(is_word); }  // \b

private:
    const Text& text_;

public:
    size_t at;
};

struct Found {
    size_t end;
    Text replacement;
};

// re.sub(): match(text, start) looks for a match that begins at start
template <class Match> Text substitute(Text text, Match match) {
    Text out;
    size_t copied = 0;
    for (size_t start = 0; start < text.size();) {
        const std::optional<Found> found = match(text, start);
        if (!found) {
            ++start;
            continue;
        }
        out.append(text, copied, start - copied);
        out += found->replacement;
        start = copied = found->end;
    }
    if (copied == 0) return text;
    return out.append(text, copied, Text::npos);
}

// (?i)(?:[A-Z]:[\\/]+Users[\\/]+(?:[^\\/\r\n:*?"<>|]+(?=[\\/])|[^\\/\s]+)|(?:/home/|/Users/)[^\\/\s]+)
// A Windows user name may hold spaces when a slash follows it
std::optional<Found> home_folder(const Text& text, size_t start) {
    const auto unspaced = [](char32_t c) { return !is_slash(c) && !is_space(c); };
    At at(text, start);
    if (at.take('/')) {
        if (!at.take_word("home/") && !at.take_word("users/")) return std::nullopt;
    } else {
        const auto drive = [](char32_t c) { return is_ascii_letter(c) || is_letter(c, 's') || is_letter(c, 'k') || is_letter(c, 'i'); };
        if (!at.take_all(drive, 1) || !at.take(':') || !at.take_all(is_slash) || !at.take_word("users") || !at.take_all(is_slash))
            return std::nullopt;
        At name = at;
        if (name.take_all([](char32_t c) { return std::u32string_view(U"\\/\r\n:*?\"<>|").find(c) == std::u32string_view::npos; }) &&
            name.is(is_slash))
            return Found{name.at, U"<HOME>"};
    }
    if (!at.take_all(unspaced)) return std::nullopt;
    return Found{at.at, U"<HOME>"};
}

bool take_secret(At& at) {
    at.take_all(is_space);
    return at.take_all([](char32_t c) { return !is_space(c); }) > 0;
}

// (?i)\bBearer\s+\S+
std::optional<Found> bearer(const Text& text, size_t start) {
    At at(text, start);
    if (!at.take_word("bearer") || At(text, start).after_word() || !at.is(is_space) || !take_secret(at)) return std::nullopt;
    return Found{at.at, U"Bearer <REDACTED>"};
}

// (?i)\b(password|passwd|token|secret|api[_-]?key|authorization)\s*[:=]\s*\S+
std::optional<Found> credential(const Text& text, size_t start) {
    At at(text, start);
    const auto take_name = [&at] {
        for (const char* name : {"password", "passwd", "token", "secret", "authorization"})
            if (at.take_word(name)) return true;
        if (!at.take_word("api")) return false;
        if (!at.take('_')) at.take('-');
        return at.take_word("key");
    };
    if (!take_name() || At(text, start).after_word()) return std::nullopt;
    const size_t name_end = at.at;
    at.take_all(is_space);
    if ((!at.take(':') && !at.take('=')) || !take_secret(at)) return std::nullopt;
    return Found{at.at, text.substr(start, name_end - start) + U"=<REDACTED>"};
}

// (?<!\w)(?:[0-9a-fA-F]{0,4}:){2,}[0-9a-fA-F:.]{0,45}(?:%[\w.-]+)?(?!\w)
// The end of a match whose groups end at at, trying the longest rest first as a regular expression does
std::optional<size_t> ipv6_end(const Text& text, size_t groups_end) {
    At at(text, groups_end);
    at.take_all([](char32_t c) { return is_hex(c) || c == ':' || c == '.'; }, 45);
    if (At zone = at; zone.take('%') && zone.take_all(is_zone)) return zone.at;
    for (;; --at.at) {
        if (!at.is(is_word)) return at.at;
        if (at.at == groups_end) return std::nullopt;
    }
}

std::optional<Found> ipv6(const Text& text, size_t start) {
    At at(text, start);
    if (at.after_word()) return std::nullopt;
    size_t groups = 0, last = 0, before_last = 0;
    while (true) {
        at.take_all(is_hex, 4);
        if (!at.take(':')) break;
        before_last = std::exchange(last, at.at);
        ++groups;
    }
    if (groups < 2) return std::nullopt;
    std::optional<size_t> end = ipv6_end(text, last);
    if (!end && groups > 2) end = ipv6_end(text, before_last);
    if (!end) return std::nullopt;
    Text found = text.substr(start, *end - start);
    // 15:56:01(.123) or 4:3:2: all-decimal groups, no "::", fewer than eight
    const std::u32string_view address = std::u32string_view(found).substr(0, found.find(U'%'));
    const bool decimal = std::none_of(address.begin(), address.end(), is_ascii_letter);
    const bool time = decimal && found.find(U"::") == Text::npos && std::count(address.begin(), address.end(), U':') < 7;
    return Found{*end, time ? std::move(found) : U"<IP>"};
}

// \b(?:\d{1,3}\.){3}\d{1,3}\b
std::optional<Found> ipv4(const Text& text, size_t start) {
    At at(text, start);
    if (!at.is(is_decimal) || at.after_word()) return std::nullopt;
    for (int part = 0; part < 4; ++part)
        if ((part > 0 && !at.take('.')) || !at.take_all(is_decimal, 3)) return std::nullopt;
    if (!at.boundary()) return std::nullopt;
    return Found{at.at, U"<IP>"};
}

// \bAKIA[A-Z0-9]{16}\b
std::optional<Found> aws_key(const Text& text, size_t start) {
    if (text.compare(start, 4, U"AKIA") != 0) return std::nullopt;
    At at(text, start);
    if (at.after_word()) return std::nullopt;
    at.at += 4;
    const auto allowed = [](char32_t c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    if (at.take_all(allowed, 16) != 16 || !at.boundary()) return std::nullopt;
    return Found{at.at, U"<AWS_ACCESS_KEY>"};
}

// \b[\w.+-]+@[\w.-]+\.[A-Za-z]{2,}\b, looked for from each "@": from the start of a match the time would be quadratic
Text without_email(Text text) {
    // The end of the address whose host starts at host
    const auto address_end = [&text](size_t host) -> std::optional<size_t> {
        At at(text, host);
        at.take_all(is_zone);
        for (size_t dot = at.at; dot-- > host + 1;) {
            if (text[dot] != '.') continue;
            At top(text, dot + 1);
            if (top.take_all(is_ascii_letter) >= 2 && top.boundary()) return top.at;
        }
        return std::nullopt;
    };
    Text out;
    size_t copied = 0;
    for (size_t sign = text.find(U'@'); sign != Text::npos; sign = text.find(U'@', sign + 1)) {
        size_t start = sign;
        while (start > copied && (is_zone(text[start - 1]) || text[start - 1] == '+')) --start;
        while (start < sign && !At(text, start).boundary()) ++start;
        if (start == sign) continue;
        const std::optional<size_t> end = address_end(sign + 1);
        if (!end) continue;
        out.append(text, copied, start - copied);
        out += U"<EMAIL>";
        copied = *end;
    }
    if (copied == 0) return text;
    return out.append(text, copied, Text::npos);
}

}  // namespace

std::string redact(std::string_view utf8) {
    Text text = unicode::decode(utf8);
    text = substitute(std::move(text), home_folder);
    text = substitute(std::move(text), bearer);
    text = substitute(std::move(text), credential);
    text = substitute(std::move(text), ipv6);  // before IPv4, so a v4-mapped address goes as a whole
    text = substitute(std::move(text), ipv4);
    text = without_email(std::move(text));
    text = substitute(std::move(text), aws_key);
    return unicode::encode(text);
}

}  // namespace etvr::contrib
