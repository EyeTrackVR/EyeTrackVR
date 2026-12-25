// Text for every language in lang/: CUI brings Latin letters, the system's fonts the rest
#pragma once
#include <cui/cui.h>

#include <string_view>

namespace etvr::fonts {

// Adds the system's fonts to ctx. Chinese, Japanese and Korean share characters that each draws in its own way, so the language's
// font comes first; the others are there for native language names and device names. A font file is only read where its glyphs
// are drawn. Call when the language may have changed. Changing between two of these three keeps the first one's shared
// characters until the window opens again
void load(cui_ctx* ctx, std::string_view language);

}  // namespace etvr::fonts
