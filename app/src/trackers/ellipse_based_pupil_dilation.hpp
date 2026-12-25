// Pupil dilation from the size of the fitted pupil, against the range seen at each gaze position
// (ellipse_based_pupil_dilation.py). The range is kept in EBPD_LEFT.png / EBPD_RIGHT.png
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <optional>
#include <thread>
#include <vector>

#include <opencv2/core.hpp>

#include "core/clock.hpp"
#include "core/eye.hpp"
#include "core/paths.hpp"
#include "trackers/one_euro_filter.hpp"

namespace etvr {

// 32-bit counts, row by row. OpenCV has no unsigned 32-bit image
struct DilationMap {
    int rows = 0;
    int cols = 0;
    std::vector<uint32_t> data;

    uint32_t& at(int row, int col) { return data[static_cast<size_t>(row) * cols + col]; }
    uint32_t at(int row, int col) const { return data[static_cast<size_t>(row) * cols + col]; }
};
// The PNG layout, shared with the Python app: CV_16UC3 with the low half in channel 0 and the high half in channel 1
cv::Mat encode_dilation_map(const DilationMap& map);
DilationMap decode_dilation_map(const cv::Mat& image);

// One per eye, used on its tracking thread
class EllipseBasedPupilDilation {
public:
    // directory: where the PNG is kept. legacy_directory: read when directory has none (old builds used the working
    // directory). clock: seconds, for the pause between saves
    explicit EllipseBasedPupilDilation(EyeId eye, std::filesystem::path directory = paths::user_data_dir(),
                                       std::filesystem::path legacy_directory = {}, std::function<double()> clock = now_s);
    ~EllipseBasedPupilDilation();  // waits for a save in progress
    EllipseBasedPupilDilation(const EllipseBasedPupilDilation&) = delete;
    EllipseBasedPupilDilation& operator=(const EllipseBasedPupilDilation&) = delete;

    // The camera crop of the frames to come. The range starts over when it is not the one the stored range was made with
    void change_roi(int rotation_angle, int roi_x, int roi_y);

    // Dilation 0 (narrow) .. 1 (wide), filtered. w, h: axes of the pupil in pixels. x, y: its centre in the cropped frame.
    // filter_samples: frames the outlier filter looks back. output_samples: frames averaged, 0 for none.
    // Reads the PNG on the first call and writes it on a short-lived thread, at most every 15 s
    double intense(double w, double h, double x, double y, cv::Size frame, int filter_samples, int output_samples);

private:
    void load(cv::Size frame);
    // Reads the stored range. False when there is none that fits the frame and the ROI
    bool read_file(cv::Size map_size);
    void save();
    double filtered(double dilation);

    std::filesystem::path file_;
    std::filesystem::path legacy_file_;
    std::function<double()> clock_;
    std::thread save_thread_;
    std::atomic<bool> saving_ = false;
    std::optional<DilationMap> map_;  // one column wider than the frame: maxval_ and the ROI are stored in the last one
    std::optional<double> last_save_;
    double maxval_ = 0;
    std::array<int32_t, 3> map_roi_{};  // rotation, x, y
    std::array<int32_t, 3> now_roi_{};
    double prev_val_ = 0.5;
    std::deque<double> areas_;
    std::optional<double> p99_;  // 99th percentile of areas_ and the frames since it was computed
    int p99_age_ = 0;
    std::deque<double> averages_;
    OneEuroFilter filter_;
};

}  // namespace etvr
