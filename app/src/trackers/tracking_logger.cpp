#include "trackers/tracking_logger.hpp"

#include <fmt/format.h>

#include <ctime>
#include <exception>
#include <ios>
#include <iterator>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "core/log.hpp"
#include "core/paths.hpp"

namespace etvr {
namespace {

const log::Logger logger("logging_utils");

constexpr const char* kSentinel = "enable_tracking_log";
constexpr double kCheckIntervalS = 1.0;
constexpr int kFlushRows = 60;

std::string file_name() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    return fmt::format("tracking-{:04}{:02}{:02}-{:02}{:02}{:02}.csv", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                       local.tm_hour, local.tm_min, local.tm_sec);
}

}  // namespace

TrackingLogger::TrackingLogger(std::vector<std::filesystem::path> sentinel_directories,
                               std::function<std::filesystem::path()> log_directory, std::function<double()> clock)
    : sentinel_directories_(std::move(sentinel_directories)), log_directory_(std::move(log_directory)), clock_(std::move(clock)) {}

TrackingLogger& TrackingLogger::shared() {
    static TrackingLogger instance({paths::exe_dir(), paths::user_data_dir()}, log::directory);
    return instance;
}

bool TrackingLogger::active() {
    std::lock_guard lock(mutex_);
    const double now = clock_();
    if (now < next_check_) return file_.is_open();
    next_check_ = now + kCheckIntervalS;

    bool wanted = false;
    std::error_code ec;
    for (const auto& directory : sentinel_directories_) wanted = wanted || std::filesystem::exists(directory / kSentinel, ec);
    if (wanted && !file_.is_open()) {
        try {
            file_path_ = log_directory_() / file_name();
            file_.clear();
            file_.open(file_path_, std::ios::binary | std::ios::trunc);
            if (!file_) throw std::runtime_error("cannot write " + paths::to_utf8(file_path_));
            file_ << "t,eye,cx,cy,cal_x,cal_y,out_x,out_y,snap,hold_f,drift,kp_noise,velocity,latch\r\n";
            unflushed_ = 0;
            logger.info("Tracking CSV logger active: {}", paths::to_utf8(file_path_));
        } catch (const std::exception& e) {
            logger.warning("Tracking CSV logger failed to start: {}", e.what());
        }
    } else if (!wanted && file_.is_open()) {
        file_.close();
        logger.info("Tracking CSV logger stopped: {}", paths::to_utf8(file_path_));
    }
    return file_.is_open();
}

void TrackingLogger::record(const TrackingLogRow& row) {
    fmt::memory_buffer line;
    fmt::format_to(std::back_inserter(line), "{:.4f},{},{:.2f},{:.2f},{:.4f},{:.4f},{:.4f},{:.4f},{},{},{:.3f},{:.4f},{:.4f},{}\r\n", row.t,
                   row.eye, row.cx, row.cy, row.cal_x, row.cal_y, row.out_x, row.out_y, row.snap ? 1 : 0, row.hold_f, row.drift,
                   row.kp_noise, row.velocity, row.latch);
    std::lock_guard lock(mutex_);
    if (!file_.is_open()) return;
    file_.write(line.data(), static_cast<std::streamsize>(line.size()));
    if (++unflushed_ >= kFlushRows) {
        file_.flush();
        unflushed_ = 0;
    }
}

}  // namespace etvr
