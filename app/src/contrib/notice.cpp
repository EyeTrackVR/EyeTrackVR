#include "contrib/notice.hpp"

#include <algorithm>

#include <nlohmann/json.hpp>

#include "contrib/unicode_text.hpp"
#include "core/i18n.hpp"
#include "core/paths.hpp"

namespace etvr::contrib {
namespace {

bool is_digit(char c) { return c >= '0' && c <= '9'; }

std::vector<std::string_view> split(std::string_view text, std::string_view separator) {
    std::vector<std::string_view> parts;
    while (true) {
        const size_t end = text.find(separator);
        parts.push_back(text.substr(0, end));
        if (end == std::string_view::npos) return parts;
        text.remove_prefix(end + separator.size());
    }
}

size_t word_count(std::string_view text) {
    size_t words = 0;
    for (size_t i = 0; i < text.size(); ++i) words += text[i] != ' ' && (i == 0 || text[i - 1] == ' ');
    return words;
}

// "Who we are. Fovea Labs LLC ..." as its lead-in and the rest: ([A-Z][A-Za-z' ]{1,40}?)\.\s+(.+), of at most 5 words
struct Section {
    std::string_view heading, text;
};
std::optional<Section> lead_in(std::string_view paragraph) {
    const auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '\'' || c == ' '; };
    const auto dot = static_cast<size_t>(std::find_if_not(paragraph.begin(), paragraph.end(), letter) - paragraph.begin());
    if (dot < 2 || dot > 41 || dot == paragraph.size() || paragraph[dot] != '.' || paragraph[0] < 'A' || paragraph[0] > 'Z') return std::nullopt;
    const std::string_view heading = paragraph.substr(0, dot), after = paragraph.substr(dot + 1);
    const size_t text = after.find_first_not_of(" \t\r\n\v\f");
    if (text == 0 || text == std::string_view::npos || word_count(heading) > 5) return std::nullopt;
    return Section{heading, after.substr(text)};
}

bool is_numbered(std::string_view line) {
    const auto dot = static_cast<size_t>(std::find_if_not(line.begin(), line.end(), is_digit) - line.begin());
    return dot > 0 && line.substr(dot, 2) == ". ";
}

}  // namespace

std::optional<Terms> bundled_notice() {
    try {
        const auto notice = nlohmann::json::parse(paths::read_file(paths::resource("contributions/notice.json")));
        return Terms{notice.at("version").get<std::string>(), notice.at("text").get<std::string>()};
    } catch (const paths::fs::filesystem_error&) {
    } catch (const nlohmann::json::exception&) {
    }
    return std::nullopt;
}

std::vector<NoticeLine> layout_notice(std::string_view notice, bool title) {
    using Style = NoticeLine::Style;
    std::vector<NoticeLine> lines;
    const auto add = [&](Style style, std::string_view text) { lines.push_back({style, std::string(text)}); };
    const std::vector<std::string_view> paragraphs = split(unicode::strip(notice), "\n\n");
    for (size_t i = 0; i < paragraphs.size(); ++i) {
        std::string_view paragraph = paragraphs[i];
        // Only a short first line with the notice proper after it is its title
        const bool short_line = !paragraph.empty() && paragraph.find('\n') == std::string_view::npos && paragraph.back() != '.' &&
                                unicode::length(paragraph) <= 80;
        if (i == 0 && paragraphs.size() > 1 && short_line) {
            if (title) add(Style::Title, paragraph);
            continue;
        }
        if (const auto section = lead_in(paragraph)) {
            add(Style::Heading, section->heading);
            paragraph = section->text;
        }
        for (const std::string_view line : split(paragraph, "\n")) {
            if (line.substr(0, 2) == "- ") add(Style::Item, "•  " + std::string(line.substr(2)));
            else add(is_numbered(line) ? Style::Item : Style::Body, line);
        }
    }
    return lines;
}

std::string version_label(std::string_view version) {
    // (\d{4})-(\d{2})-(\d{2})-v(\d+)$
    const auto other = [&] { return tr("contributions.agreement_version_other", {{"version", std::string(version)}}); };
    size_t number = version.size();
    while (number > 0 && is_digit(version[number - 1])) --number;
    constexpr std::string_view kShape = "0000-00-00-v";
    if (number == version.size() || number < kShape.size()) return other();
    const std::string_view date = version.substr(number - kShape.size(), kShape.size());
    for (size_t i = 0; i < kShape.size(); ++i)
        if (kShape[i] == '0' ? !is_digit(date[i]) : date[i] != kShape[i]) return other();

    const auto two_digits = [&](size_t at) { return static_cast<size_t>((date[at] - '0') * 10 + (date[at + 1] - '0')); };
    const size_t month = two_digits(5);
    if (month < 1 || month > 12) return other();
    std::vector<std::string_view> months = split(tr("contributions.months"), " ");
    if (months.size() != 12) months = split(i18n::text_english("contributions.months"), " ");
    if (months.size() != 12) return other();
    return tr("contributions.agreement_version", {{"number", std::string(version.substr(number))},
                                                  {"day", std::to_string(two_digits(8))},
                                                  {"month", std::string(months[month - 1])},
                                                  {"year", std::string(date.substr(0, 4))}});
}

}  // namespace etvr::contrib
