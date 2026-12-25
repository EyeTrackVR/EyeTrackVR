#include <cstring>
#include <fstream>

#include "doctest.h"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/process.hpp"
#include "platform/shared_memory.hpp"

using namespace etvr;

TEST_CASE("a reader sees what the writer stores, and the memory outlives the writer until removed") {
    const private_files::TempDir dir("etvr-shm-");
    const std::string name =
        os::kIsWindows ? "Local\\etvr-test-shm-" + std::to_string(process::current_pid()) : (dir.path() / "block").string();
    std::error_code error;
    CHECK(SharedMemory::open(name, 0, error) == nullptr);
    CHECK(error == std::errc::no_such_file_or_directory);

    auto writer = SharedMemory::create(name, 256, error);
    REQUIRE(writer);
    CHECK_FALSE(error);
    std::memcpy(writer->writable_data() + 16, "gaze", 4);
    writer->store_u32(8, 0x01020304);

    const auto reader = SharedMemory::open(name, 256, error);
    REQUIRE(reader);
    CHECK(reader->size() >= 256);
    CHECK(reader->load_u32(8) == 0x01020304);
    CHECK(reader->data()[8] == 4);  // little-endian
    char text[5] = {};
    reader->read(16, text, 4);
    CHECK(std::string(text) == "gaze");
    CHECK_THROWS_AS(reader->writable_data(), std::logic_error);
    CHECK_THROWS_AS(reader->store_u32(8, 1), std::logic_error);
    CHECK_THROWS_AS(reader->read(reader->size() - 2, text, 4), std::out_of_range);
    CHECK_THROWS_AS(reader->read(~size_t{0}, text, 4), std::out_of_range);
    CHECK_THROWS_AS(reader->load_u32(reader->size()), std::out_of_range);

    CHECK(SharedMemory::open(name, 1 << 20, error) == nullptr);
    CHECK(error == std::errc::invalid_argument);

    const auto again = SharedMemory::create(name, 256, error);  // not cleared
    REQUIRE(again);
    CHECK(again->load_u32(8) == 0x01020304);

    if (!os::kIsWindows) {
        namespace fs = std::filesystem;
        CHECK(fs::file_size(name) == 256);
        CHECK((fs::status(name).permissions() & fs::perms::all) == (fs::perms::owner_read | fs::perms::owner_write));
        SharedMemory::remove(name);
        CHECK_FALSE(fs::exists(name));
        std::ofstream empty(name);
        CHECK(SharedMemory::open(name, 0, error) == nullptr);
        CHECK(error == std::errc::invalid_argument);
    }
}
