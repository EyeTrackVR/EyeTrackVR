#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <fstream>
#include <mutex>
#include <system_error>
#include <utility>

#include "core/clock.hpp"
#include "core/paths.hpp"
#include "platform/process_detail.hpp"

#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char** environ;
#endif

namespace etvr::process {
namespace {

namespace fs = std::filesystem;

[[noreturn]] void fail(int code, const std::string& what) { throw std::system_error(code, std::generic_category(), what); }

class Fd {
public:
    Fd() = default;
    explicit Fd(int fd) : fd_(fd) {}
    ~Fd() { reset(); }
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        std::swap(fd_, other.fd_);
        return *this;
    }
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
    void reset() {
        if (fd_ >= 0) close(std::exchange(fd_, -1));
    }

private:
    int fd_ = -1;
};

// Keeps descriptors out of 0 to 2, which the child gets overwritten one by one. An empty fd is a failed call, with its errno
Fd above_std(Fd fd, const std::string& what) {
    if (!fd) fail(errno, what);
    if (fd.get() > 2) return fd;
    Fd moved(fcntl(fd.get(), F_DUPFD_CLOEXEC, 3));
    if (!moved) fail(errno, what);
    return moved;
}

std::pair<Fd, Fd> make_pipe() {
    int fds[2];
#ifdef __APPLE__
    if (pipe(fds) != 0) fail(errno, "pipe");
    for (const int fd : fds) fcntl(fd, F_SETFD, FD_CLOEXEC);
#else
    if (pipe2(fds, O_CLOEXEC) != 0) fail(errno, "pipe");
#endif
    Fd read_end(fds[0]), write_end(fds[1]);
    return {above_std(std::move(read_end), "pipe"), above_std(std::move(write_end), "pipe")};
}

int decode(int status) { return WIFSIGNALED(status) ? -WTERMSIG(status) : WEXITSTATUS(status); }

// Children nobody holds any more. They are collected when the next one starts, so they don't stay as zombies
struct Abandoned {
    std::mutex mutex;
    std::vector<pid_t> pids;
};
Abandoned& abandoned() {
    static auto& all = *new Abandoned;  // never destroyed: children may be dropped during exit
    return all;
}
void collect_abandoned() {
    std::lock_guard lock(abandoned().mutex);
    auto& pids = abandoned().pids;
    pids.erase(std::remove_if(pids.begin(), pids.end(), [](pid_t pid) { return waitpid(pid, nullptr, WNOHANG) != 0; }), pids.end());
}

class PosixChild final : public Child {
public:
    explicit PosixChild(pid_t pid) : pid_(pid) {}
    ~PosixChild() override {
        if (poll()) return;
        std::lock_guard lock(abandoned().mutex);
        abandoned().pids.push_back(pid_);
    }

    int pid() const override { return pid_; }
    std::optional<int> poll() override {
        std::lock_guard lock(mutex_);
        return poll_locked();
    }
    std::optional<int> wait(double timeout_s) override {
        const double deadline = timeout_s < 0 ? INFINITY : now_s() + timeout_s;
        for (double delay = 0.0005;; delay = std::min(delay * 2, 0.05)) {
            if (const auto code = poll()) return code;
            const double left = deadline - now_s();
            if (left <= 0) return std::nullopt;
            sleep_s(std::min(delay, left));
        }
    }
    void terminate() override { send(SIGTERM); }
    void kill() override { send(SIGKILL); }

private:
    std::optional<int> poll_locked() {
        if (code_) return code_;
        int status = 0;
        const pid_t ended = waitpid(pid_, &status, WNOHANG);
        if (ended == pid_) code_ = decode(status);
        if (ended < 0 && errno == ECHILD) code_ = 0;  // someone else collected it: its code is lost
        return code_;
    }
    void send(int signal) {
        std::lock_guard lock(mutex_);  // with the lock held and no code yet, the pid can't belong to another process
        if (!poll_locked()) ::kill(pid_, signal);
    }

    const pid_t pid_;
    std::mutex mutex_;
    std::optional<int> code_;
};

std::string find_program(const std::string& name, const std::optional<Environment>& env) {
    if (name.find('/') != std::string::npos) return name;
    std::optional<fs::path> found;
    if (!env) {
        found = find_executable(name);
    } else {
        const auto path = env->find("PATH");
        std::string search = path == env->end() || path->second.empty() ? "/bin:/usr/bin" : path->second;
        for (size_t start = 0; !found && start <= search.size();) {
            const size_t end = std::min(search.find(':', start), search.size());
            const std::string folder = search.substr(start, end - start);
            found = find_executable((folder.empty() ? "." : folder) + "/" + name);
            start = end + 1;
        }
    }
    if (!found) fail(ENOENT, name);
    const std::string path = found->native();
    return path.find('/') == std::string::npos ? "./" + path : path;
}

struct Setup {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    Setup() {
        posix_spawn_file_actions_init(&actions);
        posix_spawnattr_init(&attributes);
    }
    ~Setup() {
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attributes);
    }
    Setup(const Setup&) = delete;
    Setup& operator=(const Setup&) = delete;
};

