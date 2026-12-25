// The parts of private_files.cpp each system does its own way
#pragma once
#include <filesystem>
#include <string_view>
#include <system_error>

namespace etvr::private_files::detail {

// A new file, private from its first byte on, with data flushed to the disk. On failure it is gone and this throws
// std::filesystem::filesystem_error
void create_private_file(const std::filesystem::path& path, std::string_view data);
// std::errc::file_exists when it is there already
std::error_code create_private_directory(const std::filesystem::path& path);

}  // namespace etvr::private_files::detail
