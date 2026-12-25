// The "Camera crop (NEXT)" box of the Algorithm page's advanced settings: crop, turn and flip each eye's camera picture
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

class NextCropEditor {
public:
    static constexpr float kRefreshHz = 15;

    // An eye's whole camera picture, only read. Empty: there is none now
    using PictureSource = std::function<cv::Mat(EyeId eye)>;

    // store must outlive this
    NextCropEditor(ConfigStore& store, PictureSource picture);

    void frame(cui_ctx* ctx);
    // When it goes out of view
    void cancel_drag();
    // The pictures are shown, so frame() wants to run at kRefreshHz
    static bool live(const Settings& settings) { return settings.gui_next_crop_enabled; }

private:
    // What the picture depends on besides the camera. A change ends a drag: the pointer was on a different picture
    using Geometry = std::tuple<CaptureSource, std::string, int, int, int, bool, bool>;
    struct Eye {
        EyeId id;
        cv::Mat picture;  // as seen: turned and flipped, scaled to fit
        uint64_t version = 0;
        std::optional<Geometry> geometry;
        bool held = false;                 // the button went down on the canvas
        std::optional<cv::Point2d> start;  // of a drag
        CropBox before{};                  // the box at its start
        std::optional<CropBox> box;        // while dragging; else the stored crop is shown

        void cancel_drag();
    };

    void refresh(Eye& eye, const Config& config);
    void eye_column(cui_ctx* ctx, Eye& eye, const Config& config);
    void canvas(cui_ctx* ctx, Eye& eye, const CameraConfig& camera);
    void buttons(cui_ctx* ctx, const Eye& eye, const CameraConfig& camera);
    void change(EyeId eye, const std::function<void(CameraConfig&)>& change);

    ConfigStore& store_;
    PictureSource picture_;
    std::array<Eye, 2> eyes_{Eye{EyeId::Left}, Eye{EyeId::Right}};
    double next_refresh_ = 0;
};

}  // namespace etvr
