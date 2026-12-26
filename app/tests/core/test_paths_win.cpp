#include <windows.h>

#include <thread>

#include "core/clock.hpp"
#include "core/paths.hpp"
#include "doctest.h"

using namespace etvr;

namespace {

// Keeps others from renaming the file, as a virus scanner does, until time is up
std::thread hold(const paths::fs::path& file, double seconds) {
    const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(handle != INVALID_HANDLE_VALUE);
    return std::thread([=] {
        sleep_s(seconds);
        CloseHandle(handle);
    });
}

}  // namespace

TEST_CASE("a file that something reads for a moment is replaced once that ends") {
    const auto folder = paths::fs::temp_directory_path() / L"etvr-\u017c\u00f3\u0142\u0107-\u65e5\u672c";
    paths::fs::create_directories(folder);
    const auto from = folder / "new.part", to = folder / "new.exe";
    paths::atomic_write(from, "new");
    paths::atomic_write(to, "old");
    std::thread reader = hold(from, 0.4);
    CHECK_THROWS_AS(paths::replace(from, to), paths::fs::filesystem_error);
    CHECK(paths::read_file(to) == "old");
    paths::replace(from, to, 10);
    reader.join();
    CHECK(paths::read_file(to) == "new");
    CHECK_FALSE(paths::fs::exists(from));
    paths::fs::remove_all(folder);
}
