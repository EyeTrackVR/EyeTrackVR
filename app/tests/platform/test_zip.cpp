#include <algorithm>
#include <cstring>
#include <fstream>
#include <utility>

#include "core/paths.hpp"
#include "doctest.h"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/sha256.hpp"
#include "platform/zip.hpp"

using namespace etvr;
using private_files::TempDir;

namespace {

const paths::fs::path kFixtures = paths::fs::path(ETVR_FIXTURES) / "platform";

std::string text_of(zip::Reader& reader, const zip::Entry& entry) {
    std::string text;
    reader.read(entry, [&](std::string_view block) { text += block; });
    return text;
}
std::string numbers(int count) {
    std::string text;
    for (int i = 0; i < count; ++i) text += std::to_string(i) + " ";
    return text;
}
std::string noise(size_t size) {
    std::string text(size, '\0');
    uint32_t state = 1;
    for (char& c : text) c = static_cast<char>((state = state * 1664525 + 1013904223) >> 24);
    return text;
}

}  // namespace

TEST_CASE("an archive from Python is read, whatever its members are") {
    zip::Reader reader(kFixtures / "mixed.zip");
    const auto& entries = reader.entries();
    REQUIRE(entries.size() == 5);
    CHECK(entries[0].directory);
    CHECK(entries[1].name == "folder/plain.txt");
    CHECK(entries[1].method == 0);
    CHECK(text_of(reader, entries[1]) == "stored text");
    CHECK(entries[2].symlink);
    CHECK_FALSE(entries[1].symlink);
    CHECK(entries[3].name == std::string(600, 'x') + ".txt");
    CHECK(entries[4].method == 8);
    CHECK(entries[4].size == numbers(30000).size());
    CHECK(text_of(reader, entries[4]) == numbers(30000));  // zip64 in its local header
    // As Python, also with something in front of it
    const std::string behind = "#!/bin/sh\n" + paths::read_file(kFixtures / "mixed.zip");
    zip::Reader from_memory(zip::Reader::InMemory{behind});
    CHECK(text_of(from_memory, from_memory.entries().at(4)) == numbers(30000));
}

TEST_CASE("the writer's archive has Python's bytes") {
    if (os::kIsWindows) return;  // Python notes the system there too
    const TempDir dir("etvr-zip-");
    zip::Writer writer(dir.path() / "a.zip");
    writer.add("submission.json", "");
    writer.add("auf/gr\xC3\xB6\xC3\x9F" "e.txt", "");
    writer.finish();
    CHECK(sha256_file(dir.path() / "a.zip") == sha256_file(kFixtures / "empty_members.zip"));
}

