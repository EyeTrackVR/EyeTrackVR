// The mirror (setup wizard) and the optional crop and flips (Algorithm page, Advanced) of a camera's picture for NEXT
// (utils/next_view.py). Cutting and turning the picture itself is eye_frame in trackers/img_utils
// Boxes are x, y, w, h as fractions (0..1) of the picture
#pragma once
#include <array>
#include <optional>

#include "core/config.hpp"
#include "trackers/img_utils.hpp"

namespace etvr {

using CropBox = std::array<double, 4>;
inline constexpr double kMinCrop = 0.1;  // of the picture's width and height
inline constexpr CropBox kWholePicture = {0.0, 0.0, 1.0, 1.0};

// The box moved and sized to fit in the picture; nullopt for the whole picture or for values that are no box
std::optional<CropBox> clean_crop(const std::optional<CropBox>& crop);

// What NEXT's picture gets besides the rotation; nullopt when that is nothing, and for a Quest that sends no pictures.
// next_flip_h always applies, the crop and next_flip_v only while gui_next_crop_enabled is on
std::optional<NextView> next_view(const Settings& settings, const CameraConfig& camera);
// CameraConfig::rotation_angle after a quarter turn of the picture as seen, from any angle to the next multiple of 90. The
// angle counts counter-clockwise and the flips come after it, so a single one in effect turns it the other way
// (setup_wizard.next_rotation and its callers)
int next_rotation(int angle, bool clockwise, bool flip_h, bool flip_v);
// Back to the whole picture without flips. Call it inside ConfigStore::edit
void reset_view(CameraConfig& camera);

// A box on the camera's picture as a box on the picture as seen: turned (quarter: see quarter_turn), then flipped. And
// the other way round, from a box drawn on the picture as seen to the stored crop
CropBox crop_to_seen(const CropBox& box, int quarter, bool flip_h, bool flip_v);
CropBox crop_from_seen(const CropBox& box, int quarter, bool flip_h, bool flip_v);

}  // namespace etvr
