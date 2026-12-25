// Release notes: GitHub's Markdown shown with CUI (utils/markdown_text.py)
#pragma once
#include <cui/cui.h>

#include <string>
#include <string_view>

namespace etvr::markdown {

// GitHub's notes as the Markdown CUI understands: HTML dropped and its text kept, every line break kept, pull requests, commits
// and comparisons linked by their short names, @names linked, alerts as a bold word, and only web addresses left as links
std::string prepare(std::string_view markdown);
// At most limit bytes and an ellipsis, ending at the end of a line
std::string shorten(std::string_view markdown, size_t limit);

// Draws prepared text. A clicked link opens in the browser
void view(cui_ctx* ctx, const char* id, const std::string& prepared);

}  // namespace etvr::markdown
