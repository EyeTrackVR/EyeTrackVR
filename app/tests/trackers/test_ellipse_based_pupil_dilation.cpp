#include <cmath>
#include <optional>

#include <opencv2/imgcodecs.hpp>

#include "golden_images.hpp"
#include "platform/private_files.hpp"
#include "support.hpp"
#include "trackers/ellipse_based_pupil_dilation.hpp"

using namespace etvr;
namespace fs = std::filesystem;

namespace {

const cv::Size kFrame{30, 20};

// A stored range for kFrame, made with a ROI at (3, 4) and no rotation
void write_map(const fs::path& directory, uint32_t smallest) {
    DilationMap map{kFrame.height, kFrame.width + 1, std::vector<uint32_t>(static_cast<size_t>((kFrame.width + 1) * kFrame.height))};
    map.at(10, 10) = smallest;
    map.at(0, kFrame.width) = 1000;  // the largest pupil
    map.at(2, kFrame.width) = 3;
    map.at(3, kFrame.width) = 4;
    std::vector<uchar> png;
    REQUIRE(cv::imencode(".png", encode_dilation_map(map), png));
    paths::atomic_write(directory / "EBPD_LEFT.png", {reinterpret_cast<const char*>(png.data()), png.size()});
}

// One frame of a new tracker: 0.5 when the position is new, else read against the stored range
double first_output(const fs::path& directory, const fs::path& legacy, int roi_x) {
    double now = 0;
    EllipseBasedPupilDilation tracker(EyeId::Left, directory, legacy, [&] { return now; });
    tracker.change_roi(0, roi_x, 4);
    now = 1e6;  // the output filter lets everything through
    return tracker.intense(20, 20, 10, 10, kFrame, 100, 0);
}

}  // namespace

TEST_CASE("32-bit counts survive the 16-bit PNG, in Python's channel order") {
    const DilationMap map{1, 6, {0, 1, 0xFFFF, 0x10000, 0xFFFFFFFF, 123456789}};
    const cv::Mat image = encode_dilation_map(map);
    CHECK(image.at<cv::Vec3w>(0, 5) == cv::Vec3w(123456789 & 0xFFFF, 123456789 >> 16, 0));
    CHECK(decode_dilation_map(image).data == map.data);
}

TEST_CASE("dilation equals Python's frame by frame") {
    const auto golden = golden_json("trackers/dilation.json");
    private_files::TempDir dir{"etvr-trackers-"};
    double now = golden["start"];
    EllipseBasedPupilDilation tracker(EyeId::Left, dir.path(), dir.path(), [&] { return now; });
    int frame = 0;
    for (const auto& row : golden["rows"]) {
        CAPTURE(frame);
        now += 1 / 90.0;
        if (frame++ == 500) tracker.change_roi(0, 3, 0);
        const double out = tracker.intense(row[0], row[1], row[2], row[3], {32, 24}, 200, row[4]);
        CHECK(std::abs(out - row[5].get<double>()) < 1e-9);
    }
}

TEST_CASE("the stored range is used again only for the same crop, from the old folder too") {
    private_files::TempDir dir{"etvr-trackers-"}, legacy{"etvr-trackers-"};
    const double fresh = first_output(dir.path(), legacy.path(), 3);
    CHECK(fresh == doctest::Approx(0.5).epsilon(0.02));
    write_map(legacy.path(), 100);
    const double stored = first_output(dir.path(), legacy.path(), 3);
    CHECK(std::abs(stored - fresh) > 0.1);
    CHECK(first_output(dir.path(), legacy.path(), 9) == doctest::Approx(fresh));
    paths::atomic_write(dir.path() / "EBPD_LEFT.png", "not a picture");
    CHECK(first_output(dir.path(), legacy.path(), 3) == doctest::Approx(fresh));
}

TEST_CASE("the range is saved every 15 seconds with its crop and largest pupil") {
    private_files::TempDir dir{"etvr-trackers-"};
    const fs::path file = dir.path() / "EBPD_RIGHT.png";
    {
        double now = 0;
        EllipseBasedPupilDilation tracker(EyeId::Right, dir.path(), {}, [&] { return now; });
        tracker.change_roi(-90, 7, 8);
        for (int i = 0; i < 16; ++i, ++now) tracker.intense(10 - i * 0.1, 10, 5, 6, kFrame, 100, 0);
        CHECK_FALSE(fs::exists(file));
        tracker.intense(8, 10, 5, 6, kFrame, 100, 0);
    }  // waits for the writer
    const DilationMap map = decode_dilation_map(cv::imread(file.string(), cv::IMREAD_UNCHANGED));
    REQUIRE(map.rows == 20);
    REQUIRE(map.cols == 31);
    CHECK(map.at(0, 30) > 0);
    CHECK(static_cast<int32_t>(map.at(1, 30)) == -90);
    CHECK(map.at(2, 30) == 7);
    CHECK(map.at(3, 30) == 8);
    CHECK(map.at(6, 5) == 62);  // pi * 4 * 5
}

TEST_CASE("a pupil centre outside the frame does no harm") {
    private_files::TempDir dir{"etvr-trackers-"};
    EllipseBasedPupilDilation tracker(EyeId::Left, dir.path(), dir.path());
    CHECK(tracker.intense(20, 20, -5, 5, kFrame, 100, 0) == 0.5);
    CHECK(tracker.intense(20, 20, std::nan(""), 5, kFrame, 100, 0) == 0.5);
    const double out = tracker.intense(20, 20, 1e12, 500, kFrame, 100, 0);
    CHECK(out >= 0);
    CHECK(out <= 1);
}
