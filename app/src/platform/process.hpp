// Running processes, and starting others (subprocess, and the Toolhelp and /proc lookups of ovr/*.py). Any thread
#pragma once
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "core/sync.hpp"

namespace etvr::process {

// ---- Other processes

int current_pid();
// Windows: "vrserver.exe". Linux: the kernel's name, cut to 15 characters. Empty on macOS or when it can't be told
std::vector<std::string> list_names();
// name without ".exe", e.g. "vrserver". Ignores case on Windows; exact on Linux, on the first 15 characters.
// nullopt when it can't be told (always on macOS): Python took that as true for vrserver, and for the Babble and
// VRCFaceTracking apps as true on Windows and false elsewhere: running(x).value_or(...)
std::optional<bool> running(std::string_view name);
// True also for a process this user may not look into
bool pid_alive(int pid);
// Full path of a process's executable, "" when it can't be read (always on macOS). Linux adds " (deleted)" to a replaced file
std::string executable_of(int pid);
// File names of the loaded DLLs, lower case. Windows only; nullopt when they can't be read
std::optional<std::set<std::string>> modules_of(int pid);

// ---- Starting processes. No console window ever shows on Windows. All text is UTF-8

using Environment = std::map<std::string, std::string>;
Environment environment();
// For system programs (a speech engine, a sound player): on Linux LD_LIBRARY_PATH without the folders inside this app's own,
// starting from LD_LIBRARY_PATH_ORIG when a launcher saved one
Environment host_environment();
// The rule behind it
Environment without_bundled_libraries(Environment env, const std::filesystem::path& bundle_dir);

// shutil.which: a name looked up in PATH, or a path that must be executable. nullopt when there is none. Unlike Python on
// Windows it leaves out the working directory
std::optional<std::filesystem::path> find_executable(const std::string& name);
// The command that starts this app again: {exe, args...}
std::vector<std::string> self_command(std::vector<std::string> args = {});
// subprocess.list2cmdline: quoted as Windows programs split it. The same on every OS
std::string windows_command_line(const std::vector<std::string>& args);

struct SpawnOptions {
    std::vector<std::string> args;     // args[0]: a path, or a name looked up in PATH
    std::filesystem::path directory;   // "": this process's
    std::optional<Environment> env;    // nullopt: this process's
    std::filesystem::path output_file; // stdout and stderr go here (truncated first); "": thrown away
    bool detached = false;             // outlives this app: own session (POSIX), detached with an own group (Windows)
};

// A child from spawn(). All calls are safe from any thread. Destroying it neither stops nor waits for the child
class Child {
public:
    virtual ~Child() = default;
    virtual int pid() const = 0;
    // The exit code once it has ended, nullopt while it runs. Negative: killed by that signal (POSIX). Never blocks
    virtual std::optional<int> poll() = 0;
    // Blocks for the exit code, up to timeout_s (negative: without limit). nullopt on a timeout
    virtual std::optional<int> wait(double timeout_s) = 0;
    // Ask it to end (SIGTERM; TerminateProcess on Windows), or end it. Nothing happens when it has already ended
    virtual void terminate() = 0;
    virtual void kill() = 0;
};

// stdin is empty. Throws std::system_error when it can't start (std::errc::no_such_file_or_directory: no such program) or
// when output_file can't be written
std::shared_ptr<Child> spawn(const SpawnOptions& options);
using Spawner = std::function<std::shared_ptr<Child>(const SpawnOptions&)>;  // spawn() or a test's fake

// terminate(), then kill() after grace_s. Returns once the child has ended
void stop(Child& child, double grace_s);
// For logs: "exit code 1" or "killed by SIGTERM"
std::string exit_reason(int code);

struct RunOptions {
    double timeout_s = 10.0;
    std::string input;               // written to stdin
    std::filesystem::path directory;
    std::optional<Environment> env;
    bool capture = false;            // false: the output is thrown away
    const Event* cancel = nullptr;   // once set, the command ends early, as on a timeout
};
struct RunResult {
    int code = 0;            // as Child::poll(); not set when timed out
    bool timed_out = false;  // the child was killed
    std::string out, err;    // raw bytes, with capture (on a timeout too)
};
// Runs a command and blocks until it ends or times out. Throws std::system_error when it can't start
RunResult run(const std::vector<std::string>& args, const RunOptions& options = {});
using Runner = std::function<RunResult(const std::vector<std::string>& args, const RunOptions& options)>;

}  // namespace etvr::process
