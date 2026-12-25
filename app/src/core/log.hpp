// Logging to the console (INFO and up) and to a size-capped session file (utils/logging_utils.py)
#pragma once
#include <fmt/format.h>

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace etvr::log {

enum class Level { Debug = 10, Info = 20, Warning = 30, Error = 40, Critical = 50 };

// Opens the session log file, prunes old ones and installs a terminate handler. Returns the file's path
std::filesystem::path setup(std::string_view app_name);
// Flushes and closes the file (before _exit)
void shutdown();
// Empty before setup()
std::filesystem::path current_log_path();
std::filesystem::path directory();
// Reveals the current log in the OS file manager
void open_logs();
// The name shown in the file for lines of the calling thread
void set_thread_name(std::string_view name);

void write(Level level, std::string_view module, std::string_view message);
// Tests: also receives every line. Pass nullptr to remove
void set_sink(std::function<void(Level, std::string_view module, std::string_view message)> sink);

// One per source file: static const log::Logger logger("camera");
class Logger {
public:
    constexpr explicit Logger(const char* name) : name_(name) {}
    template <class... A> void debug(fmt::format_string<A...> f, A&&... a) const { emit(Level::Debug, f, std::forward<A>(a)...); }
    template <class... A> void info(fmt::format_string<A...> f, A&&... a) const { emit(Level::Info, f, std::forward<A>(a)...); }
    template <class... A> void warning(fmt::format_string<A...> f, A&&... a) const { emit(Level::Warning, f, std::forward<A>(a)...); }
    template <class... A> void error(fmt::format_string<A...> f, A&&... a) const { emit(Level::Error, f, std::forward<A>(a)...); }

private:
    template <class... A> void emit(Level level, fmt::format_string<A...> f, A&&... a) const {
        write(level, name_, fmt::format(f, std::forward<A>(a)...));
    }
    const char* name_;
};

}  // namespace etvr::log
