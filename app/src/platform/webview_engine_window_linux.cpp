// A browser process of its own, which gets our script to run. The two talk in lines of JSON over a socket pair: the process has
// no debugging port, and it ends when this one does
#include <dlfcn.h>
#include <fcntl.h>
#include <fmt/format.h>
#include <poll.h>
#include <sched.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <map>
#include <nlohmann/json.hpp>
#include <system_error>
#include <utility>
#include <vector>

#include "core/clock.hpp"
#include "core/log.hpp"
#include "platform/private_files.hpp"
#include "platform/process.hpp"
#include "platform/webview_engine_window.hpp"
#include "platform/webview_worker.hpp"

namespace etvr::webview {
namespace {

using nlohmann::json;

const log::Logger logger("webview");

constexpr int kSocketInBrowser = 3;
constexpr double kExitS = 2;

// To it: the options, then {"id", "script"} and {"close"}. From it: {"shown"}, {"url"}, {"failed"} when the page can't be loaded,
// {"id", "text"}, {"id", "other"} and {"id"} for a script that failed
constexpr const char* kScript = R"js('use strict';
const { app, BrowserWindow, Menu, nativeTheme } = require('electron');
const { Socket } = require('node:net');

const socket = new Socket({ fd: 3, readable: true, writable: true });
const send = (message) => socket.write(JSON.stringify(message) + '\n');
socket.on('close', () => app.exit(0));
socket.on('error', () => app.exit(1));
app.enableSandbox();
// Or each start fetches a dictionary from Google, also with the spell checker off
app.on('session-created', (session) => session.setSpellCheckerLanguages([]));

let page;
function open(options) {
    const allowed = new URL(options.url).href;
    Menu.setApplicationMenu(null);
    nativeTheme.themeSource = options.light ? 'light' : 'dark';
    const window = new BrowserWindow({
        title: options.title, icon: options.icon, backgroundColor: options.background,
        width: options.width, height: options.height, minWidth: options.min_width, minHeight: options.min_height,
        // A partition without "persist:" is kept in memory only
        webPreferences: { partition: 'check', sandbox: true, contextIsolation: true, nodeIntegration: false, devTools: false,
                          spellcheck: false },
    });
    page = window.webContents;
    // There is no error page: a window that never gets its page would stay empty
    let arrived = false;
    const failed = (reason) => arrived || send({ failed: reason });
    const only = (event) => {
        if (event.isMainFrame ? event.url === allowed : !/^file:/i.test(event.url)) return;
        event.preventDefault();
        if (event.isMainFrame) failed('it leads elsewhere');
    };
    page.on('will-frame-navigate', only);
    page.on('will-redirect', only);
    page.setWindowOpenHandler(() => ({ action: 'deny' }));
    page.session.on('will-download', (event) => event.preventDefault());
    page.session.setPermissionRequestHandler((contents, permission, answer) => answer(false));
    page.session.setPermissionCheckHandler(() => false);
    page.on('did-navigate', (event, url) => { arrived = true; send({ url }); });
    page.on('did-fail-load', (event, code, reason, url, isMainFrame) => isMainFrame && failed(reason));
    page.on('did-navigate-in-page', (event, url, isMainFrame) => isMainFrame && send({ url }));
    page.on('render-process-gone', () => app.exit(0));
    window.on('close', () => app.exit(0));  // at once: the page is not asked
    window.on('page-title-updated', (event) => event.preventDefault());
    send({ shown: true });
    page.loadURL(options.url).catch(() => {});
}

async function run(id, script) {
    try {
        // On the frame: WebContents would wait for the page to load
        const value = await page.mainFrame.executeJavaScript(script);
        send(typeof value === 'string' ? { id, text: value } : { id, other: true });
    } catch {
        send({ id });
    }
}

let text = '';
socket.setEncoding('utf8');
socket.on('data', async (part) => {
    text += part;
    const lines = text.split('\n');
    text = lines.pop();
    await app.whenReady();
    for (const line of lines) {
        const message = JSON.parse(line);
        if (message.close) app.exit(0);
        else if (message.url) open(message);
        else run(message.id, message.script);
    }
});
)js";

[[noreturn]] void fail(const char* what) { throw std::system_error(errno, std::generic_category(), what); }

class Fd {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() { reset(); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return fd_; }
    void reset(int fd = -1) {
        if (fd_ >= 0) ::close(fd_);
        fd_ = fd;
    }

private:
    int fd_;
};

// Chromium ends itself when it can't build its sandbox. Containers and Ubuntu 24.04 forbid the user namespaces it needs, some only
// what is done inside them, so this tries just that
bool sandbox_works() {
    const pid_t child = fork();
    if (child < 0) return false;
    if (child == 0) _exit(unshare(CLONE_NEWUSER) == 0 && unshare(CLONE_NEWPID | CLONE_NEWNET) == 0 ? 0 : 1);
    int status = 1;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

process::Environment browser_environment(const paths::fs::path& folder) {
    process::Environment env = process::host_environment();
    // Steam's overlay is preloaded into its titles, and Chromium doesn't start with it. The rest changes what the program does
    for (const char* name : {"LD_PRELOAD", "ELECTRON_RUN_AS_NODE", "NODE_OPTIONS"}) env.erase(name);
    // Chromium's certificate store and settings would stay in the home folder
    if (!env.count("XAUTHORITY")) env["XAUTHORITY"] = env["HOME"] + "/.Xauthority";
    for (const char* name : {"HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME", "XDG_DATA_HOME"}) env[name] = folder.native();
    // The Steam runtime has all it needs but GTK, which the Steam Frame package brings
    if (void* gtk = dlopen("libgtk-3.so.0", RTLD_LAZY)) {
        dlclose(gtk);
    } else {
        std::string& search = env["LD_LIBRARY_PATH"];
        search = paths::resource("tools/webview/lib").native() + (search.empty() ? "" : ":" + search);
    }
    return env;
}

class EngineWindow final : public WindowBase {
public:
    EngineWindow(const paths::fs::path& program, const Options& options) : folder_("etvr-check-") {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) fail("socketpair");
        socket_.reset(pair[0]);
        Fd theirs(pair[1]);
        wake_.reset(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
        if (wake_.get() < 0) fail("eventfd");
        // Before the control function's thread starts, which takes the mask over
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGTERM);
        sigset_t before;
        pthread_sigmask(SIG_BLOCK, &signals, &before);
        terminated_.reset(signalfd(-1, &signals, SFD_CLOEXEC));

        const paths::fs::path script = folder_.path() / "check.js";
        paths::atomic_write(script, kScript);
        std::vector<std::string> args{program.native(), "--user-data-dir=" + (folder_.path() / "profile").native(),
                                      "--ozone-platform=x11",  // as the app itself
                                      "--disable-setuid-sandbox"};
        // Then as unprotected as WebKitGTK, whose sandbox is off by default. The page is always our own service's
        if (!sandbox_works()) {
            logger.warning("the browser runs without its sandbox: this system does not allow user namespaces");
            args.push_back("--no-sandbox");
        }
        args.push_back(script.native());
        start(args, theirs.get(), before);
        send({{"title", options.title},
              {"url", options.url},
              {"icon", paths::resource("assets/images/logo.png").native()},
              {"background", fmt::format("#{:06x}", options.background & 0xFFFFFF)},
              {"light", options.light},
              {"width", options.width},
              {"height", options.height},
              {"min_width", options.min_width},
              {"min_height", options.min_height}});
    }

    ~EngineWindow() override { end_browser(); }

    // Its exit code, as Child::poll() has it
    int end_browser() {
        if (pid_ < 0) return code_;
        socket_.reset();  // it ends itself on that
        const double until = now_s() + kExitS;
        int status = 0;
        while (waitpid(pid_, &status, WNOHANG) == 0) {
            if (now_s() > until) {
                kill(pid_, SIGKILL);
                waitpid(pid_, &status, 0);
                break;
            }
            sleep_s(0.01);
        }
        pid_ = -1;
        return code_ = WIFSIGNALED(status) ? -WTERMSIG(status) : WEXITSTATUS(status);
    }

    void run_loop() {
        while (!finished()) {
            pollfd fds[] = {{wake_.get(), POLLIN, 0}, {socket_.get(), POLLIN, 0}, {terminated_.get(), POLLIN, 0}};
            if (poll(fds, 3, -1) < 0 && errno != EINTR) fail("poll");
            if (fds[0].revents) {
                eventfd_t count;
                eventfd_read(wake_.get(), &count);
            }
            std::vector<std::function<void()>> work;
            {
                std::lock_guard lock(mutex_);
                work.swap(work_);
            }
            for (const auto& item : work) item();
            if (fds[1].revents && socket_.get() >= 0) receive();
            if (fds[2].revents) {
                signalfd_siginfo info;
                if (read(terminated_.get(), &info, sizeof info) > 0) close_window();
            }
        }
    }
    void wake() override { eventfd_write(wake_.get(), 1); }
    bool was_shown() const { return shown_; }

protected:
    void on_window_thread(std::function<void()> work) override {
        {
            std::lock_guard lock(mutex_);
            work_.push_back(std::move(work));
        }
        wake();
    }
    std::optional<std::string> page_url() override { return url_; }
    void evaluate(const std::string& expression, ScriptDone done) override {
        if (socket_.get() < 0) return done({});
        scripts_[++last_id_] = std::move(done);
        send({{"id", last_id_}, {"script", expression}});
    }
    void close_window() override {
        if (socket_.get() < 0) return;
        send({{"close", true}});
        disconnect();
    }

private:
    void start(std::vector<std::string>& args, int theirs, const sigset_t& signals) {
        std::vector<std::string> variables;
        for (const auto& [name, value] : browser_environment(folder_.path())) variables.push_back(name + "=" + value);
        std::vector<char*> argv, envp;
        for (std::string& arg : args) argv.push_back(arg.data());
        for (std::string& variable : variables) envp.push_back(variable.data());
        argv.push_back(nullptr);
        envp.push_back(nullptr);
        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attributes;
        posix_spawn_file_actions_init(&actions);
        posix_spawnattr_init(&attributes);
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK);
        posix_spawnattr_setsigmask(&attributes, &signals);
        // Its number may be 0 to 2 when the app has none of these
        posix_spawn_file_actions_adddup2(&actions, theirs, kSocketInBrowser);
        posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
        for (const int fd : {1, 2}) posix_spawn_file_actions_addopen(&actions, fd, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addclosefrom_np(&actions, kSocketInBrowser + 1);
        const int code = posix_spawn(&pid_, argv[0], &actions, &attributes, argv.data(), envp.data());
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attributes);
        if (code != 0) throw std::system_error(code, std::generic_category(), "cannot start the browser");
    }

