// Monotonic seconds: Python's time.perf_counter() and time.monotonic() (QueryPerformanceCounter / CLOCK_MONOTONIC)
#pragma once
#include <chrono>
#include <cstdint>
#include <thread>

namespace etvr {

inline int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
inline double now_s() { return static_cast<double>(now_ns()) * 1e-9; }
inline void sleep_s(double seconds) {
    if (seconds > 0) std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
}

}  // namespace etvr
