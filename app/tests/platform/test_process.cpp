#include <atomic>
#include <csignal>
#include <fstream>
#include <thread>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#include "core/clock.hpp"
#include "core/paths.hpp"
#include "doctest.h"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/process.hpp"

using namespace etvr;
using process::Environment;
using private_files::TempDir;

namespace {

// The same small programs on every system
std::vector<std::string> script(const std::string& posix, const std::string& windows) {
    if (os::kIsWindows) return {"cmd", "/d", "/c", windows};
    return {"/bin/sh", "-c", posix};
}
std::vector<std::string> sleeper() { return script("exec sleep 30", "ping -n 30 127.0.0.1 >nul"); }

}  // namespace

TEST_CASE("a Windows command line is quoted as Windows programs split it") {
    // Values from Python's subprocess.list2cmdline
    const std::pair<std::vector<std::string>, std::string> cases[] = {
        {{"C:\\Program Files\\EyeTrackVR\\EyeTrackApp.exe", "--background"}, R"("C:\Program Files\EyeTrackVR\EyeTrackApp.exe" --background)"},
        {{"a b c", "d", "e"}, R"("a b c" d e)"},
        {{"ab\"c", "\\", "d"}, R"(ab\"c \ d)"},
        {{"a\\\\\\b", "de fg", "h"}, R"(a\\\b "de fg" h)"},
        {{"a\\\"b", "c", "d"}, R"(a\\\"b c d)"},
        {{"a\\\\b c", "d e\\"}, R"("a\\b c" "d e\\")"},
        {{"ab", ""}, R"(ab "")"},
    };
    for (const auto& [args, line] : cases) CHECK(process::windows_command_line(args) == line);
}

TEST_CASE("run hands over input, environment and folder, and brings back both outputs and the code") {
    const TempDir dir("etvr-process-");
    process::RunOptions options;
    options.capture = true;
    options.env = process::environment();
    options.env->insert_or_assign("ETVR_TEST", "gr\xC3\xBC\xC3\x9F");
    options.directory = dir.path();
    std::ofstream(dir.path() / "here.txt") << "x";
    options.input = "typed\n";
    const auto result = process::run(
        script("cat; printf \"$ETVR_TEST\"; ls; echo oops >&2; exit 3", "more & dir /b & echo oops 1>&2 & exit 3"), options);
    CHECK(result.code == 3);
    CHECK_FALSE(result.timed_out);
    CHECK(result.out.find("typed") == 0);
    CHECK(result.out.find("here.txt") != std::string::npos);
    CHECK(result.err.find("oops") == 0);
    if (!os::kIsWindows) CHECK(result.out.find("gr\xC3\xBC\xC3\x9F") != std::string::npos);
}

TEST_CASE("run ends a program that takes too long, or once it is cancelled, and keeps what it said") {
    process::RunOptions options;
    options.capture = true;
    options.timeout_s = 0.4;
    const auto talker = script("echo started; exec sleep 30", "echo started& ping -n 30 127.0.0.1 >nul");
    double start = now_s();
    auto result = process::run(talker, options);
    CHECK(result.timed_out);
    CHECK(result.out.find("started") == 0);
    CHECK(now_s() - start < 5);

    Event cancel;
    options.cancel = &cancel;
    options.timeout_s = 30;
    options.capture = false;
    std::thread canceller([&] {
        sleep_s(0.1);
        cancel.set();
    });
    start = now_s();
    result = process::run(talker, options);
    canceller.join();
    CHECK(result.timed_out);
    CHECK(now_s() - start < 5);
}

#ifndef _WIN32
TEST_CASE("large input and output don't block each other, and a program that reads nothing doesn't end the app") {
    process::RunOptions options;
    options.capture = true;
    options.input.assign(3'000'000, 'x');
    const auto echoed = process::run({"cat"}, options);
    CHECK(echoed.code == 0);
    CHECK(echoed.out == options.input);
    CHECK(process::run({"true"}, options).code == 0);  // closes its input at once: SIGPIPE territory
}

TEST_CASE("a child gets no descriptors but its own three") {
    const TempDir dir("etvr-process-");
    std::ofstream(dir.path() / "secret") << "x";
    const int leaky = open((dir.path() / "secret").c_str(), 0);  // without O_CLOEXEC
    REQUIRE(leaky > 2);
    process::RunOptions options;
    options.capture = true;
    const auto result = process::run({"/bin/sh", "-c", "[ -e /dev/fd/2 ] && [ ! -e /dev/fd/" + std::to_string(leaky) + " ] && echo closed"}, options);
    close(leaky);
    CHECK(result.out == "closed\n");
}

TEST_CASE("a killed child reports its signal") {
    process::SpawnOptions options;
    options.args = sleeper();
    options.detached = true;
    const auto child = process::spawn(options);
    CHECK(getsid(child->pid()) == child->pid());  // outlives this session
    child->terminate();
    const auto code = child->wait(5);
    REQUIRE(code);
    CHECK(*code == -SIGTERM);
    CHECK(process::exit_reason(*code) == "killed by SIGTERM");
    child->kill();  // ended already: nothing happens
}

TEST_CASE("stop kills a child that ignores the request") {
    process::SpawnOptions options;
    options.args = {"/bin/sh", "-c", "trap '' TERM; echo ready; while :; do sleep 0.05; done"};
    const TempDir dir("etvr-process-");
    options.output_file = dir.path() / "log";
    const auto child = process::spawn(options);
    for (int i = 0; i < 200 && paths::read_file(options.output_file) != "ready\n"; ++i) sleep_s(0.01);
    process::stop(*child, 0.2);
    CHECK(child->poll() == -SIGKILL);
}
#endif

