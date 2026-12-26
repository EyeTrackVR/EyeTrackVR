#pragma once
#include <ctime>
#include <string>

namespace etvr {

std::tm local_time(std::time_t time);
std::string local_time_text(const char* format, std::time_t time = std::time(nullptr));  // of strftime

}  // namespace etvr