    void send(const json& message) {
        const std::string line = message.dump() + "\n";
        for (size_t sent = 0; sent < line.size();) {
            const ssize_t count = ::send(socket_.get(), line.data() + sent, line.size() - sent, MSG_NOSIGNAL);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return;  // it has ended: receive() finds out
            sent += static_cast<size_t>(count);
        }
    }

    void receive() {
        char buffer[4096];
        const ssize_t count = read(socket_.get(), buffer, sizeof buffer);
        if (count < 0 && errno == EINTR) return;
        if (count <= 0) return disconnect();
        received_.append(buffer, static_cast<size_t>(count));
        for (size_t end; (end = received_.find('\n')) != std::string::npos; received_.erase(0, end + 1))
            handle(json::parse(received_.begin(), received_.begin() + static_cast<std::ptrdiff_t>(end)));
    }

    void handle(const json& message) {
        if (message.contains("shown")) shown_ = true;
        if (message.contains("url")) url_ = message.at("url").get<std::string>();
        if (message.contains("failed")) {
            logger.warning("the page could not be loaded: {}", message.at("failed").get<std::string>());
            return disconnect();
        }
        if (!message.contains("id")) return;
        const auto script = scripts_.find(message.at("id").get<int>());
        if (script == scripts_.end()) return;
        const ScriptDone done = std::move(script->second);
        scripts_.erase(script);
        if (message.contains("text")) return done({ScriptResult::Kind::Text, message.at("text").get<std::string>()});
        done({message.contains("other") ? ScriptResult::Kind::Other : ScriptResult::Kind::Failed, ""});
    }

    void disconnect() {
        socket_.reset();
        url_.reset();
        mark_closed();
    }

    const private_files::TempDir folder_;  // the script and the browser's profile
    Fd socket_, wake_, terminated_;
    pid_t pid_ = -1;
    int code_ = 0;
    bool shown_ = false;
    std::string received_;
    std::optional<std::string> url_;
    int last_id_ = 0;
    std::map<int, ScriptDone> scripts_;
    std::mutex mutex_;
    std::vector<std::function<void()>> work_;
};

}  // namespace

void run_engine(const paths::fs::path& program, const Options& options, const std::function<void(Window&)>& control) {
    EngineWindow window(program, options);
    Worker worker(window, control);
    window.run_loop();
    worker.finish();
    if (window.was_shown()) return;
    // 127: a library is missing. 0: closed before it was there
    if (const int code = window.end_browser()) logger.warning("the browser did not start: {}", process::exit_reason(code));
    throw std::runtime_error("the browser did not start");
}

}  // namespace etvr::webview
