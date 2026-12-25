#include "ui/contribution_text.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>

#include "ui/widgets.hpp"

namespace etvr::ui {

namespace {

constexpr float kLongestLine = 720;  // points. Wider windows get a margin on the right instead
constexpr const char* kBullet = "\xE2\x80\xA2";

struct Item {
    std::string marker, text;  // no marker: a plain line
};

Item split_item(std::string_view line) {
    const auto rest = [&](size_t from) {
        while (from < line.size() && line[from] == ' ') from++;
        return std::string(line.substr(from));
    };
    if (line.substr(0, 3) == kBullet) return {kBullet, rest(3)};
    if (line.substr(0, 2) == "- ") return {kBullet, rest(2)};
    size_t digits = 0;
    while (digits < line.size() && std::isdigit(static_cast<unsigned char>(line[digits]))) digits++;
    if (digits > 0 && line.substr(digits, 2) == ". ") return {std::string(line.substr(0, digits + 1)), rest(digits + 2)};
    return {"", std::string(line)};
}

void item(cui_ctx* ctx, std::string_view line, const TextOpts& look) {
    const Item parts = split_item(line);
    TextOpts body = look;
    body.width = CUI_FILL;
    if (parts.marker.empty()) {
        text(ctx, parts.text, body);
        return;
    }
    const auto columns = row(ctx, {.width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_START});
    TextOpts marker = look;
    marker.width = CUI_PX(20);  // with the gap as wide as a checkbox
    text(ctx, parts.marker, marker);
    text(ctx, parts.text, body);
}

}  // namespace

void notice_lines(cui_ctx* ctx, const std::vector<contrib::NoticeLine>& lines) {
    using Style = contrib::NoticeLine::Style;
    const auto content = column(ctx, {.width = CUI_FILL, .max_width = kLongestLine, .gap = 6});
    bool first = true;
    for (const contrib::NoticeLine& line : lines) {
        if (line.style == Style::Title) {
            heading(ctx, line.text);
        } else if (line.style == Style::Heading) {
            if (!first) gap(ctx, 6);
            heading(ctx, line.text, 14);
        } else {
            item(ctx, line.text, {.size = 14, .color = theme::colors(ctx).text_fg});
        }
        first = false;
    }
}

void notice(cui_ctx* ctx, const char* id, const std::vector<contrib::NoticeLine>& lines, cui_size height) {
    const auto frame = column(ctx, {.width = CUI_FILL, .height = height,
                                    .bg = theme::colors(ctx).text_bg, .border_color = CUI_COLOR_BORDER_SUBTLE, .border = 1, .radius = 8,
                                    .clip = true});
    const auto text = [&] {
        const auto content = column(ctx, {.width = CUI_FILL, .pad_x = 20, .pad_y = 14});
        notice_lines(ctx, lines);
    };
    if (height.kind == CUI_SIZE_FIT) {
        text();
        return;
    }
    const cui_scroll_opts area{.id = id, .width = CUI_FILL, .height = CUI_FILL, .fade_edges = true};
    cui_scroll_begin(ctx, &area);
    text();
    cui_scroll_end(ctx);
}

float height_left(cui_ctx* ctx, const char* area, std::initializer_list<const char*> others, float taken, float least) {
    float left = cui_get_rect(ctx, cui_make_id(ctx, area)).h;
    if (left <= 0) cui_request_redraw(ctx);  // not laid out yet
    left -= taken;
    for (const char* other : others) left -= cui_get_rect(ctx, cui_make_id(ctx, other)).h;
    return std::max(std::floor(left), least);
}

void item_list(cui_ctx* ctx, std::string_view text, cui_color color) {
    const auto list = column(ctx, {.width = CUI_FILL, .gap = 4});
    while (!text.empty()) {
        const size_t end = std::min(text.find('\n'), text.size());
        item(ctx, text.substr(0, end), {.color = color});
        text.remove_prefix(std::min(end + 1, text.size()));
    }
}

}  // namespace etvr::ui
