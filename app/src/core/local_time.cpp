#include "core/local_time.hpp"

namespace etvr {

std::tm local_time(std::time_t time) {
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &time);
#else
    localtime_r(&time, &local);
#endif
    return local;
}

std::string local_time_text(const char* format, std::time_t time) {
    const std::tm local = local_time(time);
    char text[64];
    return {text, std::strftime(text, sizeof(text), format, &local)};
}

}  // namespace etvr