TEST_CASE("text, streams and files come back as they went in") {
    const TempDir dir("etvr-zip-");
    const std::string big = noise(3 * zip::kBlock + 17), soft = numbers(400000);
    std::ofstream(dir.path() / "source.bin", std::ios::binary) << big;
    zip::Writer writer(dir.path() / "a.zip");
    writer.add("description.txt", soft);
    size_t given = 0;
    writer.add("LEFT.avi", soft.size(), [&](char* buffer, size_t capacity) {
        const size_t count = std::min({capacity, size_t{100'000}, soft.size() - given});
        soft.copy(buffer, count, given);
        given += count;
        return count;
    });
    writer.add_file("RIGHT.avi", dir.path() / "source.bin");
    writer.finish();

    // Text is packed, videos are stored as they are
    CHECK(paths::fs::file_size(dir.path() / "a.zip") < big.size() + soft.size() * 3 / 2);
    const std::string bytes = paths::read_file(dir.path() / "a.zip");
    zip::Reader from_file(dir.path() / "a.zip"), from_memory(zip::Reader::InMemory{bytes});
    for (zip::Reader* reader : {&from_file, &from_memory}) {
        REQUIRE(reader->entries().size() == 3);
        CHECK(reader->entries()[0].name == "description.txt");
        CHECK(reader->entries()[0].method == 8);
        CHECK(reader->entries()[1].method == 0);
        CHECK(reader->entries()[2].method == 0);
        CHECK(text_of(*reader, reader->entries()[0]) == soft);
        CHECK(text_of(*reader, reader->entries()[1]) == soft);
        CHECK(text_of(*reader, reader->entries()[2]) == big);
    }
}

TEST_CASE("more members than the old format can count") {
    const TempDir dir("etvr-zip-");
    zip::Writer writer(dir.path() / "a.zip");
    for (int i = 0; i < 65537; ++i) writer.add(std::to_string(i), "");
    writer.finish();
    zip::Reader reader(dir.path() / "a.zip");
    CHECK(reader.entries().size() == 65537);
    CHECK(reader.entries().back().name == "65536");
}

TEST_CASE("a source that is not as long as announced is refused") {
    const TempDir dir("etvr-zip-");
    zip::Writer writer(dir.path() / "a.zip");
    const auto gives = [](size_t total) {
        return [total](char*, size_t) mutable { return std::exchange(total, 0); };
    };
    CHECK_THROWS_AS(writer.add("a", 10, gives(9)), zip::Error);
    CHECK_THROWS_AS(writer.add("a", 10, gives(11)), zip::Error);
    CHECK_THROWS_AS(writer.add("a", 10, [](char*, size_t) -> size_t { throw std::runtime_error("paused"); }), std::runtime_error);
    CHECK_THROWS_AS(writer.add_file("a", dir.path() / "missing"), zip::Error);
    CHECK_THROWS_AS(zip::Writer(dir.path() / "no" / "a.zip"), zip::Error);
}

TEST_CASE("damaged archives are errors, not data") {
    CHECK_THROWS_AS(zip::Reader(kFixtures / "missing.zip"), zip::Error);
    CHECK_THROWS_AS(zip::Reader(zip::Reader::InMemory{""}), zip::Error);
    CHECK_THROWS_AS(zip::Reader(zip::Reader::InMemory{"PK, but not a ZIP archive at all"}), zip::Error);
    const std::string good = paths::read_file(kFixtures / "mixed.zip");
    CHECK_THROWS_AS(zip::Reader(zip::Reader::InMemory{std::string_view(good).substr(0, good.size() / 2)}), zip::Error);

    std::string wrong_data = good;
    wrong_data[wrong_data.find("stored text")] = 'S';
    zip::Reader reader(zip::Reader::InMemory{wrong_data});
    CHECK_THROWS_AS(text_of(reader, reader.entries()[1]), zip::Error);

    // A member that unpacks to more than it declares: the sink never gets more than declared
    std::string bomb = good;
    const size_t name = bomb.rfind("LEFT.avi");
    const uint32_t declared = 100;
    std::memcpy(&bomb[name - 46 + 24], &declared, 4);
    zip::Reader lying(zip::Reader::InMemory{bomb});
    REQUIRE(lying.entries()[4].size == 100);
    size_t given = 0;
    CHECK_THROWS_AS(lying.read(lying.entries()[4], [&](std::string_view block) { given += block.size(); }), zip::Error);
    CHECK(given <= 100);

    // A member whose data ends too early, which must also not hang
    const TempDir dir("etvr-zip-");
    std::string cut = good;
    uint32_t packed = 0;
    std::memcpy(&packed, &cut[name - 46 + 20], 4);
    --packed;
    std::memcpy(&cut[name - 46 + 20], &packed, 4);
    paths::atomic_write(dir.path() / "cut.zip", cut);
    zip::Reader from_memory(zip::Reader::InMemory{cut}), from_file(dir.path() / "cut.zip");
    CHECK_THROWS_WITH_AS(text_of(from_memory, from_memory.entries()[4]), "Bad ZIP archive: decompression failed or archive is corrupted", zip::Error);
    CHECK_THROWS_AS(text_of(from_file, from_file.entries()[4]), zip::Error);
}

TEST_CASE("what the sink throws ends the read") {
    zip::Reader reader(kFixtures / "mixed.zip");
    CHECK_THROWS_AS(reader.read(reader.entries()[4], [](std::string_view) { throw std::domain_error("cancelled"); }), std::domain_error);
    CHECK(text_of(reader, reader.entries()[1]) == "stored text");
}

TEST_CASE("SHA-256 matches the standard's values, however the data is cut") {
    CHECK(sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const std::string million(1'000'000, 'a');
    constexpr const char* kMillion = "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0";
    CHECK(sha256_hex(million) == kMillion);
    for (const size_t step : {1, 63, 64, 65, 1000}) {
        Sha256 hash;
        for (size_t i = 0; i < million.size(); i += step) {
            if (i == step * 3) hash.hex_digest();  // looking doesn't disturb it
            hash.update(std::string_view(million).substr(i, step));
        }
        CHECK(hash.hex_digest() == kMillion);
    }
    const TempDir dir("etvr-sha-");
    std::ofstream(dir.path() / "f", std::ios::binary) << million << million;
    CHECK(sha256_file(dir.path() / "f") == sha256_hex(million + million));
    // Padding around the block's end
    CHECK(sha256_hex(std::string(55, 'a')) == "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318");
    CHECK(sha256_hex(std::string(56, 'a')) == "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a");
    CHECK_THROWS_AS(sha256_file(dir.path() / "missing"), std::filesystem::filesystem_error);
}
