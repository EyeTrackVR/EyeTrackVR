// The collection agreements: the bundled copy, their versions, and their layout for display (contributions/window.py)
#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace etvr::contrib {

// One agreement as the service publishes it. Consent is bound to the exact text: never change or trim it
struct Terms {
    std::string version;
    std::string text;  // English
    bool operator==(const Terms& other) const { return version == other.version && text == other.text; }
};

// The dataset agreement shipped with the app (contributions/notice.json), readable offline. None when it can't be read
std::optional<Terms> bundled_notice();

struct NoticeLine {
    enum class Style { Title, Heading, Body, Item };
    Style style = Style::Body;
    std::string text;
};
// Lead-ins such as "Who we are." become headings, "- " and "1. " lines items. title: keep the notice's own title line
std::vector<NoticeLine> layout_notice(std::string_view notice, bool title);

// "dataset-2026-10-24-v2" as "Agreement v2 · 24 Oct 2026" in the active language
std::string version_label(std::string_view version);

}  // namespace etvr::contrib
