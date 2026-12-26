// Where the user's files are, and how they are written
#include "core/paths.hpp"
#include "doctest.h"

using namespace etvr;
namespace fs = etvr::paths::fs;

namespace {

struct Folder {
    const fs::path path = fs::temp_directory_path() / ("etvr-paths-" + std::to_string(reinterpret_cast<uintptr_t>(this)));
    Folder() { fs::create_directories(path); }
    ~Folder() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

}  // namespace

TEST_CASE("the settings of an older version are copied once, and nothing is replaced or removed") {
    const Folder folder;
    const fs::path fresh = folder.path / "new", old = folder.path / "old";
    fs::create_directories(fresh);
    CHECK(paths::migrate(fresh, {old}) == fresh);  // nothing to copy
    fs::create_directories(old);
    for (const char* name : {"eyetrack_settings.json", "eyetrack_settings.backup", "EBPD_LEFT.png", "RANSAC_BLINK_1.cfg", "IBO_RIGHT.png", "eyetrackapp.exe"})
        paths::atomic_write(old / name, "old");
    paths::atomic_write(fresh / "IBO_RIGHT.png", "new");
    CHECK(paths::migrate(fresh, {folder.path / "missing", old}) == fresh);
    for (const char* name : {"eyetrack_settings.json", "eyetrack_settings.backup", "EBPD_LEFT.png", "RANSAC_BLINK_1.cfg"})
        CHECK(paths::read_file(fresh / name) == "old");
    CHECK(paths::read_file(fresh / "IBO_RIGHT.png") == "new");
    CHECK_FALSE(fs::exists(fresh / "eyetrackapp.exe"));
    CHECK(std::distance(fs::directory_iterator(fresh), {}) == 5);  // no temporary files
    CHECK(std::distance(fs::directory_iterator(old), {}) == 6);

    paths::atomic_write(old / "eyetrack_settings.json", "changed later");
    paths::migrate(fresh, {old});
    CHECK(paths::read_file(fresh / "eyetrack_settings.json") == "old");
    // Where nothing can be written, the old folder stays in use
    CHECK(paths::migrate(old / "eyetrackapp.exe" / "new", {old}) == old);
}

TEST_CASE("a write that fails leaves the file as it was") {
    const Folder folder;
    fs::create_directories(folder.path / "taken" / "inside");
    CHECK_THROWS_AS(paths::atomic_write(folder.path / "taken", "x"), fs::filesystem_error);
    CHECK(fs::exists(folder.path / "taken" / "inside"));
    CHECK(std::distance(fs::directory_iterator(folder.path), {}) == 1);
}