TEST_CASE("spawn writes the output to a file, and pid and exit code are right") {
    const TempDir dir("etvr-process-");
    process::SpawnOptions options;
    options.args = script("echo out; echo err >&2; exit 7", "echo out& echo err 1>&2& exit 7");
    options.output_file = dir.path() / "log.txt";
    std::ofstream(options.output_file) << "what an earlier run left, which is longer";
    const auto child = process::spawn(options);
    CHECK(child->wait(10) == 7);
    const std::string log = paths::read_file(options.output_file);
    CHECK(log.find("out") == 0);
    CHECK(log.find("err") != std::string::npos);
    CHECK(log.find("earlier") == std::string::npos);
    CHECK(process::exit_reason(7) == "exit code 7");
}

TEST_CASE("a running child is alive, waits time out, and it is gone after stop") {
    process::SpawnOptions options;
    options.args = sleeper();
    const auto child = process::spawn(options);
    CHECK(process::pid_alive(child->pid()));
    CHECK_FALSE(child->poll());
    CHECK_FALSE(child->wait(0.05));
    // Another thread may wait while this one stops it
    std::atomic<bool> ended{false};
    std::thread waiter([&] { ended = child->wait(-1).has_value(); });
    process::stop(*child, 2);
    waiter.join();
    CHECK(ended);
    CHECK_FALSE(process::pid_alive(child->pid()));
}

TEST_CASE("a program that isn't there is told apart, and commands can't be cut short by a NUL") {
    const auto code_of = [](std::vector<std::string> args) {
        try {
            process::SpawnOptions options;
            options.args = std::move(args);
            process::spawn(options);
        } catch (const std::system_error& e) {
            return e.code();
        }
        return std::error_code();
    };
    CHECK(code_of({"etvr-no-such-program"}) == std::errc::no_such_file_or_directory);
    CHECK(code_of({(paths::exe_dir() / "etvr-no-such-program").string()}) == std::errc::no_such_file_or_directory);
    CHECK(code_of({}) == std::errc::invalid_argument);
    CHECK(code_of({"echo", std::string("a\0b", 3)}) == std::errc::invalid_argument);
}

TEST_CASE("this process can be looked up") {
    CHECK(process::pid_alive(process::current_pid()));
    CHECK_FALSE(process::pid_alive(0));
    CHECK_FALSE(process::pid_alive(-1));
    CHECK_FALSE(process::running("etvr-no-such-program").value_or(false));
    if (os::kIsMac) {
        CHECK_FALSE(process::running("launchd"));
        CHECK(process::executable_of(process::current_pid()).empty());
        return;
    }
    CHECK(paths::from_utf8(process::executable_of(process::current_pid())) == paths::exe_path());
    CHECK(process::running("test_platform") == true);
    CHECK(process::executable_of(-1).empty());
    CHECK(process::modules_of(process::current_pid()).has_value() == os::kIsWindows);
}

#ifndef _WIN32
TEST_CASE("programs are found in PATH only when they can run") {
    const TempDir dir("etvr-which-");
    std::ofstream(dir.path() / "tool") << "#!/bin/sh\nexit 5\n";
    std::filesystem::create_directory(dir.path() / "folder");
    const std::string before = paths::env("PATH");
    os::set_env("PATH", dir.path().native() + ":" + before);
    CHECK_FALSE(process::find_executable("tool"));
    CHECK_FALSE(process::find_executable("folder"));
    std::filesystem::permissions(dir.path() / "tool", std::filesystem::perms::owner_all);
    CHECK(process::find_executable("tool") == dir.path() / "tool");
    CHECK(process::find_executable((dir.path() / "tool").native()) == dir.path() / "tool");
    CHECK(process::run({"tool"}).code == 5);
    // With an environment of its own, that one's PATH counts
    process::RunOptions options;
    options.env = Environment{{"PATH", "/bin:/usr/bin"}};
    CHECK_THROWS_AS(process::run({"tool"}, options), std::system_error);
    os::set_env("PATH", before);
}

TEST_CASE("system programs don't get this app's libraries") {
    const TempDir dir("etvr-bundle-");
    const std::string bundle = dir.path().native();
    const std::string own = bundle + ":" + bundle + "/lib";
    const auto cleaned = [&](Environment env) { return process::without_bundled_libraries(std::move(env), dir.path()); };
    // The user's own path survives
    CHECK(cleaned({{"LD_LIBRARY_PATH", own}, {"LD_LIBRARY_PATH_ORIG", "/opt/lib"}, {"A", "b"}}) ==
          Environment{{"LD_LIBRARY_PATH", "/opt/lib"}, {"A", "b"}});
    // Started without one: none at all
    CHECK(cleaned({{"LD_LIBRARY_PATH", own}}).empty());
    // A second start saved the app's folder as the original
    CHECK(cleaned({{"LD_LIBRARY_PATH_ORIG", bundle + ":/opt/lib::/usr/lib"}}) == Environment{{"LD_LIBRARY_PATH", "/opt/lib:/usr/lib"}});
    // A folder that only starts with the same letters is another one
    CHECK(cleaned({{"LD_LIBRARY_PATH", bundle + "-other"}}) == Environment{{"LD_LIBRARY_PATH", bundle + "-other"}});
}
#endif
