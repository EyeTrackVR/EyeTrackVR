#include "next/next_view.hpp"

#include <algorithm>
#include <cmath>

#include "camera/quest_link.hpp"

namespace etvr {
namespace {

CropBox flip(const CropBox& box, bool flip_h, bool flip_v) {
    const auto [x, y, w, h] = box;
    return {flip_h ? 1 - x - w : x, flip_v ? 1 - y - h : y, w, h};
}

// The box after the picture is turned counter-clockwise
CropBox turn(const CropBox& box, int quarter) {
    const auto [x, y, w, h] = box;
    if (quarter == 90) return {y, 1 - x - w, h, w};
    if (quarter == 180) return {1 - x - w, 1 - y - h, w, h};
    if (quarter == 270) return {1 - y - h, x, h, w};
    return box;
}

int positive_angle(int angle) { return (angle % 360 + 360) % 360; }

}  // namespace

std::optional<CropBox> clean_crop(const std::optional<CropBox>& crop) {
    if (!crop || !std::all_of(crop->begin(), crop->end(), [](double v) { return std::isfinite(v); })) return std::nullopt;
    auto [x, y, w, h] = *crop;
    if (w <= 0 || h <= 0) return std::nullopt;
    w = std::clamp(w, kMinCrop, 1.0);
    h = std::clamp(h, kMinCrop, 1.0);
    x = std::clamp(x, 0.0, 1.0 - w);
    y = std::clamp(y, 0.0, 1.0 - h);
    const CropBox box{x, y, w, h};
    const bool whole = std::equal(box.begin(), box.end(), kWholePicture.begin(), [](double a, double b) { return std::abs(a - b) < 1e-3; });
    return whole ? std::nullopt : std::optional(box);
}

std::optional<NextView> next_view(const Settings& settings, const CameraConfig& camera) {
    if (!settings.gui_next_crop_enabled && !camera.next_flip_h) return std::nullopt;
    if (is_quest_source(camera.capture_source)) return std::nullopt;  // the headset sends model outputs, not pictures
    NextView view;
    view.flip_h = camera.next_flip_h;
    if (settings.gui_next_crop_enabled) {
        view.crop = clean_crop(camera.next_crop);
        view.flip_v = camera.next_flip_v;
    }
    return view == NextView{} ? std::nullopt : std::optional(view);
}

int next_rotation(int angle, bool clockwise, bool flip_h, bool flip_v) {
    // The angle counts counter-clockwise, so a clockwise turn lowers it
    const bool lower = clockwise != (flip_h != flip_v);
    const int degrees = positive_angle(angle);
    const int quarters = lower ? (degrees + 89) / 90 - 1 : degrees / 90 + 1;
    return positive_angle(quarters * 90);
}

void reset_view(CameraConfig& camera) {
    camera.next_crop.reset();
    camera.next_flip_h = camera.next_flip_v = false;
}

CropBox crop_to_seen(const CropBox& box, int quarter, bool flip_h, bool flip_v) {
    return flip(turn(box, positive_angle(quarter)), flip_h, flip_v);
}

CropBox crop_from_seen(const CropBox& box, int quarter, bool flip_h, bool flip_v) {
    return turn(flip(box, flip_h, flip_v), positive_angle(-quarter));
}

}  // namespace etvr
