#include "trackers/ellipse_based_pupil_dilation.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <numbers>
#include <numeric>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#include <opencv2/imgcodecs.hpp>

#include "core/log.hpp"
#include "trackers/stats.hpp"

namespace etvr {
namespace {

const log::Logger logger("ellipse_based_pupil_dilation");

// The percentile reads the whole window (up to calibration seconds x fps): a long one is only refreshed now and then
constexpr size_t kPercentileExactBelow = 64;
constexpr int kPercentileRefreshFrames = 10;
constexpr uint32_t kAreaDrift = 5;
constexpr double kMaxvalDrift = 5;
constexpr double kSaveIntervalS = 15;

// A size as stored in the map: cut to a whole number. A tiny pupil can bring maxval_ below 0, which counts as not seen
uint32_t to_count(double value) { return static_cast<uint32_t>(std::clamp(value, 0.0, 4294967295.0)); }

OneEuroFilter output_filter(double t) {
    OneEuroOptions options;
    options.min_cutoff = 0.00001;
    options.beta = 0.05;
    return OneEuroFilter({1.0}, options, t);
}

// Without cv::imwrite, which can't open a path with special characters on Windows
void write_image(const std::filesystem::path& file, const DilationMap& map) {
    try {
        std::vector<uchar> png;
        if (!cv::imencode(".png", encode_dilation_map(map), png)) throw std::runtime_error("PNG encoding failed");
        paths::atomic_write(file, {reinterpret_cast<const char*>(png.data()), png.size()});
    } catch (const std::exception& e) {
        logger.warning("Could not save dilation calibration to {}: {}", paths::to_utf8(file), e.what());
    }
}

}  // namespace

cv::Mat encode_dilation_map(const DilationMap& map) {
    cv::Mat image(map.rows, map.cols, CV_16UC3);
    for (int row = 0; row < map.rows; ++row) {
        auto* out = image.ptr<cv::Vec3w>(row);
        for (int col = 0; col < map.cols; ++col) {
            const uint32_t value = map.at(row, col);
            out[col] = {static_cast<uint16_t>(value & 0xFFFF), static_cast<uint16_t>(value >> 16), 0};
        }
    }
    return image;
}

DilationMap decode_dilation_map(const cv::Mat& image) {
    CV_Assert(image.type() == CV_16UC3);
    DilationMap map{image.rows, image.cols, std::vector<uint32_t>(image.total())};
    for (int row = 0; row < map.rows; ++row) {
        const auto* in = image.ptr<cv::Vec3w>(row);
        for (int col = 0; col < map.cols; ++col) map.at(row, col) = in[col][0] | static_cast<uint32_t>(in[col][1]) << 16;
    }
    return map;
}

EllipseBasedPupilDilation::EllipseBasedPupilDilation(EyeId eye, std::filesystem::path directory, std::filesystem::path legacy_directory,
                                                     std::function<double()> clock)
    : file_(std::move(directory)), legacy_file_(std::move(legacy_directory)), clock_(std::move(clock)), filter_(output_filter(clock_())) {
    const char* name = eye == EyeId::Left ? "EBPD_LEFT.png" : "EBPD_RIGHT.png";
    file_ /= name;
    legacy_file_ /= name;
}

EllipseBasedPupilDilation::~EllipseBasedPupilDilation() {
    if (save_thread_.joinable()) save_thread_.join();
}

void EllipseBasedPupilDilation::change_roi(int rotation_angle, int roi_x, int roi_y) { now_roi_ = {rotation_angle, roi_x, roi_y}; }

bool EllipseBasedPupilDilation::read_file(cv::Size map_size) {
    logger.info("Loading data for pupil dilation: {}", paths::to_utf8(file_));
    std::error_code ec;
    const bool use_legacy = !std::filesystem::is_regular_file(file_, ec) && std::filesystem::is_regular_file(legacy_file_, ec);
    const std::filesystem::path& source = use_legacy ? legacy_file_ : file_;
    if (!std::filesystem::is_regular_file(source, ec)) {
        logger.info("Dilation calibration file does not exist: {}", paths::to_utf8(file_));
        return false;
    }
    try {
        const std::string png = paths::read_file(source);
        const cv::Mat bytes(1, static_cast<int>(png.size()), CV_8U, const_cast<char*>(png.data()));
        const cv::Mat image = png.empty() ? cv::Mat() : cv::imdecode(bytes, cv::IMREAD_UNCHANGED);
        if (image.type() != CV_16UC3 || image.size() != map_size) {
            logger.warning("Dilation calibration size mismatch or unreadable image ({}).", paths::to_utf8(file_));
            return false;
        }
        DilationMap map = decode_dilation_map(image);
        for (int i = 0; i < 3 && i + 1 < map.rows; ++i) {
            if (static_cast<int32_t>(map.at(i + 1, map.cols - 1)) != now_roi_[static_cast<size_t>(i)]) return false;
        }
        maxval_ = map.at(0, map.cols - 1);
        map_ = std::move(map);
        return true;
    } catch (const std::exception& e) {
        logger.error("File read error for dilation calibration {}: {}", paths::to_utf8(file_), e.what());
        return false;
    }
}

void EllipseBasedPupilDilation::load(cv::Size frame) {
    const cv::Size map_size(frame.width + 1, frame.height);
    if (map_) {
        if (cv::Size(map_->cols, map_->rows) == map_size && map_roi_ == now_roi_) return;
        logger.info("Dilation calibration frame size changed; resetting data.");
    } else if (read_file(map_size)) {
        map_roi_ = now_roi_;
        return;
    }
    logger.info("Initialise data for dilation (shape=({}, {})).", map_size.height, map_size.width);
    map_ = DilationMap{map_size.height, map_size.width, std::vector<uint32_t>(static_cast<size_t>(map_size.area()))};
    maxval_ = 0;
    map_roi_ = now_roi_;
}

void EllipseBasedPupilDilation::save() {
    map_->at(0, map_->cols - 1) = to_count(maxval_);
    for (int i = 0; i < 3 && i + 1 < map_->rows; ++i) {
        map_->at(i + 1, map_->cols - 1) = static_cast<uint32_t>(now_roi_[static_cast<size_t>(i)]);
    }
    // PNG encoding takes milliseconds: not on the tracking thread
    if (saving_.exchange(true)) return;
    if (save_thread_.joinable()) save_thread_.join();
    save_thread_ = std::thread([this, map = *map_] {
        log::set_thread_name("EBPD save");
        write_image(file_, map);
        saving_ = false;
    });
}

double EllipseBasedPupilDilation::filtered(double dilation) {
    filter_.filter({&dilation, 1}, clock_());
    return dilation;
}

double EllipseBasedPupilDilation::intense(double w, double h, double x, double y, cv::Size frame, int filter_samples, int output_samples) {
    load(frame);
    if (!last_save_) last_save_ = clock_();
    const bool usable = std::isfinite(w) && std::isfinite(h) && std::isfinite(x) && std::isfinite(y) && x > -1 && y > -1;
    if (!usable || frame.empty()) return prev_val_;
    const int column = static_cast<int>(std::min(x, static_cast<double>(frame.width)));
    const int row = static_cast<int>(std::min(y, static_cast<double>(frame.height)));
    const bool outside = column >= frame.width || row >= frame.height;

    double area = std::numbers::pi * (w / 2) * (h / 2);
    areas_.push_back(area);
    while (areas_.size() > static_cast<size_t>(std::max(filter_samples, 1))) areas_.pop_front();
    ++p99_age_;
    if (!p99_ || areas_.size() < kPercentileExactBelow || p99_age_ >= kPercentileRefreshFrames) {
        p99_ = percentile({areas_.begin(), areas_.end()}, 99);
        p99_age_ = 0;
    }
    if (area >= *p99_) area = maxval_;  // abnormally large

    // The smallest pupil seen at this position. It drifts up, so that it follows the light
    uint32_t& smallest = map_->at(std::min(row, frame.height - 1), std::min(column, frame.width - 1));
    const uint32_t before = outside ? 0 : smallest;
    if (before == 0 || area < before) smallest = to_count(area);
    else smallest = std::max(before + kAreaDrift, 1u);

    // The largest one anywhere, drifting down
    if (maxval_ == 0) maxval_ = area;
    else if (area > maxval_) maxval_ = area - kMaxvalDrift;
    else maxval_ = std::max(maxval_ - kMaxvalDrift, 1.0);

    double dilation = prev_val_;  // for a position seen the first time
    if (before != 0) {
        const double range = maxval_ - smallest;
        dilation = range != 0 ? 1 - (area - smallest) / range : 0.5;
        if (output_samples > 0) {
            const bool full = averages_.size() >= static_cast<size_t>(output_samples);
            if (full) averages_.pop_front();
            averages_.push_back(dilation);
            if (full) dilation = std::accumulate(averages_.begin(), averages_.end(), 0.0) / static_cast<double>(averages_.size());
        }
        dilation = std::clamp(dilation, 0.0, 1.0);
    }

    if (const double now = clock_(); now - *last_save_ > kSaveIntervalS) {
        save();
        last_save_ = now;
    }
    prev_val_ = dilation;
    return filtered(dilation);
}

}  // namespace etvr
