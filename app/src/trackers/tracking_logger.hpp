// Per-frame CSV log for diagnosing gaze artifacts (TrackingLogger in utils/logging_utils.py)
#pragma once
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "core/clock.hpp"

namespace etvr {

struct TrackingLogRow {
    double t = 0;  // Unix time in seconds
    char eye = 'L';
    double cx = 0;  // pupil in pixels
    double cy = 0;
    double cal_x = 0;  // calibrated gaze
    double cal_y = 0;
    double out_x = 0;  // after flips, falloff and filter
    double out_y = 0;
    // Snap-hold was removed; its columns stay so the CSV format is unchanged
    bool snap = false;
    int hold_f = 0;
    double drift = 0;
    double kp_noise = 0;
    double velocity = 0;
    std::string latch;  // the latched eye's number, or empty
};

// On while a file named enable_tracking_log is in one of the folders. Each switch-on writes a new tracking-<time>.csv.
// Thread-safe
class TrackingLogger {
public:
    // log_directory: asked at each switch-on. clock: seconds, for the once-a-second look at the disk
    TrackingLogger(std::vector<std::filesystem::path> sentinel_directories, std::function<std::filesystem::path()> log_directory,
                   std::function<double()> clock = now_s);
    // The app's: looks beside the program and in the user data folder, writes to log::directory()
    static TrackingLogger& shared();

    // Whether a row would be written. Cheap enough for every frame
    bool active();
    // Does nothing while off
    void record(const TrackingLogRow& row);

private:
    std::vector<std::filesystem::path> sentinel_directories_;
    std::function<std::filesystem::path()> log_directory_;
    std::function<double()> clock_;
    std::mutex mutex_;
    double next_check_ = 0.0;
    std::filesystem::path file_path_;
    std::ofstream file_;  // open while on
    int unflushed_ = 0;
};

}  // namespace etvr