int add_chdir(posix_spawn_file_actions_t* actions, const char* path) {
#if defined(__APPLE__) && defined(__MAC_26_0) && __MAC_OS_X_VERSION_MIN_REQUIRED >= __MAC_26_0
    return posix_spawn_file_actions_addchdir(actions, path);
#else
    return posix_spawn_file_actions_addchdir_np(actions, path);
#endif
}

// The three descriptors are above 2. Every other one is closed in the child
pid_t start(const std::vector<std::string>& args, const std::optional<Environment>& env, const fs::path& directory, bool detached, int in,
            int out, int err) {
    detail::check_command(args);
    collect_abandoned();
    const std::string program = find_program(args[0], env);

    Setup setup;
    short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
    if (detached) flags = static_cast<short>(flags | POSIX_SPAWN_SETSID);
#ifdef __APPLE__
    flags = static_cast<short>(flags | POSIX_SPAWN_CLOEXEC_DEFAULT);
#endif
    posix_spawnattr_setflags(&setup.attributes, flags);
    sigset_t signals;
    sigemptyset(&signals);
    posix_spawnattr_setsigmask(&setup.attributes, &signals);
    for (const int signal : {SIGPIPE, SIGXFSZ, SIGINT, SIGTERM, SIGHUP}) sigaddset(&signals, signal);
    posix_spawnattr_setsigdefault(&setup.attributes, &signals);

    if (!directory.empty()) {
        if (const int code = add_chdir(&setup.actions, directory.c_str())) fail(code, directory.native());
    }
    const int sources[] = {in, out, err};
    for (int fd = 0; fd < 3; ++fd) posix_spawn_file_actions_adddup2(&setup.actions, sources[fd], fd);
#ifdef __linux__
    posix_spawn_file_actions_addclosefrom_np(&setup.actions, 3);
#endif

    std::vector<char*> argv;
    for (const std::string& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    std::vector<std::string> variables;
    std::vector<char*> envp;
    if (env) {
        for (const auto& [name, value] : *env) variables.push_back(name + "=" + value);
        for (std::string& variable : variables) envp.push_back(variable.data());
        envp.push_back(nullptr);
    }
#ifdef __APPLE__
    char** const own = *_NSGetEnviron();
#else
    char** const own = environ;
#endif
    pid_t pid = 0;
    const int code = posix_spawn(&pid, program.c_str(), &setup.actions, &setup.attributes, argv.data(), env ? envp.data() : own);
    if (code != 0) fail(code, args[0]);
    return pid;
}

Fd open_null(int flags) { return above_std(Fd(open("/dev/null", flags | O_CLOEXEC)), "/dev/null"); }

// Writing to a program that has closed its input must not end this one
class NoSigpipe {
public:
#ifdef __APPLE__
    explicit NoSigpipe(int fd) { fcntl(fd, F_SETNOSIGPIPE, 1); }
#else
    explicit NoSigpipe(int) {
        sigemptyset(&pipe_);
        sigaddset(&pipe_, SIGPIPE);
        sigset_t pending;
        sigpending(&pending);
        pending_ = sigismember(&pending, SIGPIPE) == 1;
        pthread_sigmask(SIG_BLOCK, &pipe_, &before_);
    }
    ~NoSigpipe() {
        const timespec now{};
        while (!pending_ && sigtimedwait(&pipe_, nullptr, &now) == -1 && errno == EINTR) {
        }
        pthread_sigmask(SIG_SETMASK, &before_, nullptr);
    }

private:
    sigset_t pipe_, before_;
    bool pending_ = false;
#endif
};

// Appends what is there, up to 1 MB, so that a program that never stops writing can't hold it past the deadline. False at the end
bool drain(int fd, std::string& out) {
    std::array<char, 65536> buffer;
    for (int reads = 0; reads < 16; ++reads) {
        const ssize_t count = read(fd, buffer.data(), buffer.size());
        if (count > 0) {
            out.append(buffer.data(), static_cast<size_t>(count));
        } else if (count == 0) {
            return false;
        } else if (errno != EINTR) {
            return errno == EAGAIN || errno == EWOULDBLOCK;
        }
    }
    return true;
}

// Feeds the input and collects the output until the pipes close, the deadline or cancel
void exchange(Fd& in, Fd& out, Fd& err, const RunOptions& options, double deadline, RunResult& result) {
    const NoSigpipe guard(in.get());
    size_t written = 0;
    for (Fd* fd : {&in, &out, &err}) {
        if (*fd) fcntl(fd->get(), F_SETFL, fcntl(fd->get(), F_GETFL) | O_NONBLOCK);
    }
    while (in || out || err) {
        const double left = deadline - now_s();
        if (left <= 0 || (options.cancel && options.cancel->is_set())) return;
        pollfd fds[3] = {{in.get(), POLLOUT, 0}, {out.get(), POLLIN, 0}, {err.get(), POLLIN, 0}};  // -1 is ignored
        const double wait = std::min(left, options.cancel ? 0.05 : 3600.0);
        if (::poll(fds, 3, static_cast<int>(std::ceil(wait * 1000))) < 0 && errno != EINTR) fail(errno, "poll");
        if (fds[0].revents) {
            const ssize_t count = write(in.get(), options.input.data() + written, options.input.size() - written);
            if (count > 0) written += static_cast<size_t>(count);
            const bool closed = count < 0 && errno != EAGAIN && errno != EINTR;
            if (closed || written == options.input.size()) in.reset();
        }
        if (fds[1].revents && !drain(out.get(), result.out)) out.reset();
        if (fds[2].revents && !drain(err.get(), result.err)) err.reset();
    }
}

}  // namespace

