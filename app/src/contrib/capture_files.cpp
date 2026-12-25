#include "contrib/capture_files.hpp"

#include <exception>
#include <system_error>

#include <opencv2/videoio.hpp>

#include "contrib/round3.hpp"
#include "core/log.hpp"
#include "next/smartcal_math.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/zip.hpp"

namespace etvr::contrib {
namespace {

namespace fs = paths::fs;
const log::Logger logger("data_collection");

bool ends_with(const fs::path& path, std::string_view suffix) {
    const std::string name = paths::to_utf8(path.filename());
    return name.size() >= suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// Links are followed: the page keeps resolved paths
bool is_app_capture(const fs::path& path) {
    const fs::path real = fs::weakly_canonical(fs::absolute(path));
    std::error_code ec;
    return ends_with(real, kCaptureZipSuffix) && fs::equivalent(real.parent_path(), capture_dir(), ec);
}

}  // namespace

fs::path capture_dir() {
    const fs::path path = fs::absolute(paths::user_data_dir() / "captures").lexically_normal();
    fs::create_directories(path);
    try {
        private_files::restrict_access(path, true);
    } catch (const fs::filesystem_error& e) {
        logger.warning("Could not restrict access to {}: {}", paths::to_utf8(path), e.what());
    }
    return path;
}

void discard_capture(const fs::path& zip) {
    if (zip.empty()) return;
    try {
        if (is_app_capture(zip) && fs::remove(zip)) logger.info("Deleted the plaintext recording {}", paths::to_utf8(zip));
    } catch (const std::exception& e) {
        logger.warning("Could not delete the recording {}: {}", paths::to_utf8(zip), e.what());
    }
}

void sweep_captures() {
    try {
        std::vector<fs::path> left;
        for (const auto& entry : fs::directory_iterator(capture_dir())) left.push_back(entry.path());
        for (const fs::path& path : left) {
            std::error_code ec;
            if (ends_with(path, kCaptureZipSuffix)) discard_capture(path);
            else if (ends_with(path, kCaptureFolderSuffix) && fs::is_directory(path, ec)) fs::remove_all(path, ec);
        }
    } catch (const std::exception& e) {
        logger.debug("Could not look for old recordings: {}", e.what());
    }
}

fs::path zip_output(std::string_view seed, const fs::path& output_dir) {
    const fs::path zip_name = output_dir.parent_path() / fmt::format("{}_{}{}", kDataCollectionVersion, seed, kCaptureZipSuffix);
    try {
        zip::Writer zip(zip_name);
        const std::string folder = paths::to_utf8(output_dir.filename());
        for (const auto& entry : fs::recursive_directory_iterator(output_dir)) {
            if (!entry.is_regular_file()) continue;
            const std::string name = paths::to_utf8(entry.path().lexically_relative(output_dir).generic_u8string());
            zip.add_file(folder + "/" + name, entry.path());
        }
        zip.finish();
    } catch (...) {
        std::error_code ec;
        fs::remove(zip_name, ec);
        throw;
    }
    return zip_name;
}

void write_manifest(const fs::path& output_dir, const nlohmann::json& manifest) {
    paths::atomic_write(output_dir / "capture_manifest.json", manifest.dump(2));
}

std::optional<nlohmann::json> overlay_gaze_range(std::string_view overlay_log) {
    const auto range = smartcal::parse_overlay_gaze_range(overlay_log);
    if (!range) return std::nullopt;
    return nlohmann::json{{"yaw", round3(range->yaw)},
                          {"top", round3(range->top)},
                          {"bottom", round3(range->bottom)},
                          {"centre", round3(range->centre)}};
}

std::vector<VideoCodec> video_codecs(bool windows, bool arm64) {
    if (windows) return {{"XVID", "avi"}, {"avc1", "mp4"}, {"DIVX", "avi"}, {"MJPG", "avi"}};
    // OpenCV's aarch64 FFmpeg maps H.264 to the V4L2 hardware encoder (h264_v4l2m2m)
    if (arm64) return {{"XVID", "avi"}, {"MJPG", "avi"}};
    return {{"avc1", "mp4"}, {"H264", "mp4"}, {"XVID", "avi"}, {"MJPG", "avi"}};
}

VideoCodec find_video_codec() {
    for (const VideoCodec& codec : video_codecs(os::kIsWindows, os::is_arm64())) {
        try {
            // Where the recording will go: the working directory may be the read-only install folder
            const fs::path probe = capture_dir() / fmt::format("_tmp_test_{}.{}", codec.fourcc, codec.container);
            bool ok = false;
            {
                const char* c = codec.fourcc.c_str();
                const cv::VideoWriter writer(paths::to_utf8(probe), cv::VideoWriter::fourcc(c[0], c[1], c[2], c[3]), 30.0,
                                             cv::Size(240, 240), false);
                ok = writer.isOpened();
            }
            std::error_code ec;
            fs::remove(probe, ec);
            if (ok) return codec;
        } catch (const std::exception& e) {
            logger.debug("Codec probe failed for {}: {}", codec.fourcc, e.what());
        }
    }
    return {"MJPG", "avi"};
}

}  // namespace etvr::contrib
