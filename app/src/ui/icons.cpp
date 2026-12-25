#include "ui/icons.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "core/paths.hpp"
#include "ui/theme.hpp"

namespace etvr::icons {

namespace {

constexpr float kPi = 3.14159265f;

void draw_turn(cui_ctx* ctx, cui_vec2 centre, float side, bool left, cui_color color) {
    // Clockwise from the right to just past the top, then the arrow's head
    const float stroke = std::max(1.0f, side * 0.09f), radius = side * 0.33f, head = side * 0.2f, end = 285.0f / 180.0f * kPi;
    const float mirror = left ? -1.0f : 1.0f;
    const auto at = [&](float r, float ahead) {
        return cui_vec2{centre.x + mirror * (r * std::cos(end) - ahead * std::sin(end)), centre.y + r * std::sin(end) + ahead * std::cos(end)};
    };
    std::array<cui_vec2, 33> arc;
    for (size_t i = 0; i < arc.size(); i++) {
        const float angle = end * static_cast<float>(i) / static_cast<float>(arc.size() - 1);
        arc[i] = {centre.x + mirror * radius * std::cos(angle), centre.y + radius * std::sin(angle)};
    }
    cui_draw_polyline(ctx, arc.data(), static_cast<int>(arc.size()), stroke, color, false);
    const cui_vec2 tip[3] = {at(radius - head, 0), at(radius + head, 0), at(radius, head * 1.3f)};
    cui_draw_polygon(ctx, tip, 3, color);
}

void draw_flip(cui_ctx* ctx, cui_vec2 centre, float side, bool vertical, cui_color color) {
    // A mirror line between a filled triangle and its outlined image
    const float thin = std::max(1.0f, side * 0.06f);
    const auto at = [&](float across, float along) {
        return vertical ? cui_vec2{centre.x + along * side, centre.y - across * side}
                        : cui_vec2{centre.x + across * side, centre.y + along * side};
    };
    cui_draw_line(ctx, at(0, -0.42f), at(0, 0.42f), thin, color);
    const cui_vec2 filled[3] = {at(-0.14f, -0.28f), at(-0.14f, 0.28f), at(-0.44f, 0.28f)};
    cui_draw_polygon(ctx, filled, 3, color);
    const cui_vec2 outline[3] = {at(0.14f, -0.28f), at(0.14f, 0.28f), at(0.44f, 0.28f)};
    cui_draw_polyline(ctx, outline, 3, thin, color, true);
}

}  // namespace

void draw(cui_ctx* ctx, Drawn icon, cui_rect rect, float size, cui_color color) {
    const cui_vec2 centre{rect.x + rect.w / 2, rect.y + rect.h / 2};
    if (icon == Drawn::TurnLeft || icon == Drawn::TurnRight)
        draw_turn(ctx, centre, size, icon == Drawn::TurnLeft, color);
    else
        draw_flip(ctx, centre, size, icon == Drawn::FlipVertical, color);
}

cv::Mat logo_tile(const std::filesystem::path& logo, int size, double padding, double radius) {
    // Drawn large, then downsampled: smooth corners and edges
    const int big = size * 4, corner = static_cast<int>(std::lround(big * radius));
    cv::Mat shape = cv::Mat::zeros(big, big, CV_8U);
    cv::rectangle(shape, {corner, 0}, {big - 1 - corner, big - 1}, 255, cv::FILLED);
    cv::rectangle(shape, {0, corner}, {big - 1, big - 1 - corner}, 255, cv::FILLED);
    for (const cv::Point& c : {cv::Point(corner, corner), cv::Point(big - 1 - corner, corner), cv::Point(corner, big - 1 - corner),
                               cv::Point(big - 1 - corner, big - 1 - corner)})
        cv::circle(shape, c, corner, 255, cv::FILLED);

    const cui_color dark = theme::palette(false).bg;
    const std::string bytes = paths::read_file(logo);
    cv::Mat picture = cv::imdecode(cv::Mat(1, static_cast<int>(bytes.size()), CV_8U, const_cast<char*>(bytes.data())), cv::IMREAD_COLOR);
    const int inner = big - 2 * static_cast<int>(std::lround(big * padding));
    if (!picture.empty()) {
        cv::cvtColor(picture, picture, cv::COLOR_BGR2RGB);
        cv::resize(picture, picture, {inner, inner}, 0, 0, inner < picture.cols ? cv::INTER_AREA : cv::INTER_CUBIC);
    }
    cv::Mat out(size, size, CV_8UC4);
    // A few lines at a time: the whole tile at this size takes 100 MB
    const cv::Range across((big - inner) / 2, (big - inner) / 2 + inner);
    cv::Mat tile, weight, a, b, rgba;
    for (int line = 0, lines; line < size; line += lines) {
        lines = std::min(16, size - line);
        const int top = line * 4, bottom = (line + lines) * 4;
        tile.create(bottom - top, big, CV_8UC3);
        tile.setTo(cv::Scalar(dark.r, dark.g, dark.b));
        const cv::Range down(std::max(top, across.start), std::min(bottom, across.end));
        if (!picture.empty() && down.start < down.end) {
            // The logo's square is black: its pixels count by their brightness
            const cv::Mat part = picture.rowRange(down - across.start);
            cv::Mat place = tile(down - top, across);
            cv::cvtColor(part, weight, cv::COLOR_RGB2GRAY);
            cv::cvtColor(weight, weight, cv::COLOR_GRAY2RGB);
            cv::multiply(part, weight, a, 1.0 / 255, CV_32F);
            cv::multiply(place, cv::Scalar::all(255) - weight, b, 1.0 / 255, CV_32F);
            cv::Mat(a + b).convertTo(place, CV_8U);
        }
        rgba.create(tile.size(), CV_8UC4);
        const cv::Mat from[] = {tile, shape.rowRange(top, bottom)};
        cv::mixChannels(from, 2, &rgba, 1, std::array{0, 0, 1, 1, 2, 2, 3, 3}.data(), 4);
        cv::Mat to = out.rowRange(line, line + lines);
        cv::resize(rgba, to, to.size(), 0, 0, cv::INTER_AREA);
    }
    return out;
}

}  // namespace etvr::icons
