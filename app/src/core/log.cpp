#include "core/log.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

#include "core/local_time.hpp"
#include "core/paths.hpp"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace etvr::log {
namespace {

namespace fs = std::filesystem;
constexpr const char* kPrefix = "eyetrackapp";
constexpr size_t kKeepSessions = 3;
constexpr size_t kMaxBytes = 5 * 1024 * 1024;
constexpr int kKeepRotated = 3;

const Logger logger("log");

struct State {
    std::mutex mutex;
    FILE* file = nullptr;
    size_t size = 0;
    fs::path path;
    std::vector<std::string> early;  // lines from before setup()
    std::function<void(Level, std::string_view, std::string_view)> sink;
};
State& state() {
    static State* s = new State;  // never destroyed: threads may log during exit
    return *s;
}
thread_local std::string thread_name;

const char* name_of(Level level) {
    switch (level) {
        case Level::Debug: return "DEBUG";
        case Level::Info: return "INFO";
        case Level::Warning: return "WARNING";
        case Level::Error: return "ERROR";
        default: return "CRITICAL";
    }
}
const char* color_of(Level level) {
    switch (level) {
        case Level::Debug: return "\033[90m";
        case Level::Info: return "\033[92m";
        case Level::Warning: return "\033[93m";
        case Level::Error: return "\033[91m";
        default: return "\033[95m";
    }
}

FILE* open_file(const fs::path& path, const char* mode) {
#ifdef _WIN32
    return _wfopen(path.c_str(), paths::from_utf8(mode).c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}

fs::path rotated(const fs::path& path, int n) { return fs::path(path) += "." + std::to_string(n); }

void rotate(State& s) {
    std::fclose(s.file);
    std::error_code ec;
    for (int n = kKeepRotated - 1; n >= 1; --n) fs::rename(rotated(s.path, n), rotated(s.path, n + 1), ec);
    fs::rename(s.path, rotated(s.path, 1), ec);
    s.file = open_file(s.path, "wb");
    s.size = 0;
}

void write_line(State& s, const std::string& line) {
    if (!s.file) return;
    if (s.size + line.size() > kMaxBytes) rotate(s);
    if (!s.file) return;
    std::fwrite(line.data(), 1, line.size(), s.file);
    std::fflush(s.file);
    s.size += line.size();
}

void prune(const fs::path& dir) {
    std::error_code ec;
    std::vector<std::pair<fs::file_time_type, fs::path>> logs;
    std::vector<fs::path> all;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        const std::string name = paths::to_utf8(entry.path().filename());
        if (!name.starts_with(std::string(kPrefix) + "-")) continue;
        all.push_back(entry.path());
        if (entry.path().extension() == ".log") logs.emplace_back(entry.last_write_time(ec), entry.path());
    }
    std::sort(logs.rbegin(), logs.rend());
    for (size_t i = kKeepSessions; i < logs.size(); ++i) {
        const std::string session = paths::to_utf8(logs[i].second.filename());
        for (const fs::path& path : all)
            if (paths::to_utf8(path.filename()).starts_with(session)) fs::remove(path, ec);
    }
}

bool writable(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path probe = dir / ".write-test";
    FILE* file = open_file(probe, "wb");
    if (!file) return false;
    std::fclose(file);
    fs::remove(probe, ec);
    return true;
}

void log_crash() {
    static std::atomic<bool> logged = false;
    if (logged.exchange(true)) return;
    std::string what = "unknown exception";
    if (const auto current = std::current_exception()) {
        try {
            std::rethrow_exception(current);
        } catch (const std::exception& e) {
            what = e.what();
        } catch (...) {
        }
    }
    write(Level::Critical, "app", "Unhandled exception: " + what);
    shutdown();
}

[[noreturn]] void on_terminate() {
    log_crash();
    std::abort();
}

}  // namespace

fs::path directory() {
    static const fs::path dir = [] {
        fs::path per_user;
#ifdef _WIN32
        per_user = paths::windows_data_home() / "logs";
#elif defined(__APPLE__)
        per_user = paths::home_dir() / "Library/Logs/EyeTrackVR/logs";
#else
        const std::string xdg = paths::env("XDG_STATE_HOME");
        per_user = (xdg.empty() ? paths::home_dir() / ".local/state" : paths::from_utf8(xdg)) / "EyeTrackVR/logs";
#endif
        const fs::path beside_app = paths::exe_dir() / "logs";
#ifdef __APPLE__
        const bool prefer_user = true;  // never write inside the app bundle
#else
        const bool prefer_user = paths::is_installed_build();
#endif
        if (!prefer_user && writable(beside_app)) return beside_app;
        std::error_code ec;
        fs::create_directories(per_user, ec);
        return per_user;
    }();
    return dir;
}

