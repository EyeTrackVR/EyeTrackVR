#include "platform/process.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <csignal>
#include <system_error>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "core/clock.hpp"
#include "core/paths.hpp"
#include "platform/os.hpp"
#include "platform/process_detail.hpp"

namespace etvr::process {
namespace {

namespace fs = std::filesystem;

constexpr char kPathSeparator = os::kIsWindows ? ';' : ':';

std::vector<std::string> split(std::string_view text, char separator) {
    std::vector<std::string> parts;
    for (size_t start = 0;;) {
        const size_t end = text.find(separator, start);
        parts.emplace_back(text.substr(start, end - start));
        if (end == std::string_view::npos) return parts;
        start = end + 1;
    }
}

bool is_program(const fs::path& path) {
    std::error_code ec;
    if (!fs::exists(path, ec) || fs::is_directory(path, ec)) return false;
#ifdef _WIN32
    return true;
#else
    return access(path.c_str(), X_OK) == 0;
#endif
}

std::optional<fs::path> first_program(const fs::path& path) {
    if (!os::kIsWindows) return is_program(path) ? std::optional(path) : std::nullopt;
    std::string extensions = paths::env("PATHEXT");
    if (extensions.empty()) extensions = ".COM;.EXE;.BAT;.CMD";
    if (path.has_extension() && is_program(path)) return path;
    for (const std::string& extension : split(extensions, ';')) {
        fs::path candidate = path;
        candidate += paths::from_utf8(extension);
        if (!extension.empty() && is_program(candidate)) return candidate;
    }
    return std::nullopt;
}

}  // namespace

std::optional<bool> running(std::string_view name) {
    const auto lower = [](std::string text) {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(c < 128 ? std::tolower(c) : c); });
        return text;
    };
    const std::vector<std::string> names = list_names();
    if (names.empty()) return std::nullopt;
    if (os::kIsWindows) {
        const std::string wanted = lower(std::string(name) + ".exe");
        return std::any_of(names.begin(), names.end(), [&](const std::string& n) { return lower(n) == wanted; });
    }
    return std::find(names.begin(), names.end(), name.substr(0, 15)) != names.end();
}

Environment without_bundled_libraries(Environment env, const fs::path& bundle_dir) {
    std::string search = env.count("LD_LIBRARY_PATH") ? env["LD_LIBRARY_PATH"] : std::string();
    if (const auto original = env.find("LD_LIBRARY_PATH_ORIG"); original != env.end()) {
        search = original->second;
        env.erase(original);
    }
    const auto real = [](const fs::path& path) {
        std::error_code ec;
        fs::path resolved = fs::weakly_canonical(fs::absolute(path, ec), ec);
        const std::string text = paths::to_utf8(ec ? path.lexically_normal() : resolved);
        return text.empty() || text.back() != '/' ? text + "/" : text;
    };
    const std::string bundle = real(bundle_dir);
    std::string kept;
    for (const std::string& part : split(search, ':')) {
        if (part.empty() || real(paths::from_utf8(part)).rfind(bundle, 0) == 0) continue;
        if (!kept.empty()) kept += ':';
        kept += part;
    }
    if (kept.empty()) {
        env.erase("LD_LIBRARY_PATH");
    } else {
        env["LD_LIBRARY_PATH"] = kept;
    }
    return env;
}

Environment host_environment() {
    return os::kIsLinux ? without_bundled_libraries(environment(), paths::exe_dir()) : environment();
}

std::optional<fs::path> find_executable(const std::string& name) {
    if (name.empty()) return std::nullopt;
    const fs::path path = paths::from_utf8(name);
    if (path.has_parent_path()) return first_program(path);
    std::string search = paths::env("PATH");
    if (search.empty() && !os::kIsWindows) search = "/bin:/usr/bin";
    for (const std::string& folder : split(search, kPathSeparator)) {
        if (folder.empty() && os::kIsWindows) continue;
        if (auto found = first_program(paths::from_utf8(folder) / path)) return found;
    }
    return std::nullopt;
}

