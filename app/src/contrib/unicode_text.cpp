#include "contrib/unicode_text.hpp"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <utility>

namespace etvr::contrib::unicode {
namespace {

struct Range {
    char32_t first, last;
};
struct CombiningRange {
    char32_t first, last;
    uint8_t order;
};
struct Decomposition {
    char32_t whole, first, second;  // second is 0 when there is one part
    bool composes;
};
#include "contrib/unicode_tables.inc"

template <class T, size_t N> const T* find(const T (&ranges)[N], char32_t c) {
    const T* range = std::lower_bound(std::begin(ranges), std::end(ranges), c, [](const T& r, char32_t value) { return r.last < value; });
    return range != std::end(ranges) && range->first <= c ? range : nullptr;
}

constexpr bool ascii_letter(char32_t c) { return (c | 0x20) >= 'a' && (c | 0x20) <= 'z'; }
constexpr bool ascii_digit(char32_t c) { return c >= '0' && c <= '9'; }

constexpr char32_t kReplacement = 0xFFFD;

// The character at the start of text and its bytes. For ill-formed text: the bytes one U+FFFD stands for, and false
struct Step {
    char32_t c;
    size_t bytes;
    bool ok;
};
Step next(std::string_view text) {
    const auto byte = [&](size_t i) { return static_cast<uint8_t>(text[i]); };
    const uint8_t lead = byte(0);
    if (lead < 0x80) return {lead, 1, true};
    if (lead < 0xC2 || lead > 0xF4) return {kReplacement, 1, false};
    const size_t bytes = lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    char32_t c = lead & (0x7F >> bytes);
    for (size_t i = 1; i < bytes; ++i) {
        // The second byte rules out overlong forms, surrogates and what is beyond U+10FFFF
        const uint8_t low = i == 1 && lead == 0xE0 ? 0xA0 : i == 1 && lead == 0xF0 ? 0x90 : 0x80;
        const uint8_t high = i == 1 && lead == 0xED ? 0x9F : i == 1 && lead == 0xF4 ? 0x8F : 0xBF;
        if (i >= text.size() || byte(i) < low || byte(i) > high) return {kReplacement, i, false};
        c = c << 6 | (byte(i) & 0x3F);
    }
    return {c, bytes, true};
}

void append(std::string& out, char32_t c) {
    if (c < 0x80) {
        out += static_cast<char>(c);
        return;
    }
    const int more = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
    out += static_cast<char>((0xFF00 >> (more + 1) & 0xFF) | static_cast<int>(c >> (6 * more)));
    for (int i = more - 1; i >= 0; --i) out += static_cast<char>(0x80 | ((c >> (6 * i)) & 0x3F));
}

constexpr bool is_continuation(char c) { return (static_cast<uint8_t>(c) & 0xC0) == 0x80; }

// Hangul syllables are put together by rule
constexpr char32_t kSyllable = 0xAC00, kLead = 0x1100, kVowel = 0x1161, kTail = 0x11A7;
constexpr char32_t kLeads = 19, kVowels = 21, kTails = 28, kSyllables = kLeads * kVowels * kTails;

void decompose(char32_t c, std::u32string& out) {
    if (c >= kSyllable && c < kSyllable + kSyllables) {
        const char32_t index = c - kSyllable;
        out += kLead + index / (kVowels * kTails);
        out += kVowel + index % (kVowels * kTails) / kTails;
        if (index % kTails) out += kTail + index % kTails;
        return;
    }
    const auto* found = std::lower_bound(std::begin(kDecompositions), std::end(kDecompositions), c,
                                         [](const Decomposition& d, char32_t value) { return d.whole < value; });
    if (found == std::end(kDecompositions) || found->whole != c) {
        out += c;
        return;
    }
    decompose(found->first, out);
    if (found->second) decompose(found->second, out);
}

// 0 when the two don't make one
char32_t compose(char32_t a, char32_t b) {
    if (a >= kLead && a < kLead + kLeads && b >= kVowel && b < kVowel + kVowels)
        return kSyllable + ((a - kLead) * kVowels + (b - kVowel)) * kTails;
    if (a >= kSyllable && a < kSyllable + kSyllables && (a - kSyllable) % kTails == 0 && b > kTail && b < kTail + kTails)
        return a + (b - kTail);
    static const auto pairs = [] {
        std::map<std::pair<char32_t, char32_t>, char32_t> all;
        for (const Decomposition& d : kDecompositions)
            if (d.composes) all.emplace(std::pair(d.first, d.second), d.whole);
        return all;
    }();
    const auto found = pairs.find({a, b});
    return found == pairs.end() ? 0 : found->second;
}

int combining(char32_t c) {
    const CombiningRange* range = c < 0x300 ? nullptr : find(kCombining, c);
    return range ? range->order : 0;
}

}  // namespace

bool is_word(char32_t c) { return c < 0x80 ? ascii_letter(c) || ascii_digit(c) || c == '_' : find(kWord, c) != nullptr; }
bool is_decimal(char32_t c) { return c < 0x80 ? ascii_digit(c) : find(kDecimal, c) != nullptr; }
bool is_space(char32_t c) {
    if (c < 0x80) return (c >= 9 && c <= 13) || (c >= 28 && c <= 32);
    return c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F ||
           c == 0x205F || c == 0x3000;
}
bool is_visible(char32_t c) { return find(kVisible, c) != nullptr; }

bool is_utf8(std::string_view text) {
    while (!text.empty()) {
        const Step step = next(text);
        if (!step.ok) return false;
        text.remove_prefix(step.bytes);
    }
    return true;
}

std::u32string decode(std::string_view text) {
    std::u32string out;
    out.reserve(text.size());
    while (!text.empty()) {
        const Step step = next(text);
        out += step.c;
        text.remove_prefix(step.bytes);
    }
    return out;
}

std::string to_valid(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    while (!text.empty()) {
        const Step step = next(text);
        if (step.ok) out.append(text.data(), step.bytes);
        else append(out, step.c);
        text.remove_prefix(step.bytes);
    }
    return out;
}

std::string encode(std::u32string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char32_t c : text) append(out, c);
    return out;
}

