// Locks between processes: this program starts itself again to hold one
#include <cstdio>
#include <iostream>

#include "core/clock.hpp"
#include "core/paths.hpp"
#include "doctest.h"
#include "platform/file_lock.hpp"
#include "platform/named_mutex.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/process.hpp"
#include "platform/relaunch.hpp"
#include "platform/single_instance.hpp"

using namespace etvr;
using private_files::TempDir;

TEST_CASE("helper process: hold a lock until killed") {
    const std::string lock = paths::env("ETVR_TEST_HOLD_LOCK");
    if (lock.empty()) return;
    std::cout << (single_instance::acquire(paths::from_utf8(lock)) ? "held" : "refused") << std::endl;
    sleep_s(30);
}

namespace {

std::shared_ptr<process::Child> start_holder(const paths::fs::path& lock, const paths::fs::path& log) {
    process::SpawnOptions options;
    options.args = process::self_command({"--test-case=helper process*"});
    options.env = process::environment();
    options.env->insert_or_assign("ETVR_TEST_HOLD_LOCK", paths::to_utf8(lock));
    options.output_file = log;
    auto child = process::spawn(options);
    for (int i = 0; i < 1000 && paths::read_file(log).find('\n') == std::string::npos; ++i) sleep_s(0.01);
    return child;
}

}  // namespace

TEST_CASE("a second copy is refused until the first one is gone, however it ended") {
    const TempDir dir("etvr-lock-");
    const auto lock = dir.path() / "deep" / "eyetrackapp.lock";
    const auto first = start_holder(lock, dir.path() / "log");
    CHECK_FALSE(single_instance::acquire(lock));
    CHECK_FALSE(relaunch::acquire_after_relaunch([&] { return single_instance::acquire(lock); }, 0.1));
    first->kill();
    CHECK(relaunch::acquire_after_relaunch([&] { return single_instance::acquire(lock); }, 5));

    CHECK(single_instance::acquire(lock));  // asking again is not another copy
    const auto second = start_holder(lock, dir.path() / "log2");
    CHECK(paths::read_file(dir.path() / "log2").find("refused") != std::string::npos);
    second->kill();
    second->wait(5);
    single_instance::release();
    FileLock other;
    CHECK(other.try_lock(lock) == FileLock::Result::Locked);
    FileLock third;
    CHECK(third.try_lock(lock) == FileLock::Result::Busy);
    other.unlock();
    CHECK(third.try_lock(lock) == FileLock::Result::Locked);
}

TEST_CASE("a lock that can't be made never stops the app") {
    const TempDir dir("etvr-lock-");
    paths::atomic_write(dir.path() / "file", "x");
    const auto impossible = dir.path() / "file" / "eyetrackapp.lock";  // inside a file
    CHECK(FileLock().try_lock(impossible) == FileLock::Result::Unavailable);
    CHECK(single_instance::acquire(impossible));
}

TEST_CASE("the lock lives in the user's runtime folder") {
    if (!os::kIsLinux) return;
    os::set_env("XDG_STATE_HOME", "/state");
    os::set_env("XDG_RUNTIME_DIR", "/run/user/1");
    CHECK(single_instance::lock_path() == "/run/user/1/EyeTrackVR/eyetrackapp.lock");
    os::set_env("XDG_RUNTIME_DIR", "");
    CHECK(single_instance::lock_path() == "/state/EyeTrackVR/eyetrackapp.lock");
    os::set_env("XDG_STATE_HOME", "");
    CHECK(single_instance::lock_path() == paths::home_dir() / ".local/state/EyeTrackVR/eyetrackapp.lock");
}

TEST_CASE("a named mutex can be seen while it is held") {
    const std::string name = "Local\\etvr-test-" + std::to_string(process::current_pid());
    NamedMutex mutex(name);
    CHECK(mutex.acquire() == os::kIsWindows);
    CHECK(mutex.held() == os::kIsWindows);
    CHECK(NamedMutex::exists(name) == (os::kIsWindows ? std::optional(true) : std::nullopt));
    mutex.release();
    CHECK_FALSE(NamedMutex::exists(name).value_or(false));
}

TEST_CASE("a relaunch starts this program again, detached, with the extra arguments") {
    process::SpawnOptions seen;
    const auto spawner = [&](const process::SpawnOptions& options) {
        seen = options;
        return std::shared_ptr<process::Child>();
    };
    CHECK(relaunch::spawn({relaunch::kClearedArg}, spawner));
    CHECK(seen.args == process::self_command({"--relaunch", "--settings-cleared"}));
    CHECK(seen.detached);
    CHECK_FALSE(relaunch::spawn({}, [](const process::SpawnOptions&) -> std::shared_ptr<process::Child> {
        throw std::system_error(std::make_error_code(std::errc::permission_denied));
    }));
}
