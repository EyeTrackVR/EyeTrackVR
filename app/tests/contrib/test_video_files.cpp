// Recordings go to the user's folder, whose name can hold any letters
#include <filesystem>

#include <opencv2/videoio.hpp>
#include <opencv2/videoio/registry.hpp>

#include "core/paths.hpp"
#include "doctest.h"
#include "platform/os.hpp"
#include "platform/private_files.hpp"

using namespace etvr;

namespace {

// The Windows release brings FFmpeg as a library beside the program, which OpenCV finds by a name with its own version in it
bool has_ffmpeg_library() {
    std::error_code ec;
    for (const auto& entry : paths::fs::directory_iterator(paths::exe_dir(), ec)) {
        if (paths::to_utf8(entry.path().filename()).rfind("opencv_videoio_ffmpeg", 0) == 0) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("OpenCV takes the FFmpeg that comes with the app") {
    if (os::kIsWindows && has_ffmpeg_library()) CHECK(cv::videoio_registry::hasBackend(cv::CAP_FFMPEG));
}

TEST_CASE("videos can be written to and read from a folder with any letters") {
    const private_files::TempDir dir("etvr-video-");
    const paths::fs::path folder = dir.path() / paths::from_utf8("J\u00f6rg \u041c\u0430\u0440\u0438\u044f \u7530\u4e2d");
    paths::fs::create_directories(folder);
    const std::string file = paths::to_utf8(folder / "eye.avi");
    constexpr int kFrames = 5;
    {
        cv::VideoWriter writer(file, cv::VideoWriter::fourcc('M', 'J', 'P', 'G'), 30.0, {64, 48}, false);
        REQUIRE(writer.isOpened());
        for (int i = 0; i < kFrames; ++i) writer.write(cv::Mat(48, 64, CV_8UC1, cv::Scalar(40 * i)));
    }
    CHECK(paths::fs::exists(folder / "eye.avi"));
    cv::VideoCapture reader(file);
    REQUIRE(reader.isOpened());
    cv::Mat frame;
    int count = 0;
    while (reader.read(frame)) ++count;
    CHECK(count == kFrames);
}
