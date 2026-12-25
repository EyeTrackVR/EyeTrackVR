// Text of the dashboard panel, from the PC's own fonts (PIL's ImageFont in ovr/vr_dashboard.py). Only for vr_dashboard.cpp.
// Any thread
#pragma once
#include <algorithm>
#include <string>
#include <vector>

#include <opencv2/core/mat.hpp>
#include <opencv2/core/matx.hpp>

namespace etvr::dashboard {

using Pixel = cv::Vec4b;  // RGBA

// Replaces a pixel by coverage (0..1): the colour's own alpha goes into the picture too
inline void mix(Pixel& pixel, const Pixel& color, float coverage) {
    if (coverage <= 0) return;
    if (coverage >= 1) {
        pixel = color;
        return;
    }
    const float under = static_cast<float>(pixel[3]) * (1 - coverage), over = static_cast<float>(color[3]) * coverage, alpha = under + over;
    if (alpha <= 0) return;
    for (int i = 0; i < 3; ++i) {
        pixel[i] = static_cast<uchar>((static_cast<float>(pixel[i]) * under + static_cast<float>(color[i]) * over) / alpha + 0.5f);
    }
    pixel[3] = static_cast<uchar>(alpha + 0.5f);
}

struct TextBox {
    double left = 0, top = 0, right = 0, bottom = 0;
};

struct PanelFont;

// A text of one or more lines, centred on each other, in the font that suits it. Positions are from the top left of the first
// line, at the font's ascender
class PanelText {
public:
    explicit PanelText(const std::string& text);

    // The longest line, as the pen moves
    double width(int font_size) const;
    // What is drawn, and at least width()
    TextBox box(int font_size) const;
    // Onto CV_8UC4, clipped to it
    void draw(cv::Mat& image, double x, double y, int font_size, const Pixel& color) const;

private:
    struct Glyph {
        int index = 0;
        double x = 0;
    };
    struct Line {
        std::vector<Glyph> glyphs;
        double advance = 0;
        TextBox ink;  // y up from the baseline: top is the highest
    };
    // Font units to pixels
    double scale(int font_size) const;
    double baseline(size_t line, int font_size) const;

    const PanelFont* font_ = nullptr;  // nullptr: no font on this PC
    std::vector<Line> lines_;
    double advance_ = 0;
};

}  // namespace etvr::dashboard
