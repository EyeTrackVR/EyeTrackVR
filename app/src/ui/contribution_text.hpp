// Text of the contribution pages: agreements with their headings and lists, and texts with one numbered or bulleted item a line
#pragma once
#include <cui/cui.h>

#include <initializer_list>
#include <string_view>
#include <vector>

#include "contrib/notice.hpp"

namespace etvr::ui {

// An agreement's lines, for a column that has its own space around them
void notice_lines(cui_ctx* ctx, const std::vector<contrib::NoticeLine>& lines);
// An agreement in a scrolling area of its own; with CUI_FIT it is as high as its text. id also names it for cui_scroll_to
void notice(cui_ctx* ctx, const char* id, const std::vector<contrib::NoticeLine>& lines, cui_size height);

// The height that is left in a scrolling area for the box between others, from the latest layout; below least it is least,
// and the area scrolls. taken: the padding and gaps
float height_left(cui_ctx* ctx, const char* area, std::initializer_list<const char*> others, float taken, float least);

// "1.  First\n2.  Second" or "•  First\n•  Second", with later lines of an item aligned to its first
void item_list(cui_ctx* ctx, std::string_view text, cui_color color = {});

}  // namespace etvr::ui
