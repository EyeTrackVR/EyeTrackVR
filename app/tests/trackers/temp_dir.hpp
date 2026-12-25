// An empty folder that is gone after the test
#pragma once
#include <atomic>
#include <filesystem>
#include <string>
#include <system_error>

#include "core/clock.hpp"

struct TempDir {
    std::filesystem::path path;

    TempDir() {
        static std::atomic<int> count = 0;
        path = std::filesystem::temp_directory_path() / ("etvr_trackers_" + std::to_string(etvr::now_ns()) + "_" + std::to_string(++count));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};
