// Icons for buttons: CUI's font glyphs, plus four drawn ones for turning and flipping a picture (ui_icons.py)
#pragma once
#include <cui/cui.h>
#include <cui/cui_icons.h>

#include <filesystem>
#include <opencv2/core/mat.hpp>

namespace etvr::icons {

inline constexpr const char* kHome = CUI_ICON_HOUSE;
inline constexpr const char* kSettings = CUI_ICON_SETTINGS;
inline constexpr const char* kConfig = CUI_ICON_SLIDERS_HORIZONTAL;
inline constexpr const char* kFace = CUI_ICON_SMILE;
inline constexpr const char* kWarning = CUI_ICON_TRIANGLE_ALERT;

enum class Drawn { TurnLeft, TurnRight, FlipHorizontal, FlipVertical };
// Paints the icon in the middle of rect. Call while painting
void draw(cui_ctx* ctx, Drawn icon, cui_rect rect, float size, cui_color color);

// The app's logo on a rounded dark tile, size pixels square, RGBA
cv::Mat logo_tile(const std::filesystem::path& logo, int size, double padding = 0.14, double radius = 0.24);

}  // namespace etvr::icons
