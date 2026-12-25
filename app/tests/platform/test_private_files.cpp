#include <fstream>

#include "core/paths.hpp"
#include "doctest.h"
#include "platform/os.hpp"
#include "platform/private_files.hpp"

using namespace etvr;
using private_files::TempDir;
namespace fs = std::filesystem;

namespace {

int mode(const fs::path& path) { return static_cast<int>(fs::status(path).permissions() & fs::perms::all); }
size_t entries(const fs::path& dir) { return static_cast<size_t>(std::distance(fs::directory_iterator(dir), fs::directory_iterator())); }

}  // namespace

TEST_CASE("files and folders are left to their owner") {
    const TempDir dir("etvr-private-");
    const fs::path folder = dir.path() / "a" / "b", file = folder / "receipt.json";
    private_files::make_private_directory(folder);
    private_files::write_private_file(file, "one");
    private_files::write_private_file(file, std::string("two\0three", 9));
    CHECK(paths::read_file(file) == std::string("two\0three", 9));
    CHECK(entries(folder) == 1);  // no temporary file stays
    const fs::path open_file = dir.path() / "open.txt";
    std::ofstream(open_file) << "x";
    if (!os::kIsWindows) fs::permissions(open_file, fs::perms::all);
    private_files::restrict_access(open_file);
    if (!os::kIsWindows) {
        CHECK(mode(dir.path()) == 0700);
        CHECK(mode(folder) == 0700);
        CHECK(mode(file) == 0600);
        CHECK(mode(open_file) == 0600);
    }
    CHECK(paths::read_file(open_file) == "x");
    CHECK_THROWS_AS(private_files::restrict_access(dir.path() / "missing"), fs::filesystem_error);
}

TEST_CASE("a failed write leaves nothing behind") {
    const TempDir dir("etvr-private-");
    const fs::path taken = dir.path() / "taken";
    fs::create_directories(taken / "full");  // a file can't replace a folder with something in it
    CHECK_THROWS_AS(private_files::write_private_file(taken, "data"), fs::filesystem_error);
    CHECK(entries(dir.path()) == 1);
    CHECK_THROWS_AS(private_files::write_private_file(dir.path() / "no" / "folder", "data"), fs::filesystem_error);
}

TEST_CASE("a temporary folder goes with everything in it") {
    const TempDir parent("etvr-private-");
    fs::path path;
    {
        const TempDir inner("prepare-", parent.path());
        path = inner.path();
        CHECK(path.parent_path() == parent.path());
        CHECK(paths::to_utf8(path.filename()).rfind("prepare-", 0) == 0);
        fs::create_directories(path / "x" / "y");
        std::ofstream(path / "x" / "file") << "x";
    }
    CHECK_FALSE(fs::exists(path));
    CHECK_THROWS_AS(TempDir("x", parent.path() / "missing"), fs::filesystem_error);
}
