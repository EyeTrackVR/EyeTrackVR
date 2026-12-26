// Camera view for NEXT. Crop, turn and flip each eye's picture.
// (settings/modules/next_crop_module.py)
#pragma once
#include <cui/cui.h>

#include <array>
#include <cstdint>
#include <functional>
#include <opencv2/core.hpp>
#include <optional>
#include <string>
#include <tuple>

#include "core/config.hpp"
#include "core/eye.hpp"
#include "next/next_view.hpp"

namespace etvr {

// The crop box after a drag from start to now, all in fractions of the picture. An edge within the grip distance is pulled,
// inside a crop the box moves, anywhere else a new box is drawn
CropBox drag_box(const CropBox& box, cv::Point2d start, cv::Point2d now, double grip_x, double grip_y);

class CameraCropEditor {
public:
    static constexpr float kRefreshHz = 15;

    CameraCropEditor(ConfigStore& store, std::optional<EyeId> eye, float size = 160) : store_(store), eye_(eye), size_(size) {}
    // Takes the whole camera picture at most kRefreshHz times a second.
    void frame(cui_ctx* ctx, const Config& config, const std::function<cv::Mat()>& picture);
    void clear();

private:
    void cancel_drag();
    void refresh(const CameraConfig& camera, const std::string& mode, const cv::Mat& raw);
    void canvas(cui_ctx* ctx, const CameraConfig& camera);
    void buttons(cui_ctx* ctx, const CameraConfig& camera);
    void change(const std::function<void(CameraConfig&)>& change);

    ConfigStore& store_;
    std::optional<EyeId> eye_;
    float size_;
    double next_refresh_ = 0;
    cv::Mat picture_;
    uint64_t version_ = 0;
    // A different picture ends a drag.
    using Geometry = std::tuple<CaptureSource, std::string, int, int, int, bool, bool>;
    std::optional<Geometry> geometry_;
    bool held_ = false;
    std::optional<cv::Point2d> start_;
    CropBox before_{};
    std::optional<CropBox> box_;
};

class NextCropEditor {
public:
    // An eye's whole camera picture, only read. Empty: there is none now
    using PictureSource = std::function<cv::Mat(EyeId eye)>;

    // store must outlive this
    NextCropEditor(ConfigStore& store, PictureSource picture);

    void frame(cui_ctx* ctx);
    // When it goes out of view
    void cancel_drag();
    // The pictures are shown, so frame() wants to run at CameraCropEditor::kRefreshHz
    static bool live(const Settings& settings) { return settings.gui_next_crop_enabled; }

private:
    ConfigStore& store_;
    PictureSource picture_;
    CameraCropEditor left_{store_, EyeId::Left}, right_{store_, EyeId::Right};
};

}  // namespace etvr
