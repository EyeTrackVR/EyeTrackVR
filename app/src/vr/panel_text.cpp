#include "vr/panel_text.hpp"

#include <climits>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>

#include "platform/bundle_paths.hpp"
#include "platform/os.hpp"
#include "vr/vr_dashboard.hpp"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC  // CUI brings its own copy
#include <stb_truetype.h>

namespace etvr::dashboard {

struct PanelFont {
    std::string bytes;
    stbtt_fontinfo info{};
    int ascent = 0;
};

namespace {

namespace fs = std::filesystem;

constexpr char32_t kWideFrom = 0x2E80;  // CJK, which Latin fonts lack
constexpr int kLineGap = 4;

std::u32string decode(std::string_view text) {
    std::u32string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i]);
        const int more = first < 0x80 ? 0 : first >> 5 == 0b110 ? 1 : first >> 4 == 0b1110 ? 2 : first >> 3 == 0b11110 ? 3 : -1;
        char32_t code = more <= 0 ? first : first & (0x3F >> more);
        size_t next = i + 1;
        for (int k = 0; k < more && next < text.size() && (static_cast<unsigned char>(text[next]) & 0xC0) == 0x80; ++k, ++next) {
            code = code << 6 | (static_cast<unsigned char>(text[next]) & 0x3F);
        }
        const bool good = more >= 0 && next == i + 1 + static_cast<size_t>(more);
        out.push_back(good ? code : U'\uFFFD');
        i = next;
    }
    return out;
}

std::string encode(std::u32string_view text) {
    std::string out;
    for (const char32_t c : text) {
        const auto tail = [&](int shift) { out.push_back(static_cast<char>(0x80 | (c >> shift & 0x3F))); };
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | c >> 6));
            tail(0);
        } else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | c >> 12));
            tail(6), tail(0);
        } else {
            out.push_back(static_cast<char>(0xF0 | c >> 18));
            tail(12), tail(6), tail(0);
        }
    }
    return out;
}

bool is_space(char32_t c) {
    return (c >= 9 && c <= 13) || c == ' ' || c == 0xA0 || (c >= 0x2000 && c <= 0x200A) || c == 0x202F || c == 0x3000;
}

std::unique_ptr<const PanelFont> read_font(const fs::path& file) {
    auto font = std::make_unique<PanelFont>();
    try {
        font->bytes = paths::read_file(file);
    } catch (const fs::filesystem_error&) {
        return nullptr;
    }
    const auto* data = reinterpret_cast<const unsigned char*>(font->bytes.data());
    const int offset = font->bytes.size() > 12 ? stbtt_GetFontOffsetForIndex(data, 0) : -1;
    if (offset < 0 || !stbtt_InitFont(&font->info, data, offset)) return nullptr;
    stbtt_GetFontVMetrics(&font->info, &font->ascent, nullptr, nullptr);
    return font;
}

// Kept for good: a panel uses two or three. nullptr when it can't be used
const PanelFont* load_font(const fs::path& file) {
    static std::mutex mutex;
    static std::map<fs::path, std::unique_ptr<const PanelFont>> fonts;
    std::lock_guard lock(mutex);
    const auto [found, added] = fonts.try_emplace(file);
    if (added) found->second = read_font(file);
    return found->second.get();
}

// The first font with all the characters, else the one that lacks the fewest
const PanelFont* font_for(const std::string& text, const std::u32string& characters) {
    const PanelFont* best = nullptr;
    auto fewest = static_cast<std::ptrdiff_t>(PTRDIFF_MAX);
    for (const fs::path& file : font_files(text)) {
        const PanelFont* font = load_font(file);
        if (!font) continue;
        const auto missing = std::count_if(characters.begin(), characters.end(), [&](char32_t c) {
            return !is_space(c) && stbtt_FindGlyphIndex(&font->info, static_cast<int>(c)) == 0;
        });
        if (missing < fewest) {
            best = font;
            fewest = missing;
        }
        if (missing == 0) break;
    }
    return best;
}

}  // namespace

