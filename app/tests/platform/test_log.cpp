// The log file, which bug reports carry. Here because one test needs a process of its own
#include <csignal>
#include <cstdlib>
#include <thread>

#include "core/log.hpp"
#include "core/paths.hpp"
#include "doctest.h"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/process.hpp"

using namespace etvr;
namespace fs = etvr::paths::fs;

namespace {

const char* const kHomes[] = {"HOME", "LOCALAPPDATA", "XDG_STATE_HOME"};
const log::Logger logger("test");

// Those of the session at path, beside it: on Linux that folder is next to the test program
std::vector<fs::path> files_of(const fs::path& path) {
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(path.parent_path()))
        if (paths::to_utf8(entry.path().filename()).starts_with(paths::to_utf8(path.filename()))) files.push_back(entry.path());
    return files;
}

}  // namespace

TEST_CASE("helper process: crash") {
    const std::string note = paths::env("ETVR_TEST_CRASH");
    if (note.empty()) return;
    paths::atomic_write(paths::from_utf8(note), paths::to_utf8(log::setup("EyeTrackVR")));
#ifndef _WIN32
    std::signal(SIGABRT, [](int) { std::_Exit(3); });  // or macOS writes a crash report to the real home
#endif
    std::thread([] { throw std::runtime_error("no such luck"); }).join();
}

TEST_CASE("the log says what a crash was") {
    const private_files::TempDir home("etvr-log-");
    const fs::path note = home.path() / "note";
    process::RunOptions options;
    options.env = process::environment();
    options.env->insert_or_assign("ETVR_TEST_CRASH", paths::to_utf8(note));
    for (const char* name : kHomes) options.env->insert_or_assign(name, paths::to_utf8(home.path()));
    CHECK(process::run(process::self_command({"--test-case=helper process: crash"}), options).code != 0);
    const fs::path file = paths::from_utf8(paths::read_file(note));
    CHECK(paths::read_file(file).find("CRITICAL [") != std::string::npos);
    CHECK(paths::read_file(file).find("Unhandled exception: ") != std::string::npos);
#ifndef _MSC_VER  // may not know which exception it was on another thread
    CHECK(paths::read_file(file).find("Unhandled exception: no such luck") != std::string::npos);
#endif
    fs::remove(file);
}

TEST_CASE("the log starts with what came before it, ends old sessions and stays within its size") {
    const private_files::TempDir home("etvr-log-");
    for (const char* name : kHomes) os::set_env(name, paths::to_utf8(home.path()));
    logger.info("before the file");
    const fs::path old = log::directory() / "eyetrackapp-20010101-000000.log";
    std::vector<fs::path> sessions;  // two just before the new one, two after it: logs of other runs may lie there
    for (int i = 0; i < 4; ++i) {
        sessions.push_back(log::directory() / ("eyetrackapp-2002010" + std::to_string(i + 1) + "-000000.log"));
        paths::atomic_write(sessions[i], "x");
        fs::last_write_time(sessions[i], fs::file_time_type::clock::now() + std::chrono::minutes(2 * i - 3));
    }
    paths::atomic_write(old, "x");
    paths::atomic_write(fs::path(old) += ".1", "x");
    fs::last_write_time(old, fs::file_time_type::clock::now() - std::chrono::hours(1000));

    const fs::path file = log::setup("EyeTrackVR");
    CHECK(log::current_log_path() == file);
    CHECK(files_of(old).empty());
    for (int i = 0; i < 4; ++i) CHECK(fs::exists(sessions[i]) == (i >= 2));  // three are kept, with the new one
    for (const fs::path& session : sessions) fs::remove(session);
    CHECK(paths::read_file(file).find("before the file") != std::string::npos);
    for (int i = 0; i < 25; ++i) logger.debug("{}{}", i, std::string(1 << 20, '.'));
    const auto files = files_of(file);
    CHECK(files.size() == 4);  // itself and .1 to .3
    for (const fs::path& part : files) CHECK(fs::file_size(part) <= 5 * 1024 * 1024);
    CHECK(paths::read_file(file).find("24...") != std::string::npos);
    log::shutdown();
    for (const fs::path& part : files) fs::remove(part);
}