std::vector<std::string> self_command(std::vector<std::string> args) {
    std::string exe = paths::to_utf8(paths::exe_path());
    // Linux says this once an update has replaced the file; the new one is at the same place
    constexpr std::string_view kReplaced = " (deleted)";
    if (os::kIsLinux && exe.size() > kReplaced.size() && exe.compare(exe.size() - kReplaced.size(), kReplaced.size(), kReplaced) == 0) {
        exe.resize(exe.size() - kReplaced.size());
    }
    args.insert(args.begin(), std::move(exe));
    return args;
}

std::string windows_command_line(const std::vector<std::string>& args) {
    std::string line;
    for (const std::string& arg : args) {
        if (!line.empty()) line += ' ';
        const bool quoted = arg.empty() || arg.find_first_of(" \t") != std::string::npos;
        if (quoted) line += '"';
        size_t backslashes = 0;
        for (const char c : arg) {
            if (c == '\\') {
                ++backslashes;
                continue;
            }
            // Backslashes only need doubling before a quote
            line.append(c == '"' ? backslashes * 2 + 1 : backslashes, '\\');
            backslashes = 0;
            line += c;
        }
        line.append(quoted ? backslashes * 2 : backslashes, '\\');
        if (quoted) line += '"';
    }
    return line;
}

void stop(Child& child, double grace_s) {
    child.terminate();
    if (child.wait(std::max(0.0, grace_s))) return;
    child.kill();
    child.wait(-1);
}

std::string exit_reason(int code) {
    if (os::kIsWindows) return fmt::format("exit code {}", static_cast<unsigned>(code));  // as Python: 3221225477, not negative
    if (code >= 0) return fmt::format("exit code {}", code);
#ifndef _WIN32
    static constexpr std::pair<int, const char*> kNames[] = {
        {SIGHUP, "SIGHUP"},   {SIGINT, "SIGINT"},   {SIGQUIT, "SIGQUIT"}, {SIGILL, "SIGILL"},   {SIGTRAP, "SIGTRAP"},
        {SIGABRT, "SIGABRT"}, {SIGBUS, "SIGBUS"},   {SIGFPE, "SIGFPE"},   {SIGKILL, "SIGKILL"}, {SIGUSR1, "SIGUSR1"},
        {SIGSEGV, "SIGSEGV"}, {SIGUSR2, "SIGUSR2"}, {SIGPIPE, "SIGPIPE"}, {SIGALRM, "SIGALRM"}, {SIGTERM, "SIGTERM"},
        {SIGXCPU, "SIGXCPU"}, {SIGXFSZ, "SIGXFSZ"}, {SIGSYS, "SIGSYS"},
    };
    for (const auto& [signal, name] : kNames) {
        if (signal == -code) return fmt::format("killed by {}", name);
    }
#endif
    return fmt::format("killed by signal {}", -static_cast<int64_t>(code));
}

namespace detail {

void check_command(const std::vector<std::string>& args) {
    const auto has_nul = [](const std::string& arg) { return arg.find('\0') != std::string::npos; };
    if (args.empty() || args[0].empty() || std::any_of(args.begin(), args.end(), has_nul)) {
        throw std::system_error(std::make_error_code(std::errc::invalid_argument), "cannot start a program");
    }
}

void finish(Child& child, double deadline, const Event* cancel, RunResult& result) {
    for (;;) {
        const double left = deadline - now_s();
        const auto code = child.wait(std::clamp(left, 0.0, cancel ? 0.05 : 3600.0));
        if (code) {
            result.code = *code;
            return;
        }
        if (left <= 0 || (cancel && cancel->is_set())) {
            child.kill();
            child.wait(-1);
            result.timed_out = true;
            return;
        }
    }
}

}  // namespace detail
}  // namespace etvr::process
