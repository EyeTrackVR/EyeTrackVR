#include <algorithm>
#include <fstream>
#include <vector>

#include "core/paths.hpp"
#include "doctest.h"
#include "platform/private_files.hpp"
#include "trackers/tracking_logger.hpp"

using namespace etvr;
namespace fs = std::filesystem;

namespace {

std::vector<fs::path> logs(const fs::path& directory) {
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(directory)) files.push_back(entry.path());
    return files;
}

}  // namespace

TEST_CASE("the tracking log is on while its marker file is there") {
    private_files::TempDir marks{"etvr-trackers-"}, user{"etvr-trackers-"}, out{"etvr-trackers-"};
    double now = 0;
    TrackingLogger logger({marks.path(), user.path()}, [&] { return out.path(); }, [&] { return now; });
    TrackingLogRow row;
    CHECK_FALSE(logger.active());
    logger.record(row);
    CHECK(logs(out.path()).empty());

    std::ofstream(user.path() / "enable_tracking_log").flush();
    CHECK_FALSE(logger.active());  // looks once a second
    now = 1.5;
    REQUIRE(logger.active());
    row.t = 1700000000.12345;
    row.eye = 'R';
    row.cx = 101.456;
    row.cy = 80;
    row.cal_x = -0.12345;
    row.cal_y = 0.5;
    row.out_x = 0.25;
    row.out_y = -1;
    row.kp_noise = 0.01;
    row.velocity = 3.14159;
    logger.record(row);
    row.eye = 'L';
    row.latch = "1";
    logger.record(row);

    fs::remove(user.path() / "enable_tracking_log");
    now = 3;
    CHECK_FALSE(logger.active());
    logger.record(row);
    const auto files = logs(out.path());
    REQUIRE(files.size() == 1);
    CHECK(files[0].filename().string().starts_with("tracking-"));
    CHECK(files[0].extension() == ".csv");
    // The bytes Python's csv module writes
    CHECK(paths::read_file(files[0]) ==
          "t,eye,cx,cy,cal_x,cal_y,out_x,out_y,snap,hold_f,drift,kp_noise,velocity,latch\r\n"
          "1700000000.1235,R,101.46,80.00,-0.1235,0.5000,0.2500,-1.0000,0,0,0.000,0.0100,3.1416,\r\n"
          "1700000000.1235,L,101.46,80.00,-0.1235,0.5000,0.2500,-1.0000,0,0,0.000,0.0100,3.1416,1\r\n");
}

TEST_CASE("a folder that can't be written does not stop the tracking") {
    private_files::TempDir marks{"etvr-trackers-"};
    std::ofstream(marks.path() / "enable_tracking_log").flush();
    TrackingLogger logger({marks.path()}, [&] { return marks.path() / "missing"; }, [] { return 10.0; });
    CHECK_FALSE(logger.active());
    logger.record({});
}
