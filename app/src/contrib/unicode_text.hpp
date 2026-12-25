// The little Unicode the contribution rules need, as Python's str and re see it (unicodedata). Pure: any thread
#pragma once
#include <cstddef>
#include <string>
#include <string_view>

namespace etvr::contrib::unicode {

bool is_word(char32_t c);     // re's \w: letters, numbers and "_"
bool is_decimal(char32_t c);  // re's \d
bool is_space(char32_t c);    // re's \s, str.isspace()
bool is_visible(char32_t c);  // of any category but C: control, format, surrogate, private use, unassigned

bool is_utf8(std::string_view text);  // well formed, as bytes.decode("utf-8") demands
// Ill-formed bytes become U+FFFD, as with errors="replace"
std::u32string decode(std::string_view text);
std::string to_valid(std::string_view text);
std::string encode(std::u32string_view text);

// The rest is for well-formed UTF-8
size_t length(std::string_view text);                               // code points
std::string_view prefix(std::string_view text, size_t characters);  // text[:characters]
std::string_view strip(std::string_view text);                      // str.strip()

std::u32string nfc(std::u32string_view text);

}  // namespace etvr::contrib::unicode