PanelText::PanelText(const std::string& text) {
    const std::u32string characters = decode(text);
    font_ = font_for(text, characters);
    lines_.emplace_back();
    if (!font_) return;
    const stbtt_fontinfo* info = &font_->info;
    int previous = 0;
    for (const char32_t c : characters) {
        if (c == '\n') {
            lines_.emplace_back();
            previous = 0;
            continue;
        }
        Line& line = lines_.back();
        const int glyph = stbtt_FindGlyphIndex(info, static_cast<int>(c));
        if (previous) line.advance += stbtt_GetGlyphKernAdvance(info, previous, glyph);
        int advance = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        stbtt_GetGlyphHMetrics(info, glyph, &advance, nullptr);
        if (stbtt_GetGlyphBox(info, glyph, &x0, &y0, &x1, &y1) && x1 > x0) {
            const bool first = line.glyphs.empty();
            line.ink.left = std::min(line.ink.left, line.advance + x0);
            line.ink.right = std::max(line.ink.right, line.advance + x1);
            line.ink.top = first ? y1 : std::max(line.ink.top, double(y1));
            line.ink.bottom = first ? y0 : std::min(line.ink.bottom, double(y0));
            line.glyphs.push_back({glyph, line.advance});
        }
        line.advance += advance;
        previous = glyph;
    }
    for (const Line& line : lines_) advance_ = std::max(advance_, line.advance);
}

double PanelText::scale(int font_size) const { return font_ ? stbtt_ScaleForMappingEmToPixels(&font_->info, static_cast<float>(font_size)) : 0; }

double PanelText::baseline(size_t line, int font_size) const {
    const double ascent = font_ ? std::ceil(font_->ascent * scale(font_size)) : 0;
    return ascent + static_cast<double>(line) * (ascent + kLineGap);
}

double PanelText::width(int font_size) const { return advance_ * scale(font_size); }

TextBox PanelText::box(int font_size) const {
    const double s = scale(font_size);
    TextBox out{0, baseline(0, font_size) - lines_[0].ink.top * s, advance_ * s, 0};
    for (size_t i = 0; i < lines_.size(); ++i) {
        const Line& line = lines_[i];
        const double left = (advance_ - line.advance) / 2 * s, base = baseline(i, font_size);
        out.left = std::min(out.left, left + line.ink.left * s);
        out.right = std::max(out.right, left + line.ink.right * s);
        out.top = std::min(out.top, base - line.ink.top * s);
        out.bottom = std::max(out.bottom, base - line.ink.bottom * s);
    }
    return out;
}

void PanelText::draw(cv::Mat& image, double x, double y, int font_size, const Pixel& color) const {
    if (!font_) return;
    const double s = scale(font_size);
    const auto scale_f = static_cast<float>(s);
    std::vector<unsigned char> coverage;
    for (size_t i = 0; i < lines_.size(); ++i) {
        const double left = x + (advance_ - lines_[i].advance) / 2 * s;
        const int base = static_cast<int>(std::lround(y + baseline(i, font_size)));
        for (const Glyph& glyph : lines_[i].glyphs) {
            const double pen = left + glyph.x * s, whole = std::floor(pen);
            const auto shift = static_cast<float>(pen - whole);
            int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            stbtt_GetGlyphBitmapBoxSubpixel(&font_->info, glyph.index, scale_f, scale_f, shift, 0, &x0, &y0, &x1, &y1);
            const int width = x1 - x0, height = y1 - y0;
            if (width <= 0 || height <= 0) continue;
            coverage.assign(static_cast<size_t>(width) * static_cast<size_t>(height), 0);
            stbtt_MakeGlyphBitmapSubpixel(&font_->info, coverage.data(), width, height, width, scale_f, scale_f, shift, 0, glyph.index);
            const cv::Point at(static_cast<int>(whole) + x0, base + y0);
            const cv::Rect seen = cv::Rect(at, cv::Size(width, height)) & cv::Rect(0, 0, image.cols, image.rows);
            for (int row = seen.y; row < seen.y + seen.height; ++row) {
                const unsigned char* from = coverage.data() + static_cast<ptrdiff_t>(row - at.y) * width - at.x;
                auto* to = image.ptr<Pixel>(row);
                for (int column = seen.x; column < seen.x + seen.width; ++column) mix(to[column], color, static_cast<float>(from[column]) / 255.0f);
            }
        }
    }
}