fs::path setup(std::string_view app_name) {
    const fs::path dir = directory();
    const fs::path path = dir / fmt::format("{}-{}.log", kPrefix, local_time_text("%Y%m%d-%H%M%S"));
    State& s = state();
    {
        std::lock_guard lock(s.mutex);
        s.path = path;
        s.file = open_file(path, "ab");
    }
    if (thread_name.empty()) thread_name = "MainThread";
    std::set_terminate(on_terminate);
#ifdef _WIN32
    std::signal(SIGABRT, [](int) { log_crash(); });  // the one above is only for this thread there
#endif
    prune(dir);
    logger.info("{} logging to {}", app_name, paths::to_utf8(path));
    std::lock_guard lock(s.mutex);
    for (const std::string& line : s.early) write_line(s, line);
    s.early.clear();
    return path;
}

void shutdown() {
    State& s = state();
    std::lock_guard lock(s.mutex);
    if (s.file) std::fclose(s.file);
    s.file = nullptr;
}

fs::path current_log_path() {
    State& s = state();
    std::lock_guard lock(s.mutex);
    return s.path;
}

void set_thread_name(std::string_view name) { thread_name = name; }

void set_sink(std::function<void(Level, std::string_view, std::string_view)> sink) {
    State& s = state();
    std::lock_guard lock(s.mutex);
    s.sink = std::move(sink);
}

void write(Level level, std::string_view module, std::string_view message) {
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    std::string thread = thread_name;
    if (thread.empty()) thread = fmt::format("Thread-{:x}", std::hash<std::thread::id>{}(std::this_thread::get_id()) & 0xffffff);
    const std::string line = fmt::format("{},{:03d} {:<8} [{}] {}: {}\n",
                                         local_time_text("%Y-%m-%d %H:%M:%S", std::chrono::system_clock::to_time_t(now)), ms,
                                         name_of(level), thread, module, message);
    State& s = state();
    std::lock_guard lock(s.mutex);
    if (s.file) write_line(s, line);
    else if (s.path.empty() && s.early.size() < 200) s.early.push_back(line);
    if (level >= Level::Info) {
#ifdef _WIN32
        static const bool color = [] {
            DWORD mode = 0;
            const HANDLE console = GetStdHandle(STD_ERROR_HANDLE);
            return GetConsoleMode(console, &mode) && SetConsoleMode(console, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }();
#else
        static const bool color = isatty(STDERR_FILENO) != 0;
#endif
        const std::string shown = color ? fmt::format("{}[{}] {}\033[0m\n", color_of(level), name_of(level), message)
                                        : fmt::format("[{}] {}\n", name_of(level), message);
        // Not fmt::print, which throws where nobody can read it: a Windows program without a console, a closed terminal
        std::fwrite(shown.data(), 1, shown.size(), stderr);
    }
    if (s.sink) s.sink(level, module, message);
}

void open_logs() {
    const fs::path current = current_log_path();
    std::error_code ec;
    const bool has_file = !current.empty() && fs::exists(current, ec);
#ifdef _WIN32
    if (has_file) {
        const std::wstring args = L"/select,\"" + current.wstring() + L"\"";
        ShellExecuteW(nullptr, nullptr, L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(nullptr, L"open", directory().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
#else
#ifdef __APPLE__
    std::vector<std::string> args{"open"};
    if (has_file) args.insert(args.end(), {"-R", current.string()});
    else args.push_back(directory().string());
#else
    (void)has_file;
    std::vector<std::string> args{"xdg-open", directory().string()};
#endif
    std::vector<char*> argv;
    for (std::string& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    if (posix_spawnp(&pid, argv[0], nullptr, nullptr, argv.data(), environ) != 0) {
        logger.warning("Failed to open the log folder with {}", args[0]);
        return;
    }
    std::thread([pid] { int status = 0; waitpid(pid, &status, 0); }).detach();
#endif
}

}  // namespace etvr::log