int current_pid() { return getpid(); }

std::vector<std::string> list_names() {
    std::vector<std::string> names;
    std::error_code ec;
    for (fs::directory_iterator it("/proc", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string pid = it->path().filename().native();
        if (!std::all_of(pid.begin(), pid.end(), [](char c) { return c >= '0' && c <= '9'; })) continue;
        std::ifstream comm(it->path() / "comm");
        std::string name;
        if (std::getline(comm, name)) names.push_back(std::move(name));
    }
    return names;
}

bool pid_alive(int pid) { return pid > 0 && (::kill(pid, 0) == 0 || errno == EPERM); }

std::string executable_of(int pid) {
    if (pid <= 0) return "";
    std::error_code ec;
    return fs::read_symlink("/proc/" + std::to_string(pid) + "/exe", ec).native();
}

std::optional<std::set<std::string>> modules_of(int) { return std::nullopt; }

Environment environment() {
#ifdef __APPLE__
    char** variables = *_NSGetEnviron();
#else
    char** variables = environ;
#endif
    Environment env;
    for (; variables && *variables; ++variables) {
        const std::string_view variable(*variables);
        const size_t equals = variable.find('=');
        if (equals != std::string_view::npos) env.emplace(variable.substr(0, equals), variable.substr(equals + 1));
    }
    return env;
}

std::shared_ptr<Child> spawn(const SpawnOptions& options) {
    const Fd in = open_null(O_RDONLY);
    const Fd out = options.output_file.empty()
                       ? open_null(O_WRONLY)
                       : above_std(Fd(open(options.output_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)),
                                   options.output_file.native());
    return std::make_shared<PosixChild>(
        start(options.args, options.env, options.directory, options.detached, in.get(), out.get(), out.get()));
}

RunResult run(const std::vector<std::string>& args, const RunOptions& options) {
    const double deadline = options.timeout_s < 0 ? INFINITY : now_s() + options.timeout_s;
    std::pair<Fd, Fd> in, out, err;  // read end, write end
    if (options.input.empty()) {
        in.first = open_null(O_RDONLY);
    } else {
        in = make_pipe();
    }
    if (options.capture) {
        out = make_pipe();
        err = make_pipe();
    } else {
        out.second = open_null(O_WRONLY);
        err.second = open_null(O_WRONLY);
    }
    PosixChild child(start(args, options.env, options.directory, false, in.first.get(), out.second.get(), err.second.get()));
    in.first.reset();
    out.second.reset();
    err.second.reset();
    RunResult result;
    exchange(in.second, out.first, err.first, options, deadline, result);
    in.second.reset();
    detail::finish(child, deadline, options.cancel, result);
    if (result.timed_out) {  // what came just before the end
        if (out.first) drain(out.first.get(), result.out);
        if (err.first) drain(err.first.get(), result.err);
    }
    return result;
}

}  // namespace etvr::process