size_t length(std::string_view text) {
    return static_cast<size_t>(std::count_if(text.begin(), text.end(), [](char c) { return !is_continuation(c); }));
}

std::string_view prefix(std::string_view text, size_t characters) {
    size_t end = 0;
    for (; end < text.size(); ++end)
        if (!is_continuation(text[end]) && characters-- == 0) break;
    return text.substr(0, end);
}

std::string_view strip(std::string_view text) {
    while (!text.empty()) {
        const Step step = next(text);
        if (!is_space(step.c)) break;
        text.remove_prefix(step.bytes);
    }
    while (!text.empty()) {
        size_t start = text.size() - 1;
        while (start > 0 && is_continuation(text[start])) --start;
        if (!is_space(next(text.substr(start)).c)) break;
        text = text.substr(0, start);
    }
    return text;
}

std::u32string nfc(std::u32string_view text) {
    std::u32string parts;
    parts.reserve(text.size());
    for (const char32_t c : text) decompose(c, parts);
    // Marks in canonical order, between the characters they belong to
    for (auto start = parts.begin(); start != parts.end();) {
        if (combining(*start) == 0) {
            ++start;
            continue;
        }
        const auto end = std::find_if(start, parts.end(), [](char32_t c) { return combining(c) == 0; });
        std::stable_sort(start, end, [](char32_t a, char32_t b) { return combining(a) < combining(b); });
        start = end;
    }
    std::u32string out;
    out.reserve(parts.size());
    size_t starter = std::u32string::npos;
    for (const char32_t c : parts) {
        const int order = combining(c);
        if (starter != std::u32string::npos) {
            // Blocked by a mark of the same or a higher class, or by a character, in between
            const bool blocked = out.size() - 1 != starter && (combining(out.back()) >= order || combining(out.back()) == 0);
            if (const char32_t whole = blocked ? 0 : compose(out[starter], c)) {
                out[starter] = whole;
                continue;
            }
        }
        if (order == 0) starter = out.size();
        out += c;
    }
    return out;
}

}  // namespace etvr::contrib::unicode