std::vector<fs::path> font_files(const std::string& text) {
    const std::u32string characters = decode(text);
    const auto any_in = [&](char32_t from, char32_t to) {
        return std::any_of(characters.begin(), characters.end(), [&](char32_t c) { return c >= from && c <= to; });
    };
    std::vector<fs::path> latin, wide;
    if constexpr (os::kIsWindows) {
        const std::string root = paths::env("SystemRoot");
        const fs::path fonts = paths::from_utf8(root.empty() ? "C:\\Windows" : root) / "Fonts";
        latin = {fonts / "segoeui.ttf"};
        wide = {fonts / "YuGothM.ttc", fonts / "meiryo.ttc", fonts / "msyh.ttc", fonts / "msgothic.ttc"};
        if (any_in(0xAC00, 0xD7A3)) wide.insert(wide.begin(), fonts / "malgun.ttf");  // Hangul: the Japanese fonts lack it
    } else if constexpr (os::kIsMac) {
        const fs::path fonts = "/System/Library/Fonts/Supplemental";
        latin = {fonts / "Arial.ttf"};
        wide = {fonts / "Arial Unicode.ttf"};
    } else {
        const fs::path fonts = "/usr/share/fonts";
        latin = {fonts / "truetype/dejavu/DejaVuSans.ttf", fonts / "TTF/DejaVuSans.ttf"};
        wide = {fonts / "opentype/noto/NotoSansCJK-Regular.ttc", fonts / "noto-cjk/NotoSansCJK-Regular.ttc",
                fonts / "google-noto-cjk/NotoSansCJK-Regular.ttc", fonts / "google-noto-sans-cjk-fonts/NotoSansCJK-Regular.ttc"};
    }
    latin.push_back(paths::overlay_dir() / "assets" / "OpenSans-Regular.ttf");
    std::vector<fs::path>& first = any_in(kWideFrom, 0x10FFFF) ? wide : latin;
    std::vector<fs::path>& second = &first == &wide ? latin : wide;
    first.insert(first.end(), second.begin(), second.end());
    std::error_code ec;
    first.erase(std::remove_if(first.begin(), first.end(), [&](const fs::path& file) { return !fs::is_regular_file(file, ec); }), first.end());
    return first;
}

cv::Size measure_text(const std::string& text, int font_size) {
    const TextBox box = PanelText(text).box(font_size);
    return {static_cast<int>(std::lround(box.right - box.left)), static_cast<int>(std::lround(box.bottom - box.top))};
}

FittedText fit_text(const std::string& text, int size, int max_width) {
    const PanelText shaped(text);
    while (size > 14 && shaped.width(size) > max_width) size -= 2;
    return {text, size};
}

std::vector<std::string> two_lines(const std::string& text) {
    // A line never starts with a long-vowel mark or a small kana
    constexpr std::u32string_view kNotFirst = U"ーァィゥェォッャュョぁぃぅぇぉっゃゅょ";
    const std::u32string characters = decode(text);
    std::vector<std::u32string> words(1);
    for (const char32_t c : characters) {
        if (!is_space(c)) {
            words.back().push_back(c);
        } else if (!words.back().empty()) {
            words.emplace_back();
        }
    }
    if (words.back().empty()) words.pop_back();

    std::vector<std::pair<std::u32string, std::u32string>> pairs;
    if (words.size() > 1) {
        const auto join = [&](size_t from, size_t to) {
            std::u32string line = words[from];
            for (size_t i = from + 1; i < to; ++i) line += U' ' + words[i];
            return line;
        };
        for (size_t i = 1; i < words.size(); ++i) pairs.emplace_back(join(0, i), join(i, words.size()));
    } else if (std::all_of(characters.begin(), characters.end(), [](char32_t c) { return c >= kWideFrom; })) {
        for (size_t i = 2; i + 1 < characters.size(); ++i) {
            if (kNotFirst.find(characters[i]) == std::u32string_view::npos) pairs.emplace_back(characters.substr(0, i), characters.substr(i));
        }
    }
    const auto unevenness = [](const auto& pair) { return std::abs(static_cast<int>(pair.first.size()) - static_cast<int>(pair.second.size())); };
    std::stable_sort(pairs.begin(), pairs.end(), [&](const auto& a, const auto& b) { return unevenness(a) < unevenness(b); });
    std::vector<std::string> out;
    for (const auto& [first, second] : pairs) out.push_back(encode(first) + "\n" + encode(second));
    return out;
}

FittedText wrap_text(const std::string& text, int size, int max_width, int max_height) {
    FittedText best = fit_text(text, size, max_width);
    if (best.size == size && PanelText(text).width(size) <= max_width) return best;
    for (const std::string& lines : two_lines(text)) {
        const PanelText shaped(lines);
        for (int line_size = size; line_size > best.size; line_size -= 2) {
            const TextBox box = shaped.box(line_size);
            if (box.right - box.left > max_width || box.bottom - box.top > max_height) continue;
            best = {lines, line_size};
            break;
        }
    }
    return best;
}

}  // namespace etvr::dashboard
