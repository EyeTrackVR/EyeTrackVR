#include "platform/pinned_download.hpp"

#include <fstream>
#include <system_error>
#include <utility>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "platform/file_lock.hpp"
#include "platform/private_files.hpp"
#include "platform/sha256.hpp"
#include "platform/zip.hpp"

namespace etvr::pinned {
namespace {

namespace fs = paths::fs;

constexpr double kPollS = 0.25;

[[noreturn]] void cancelled() { throw http::Error(http::ErrorKind::Cancelled, "cancelled"); }

// The file's writer; every failure is an exception
std::ofstream create(const fs::path& path) {
    std::ofstream file;
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file.open(path, std::ios::binary);
    return file;
}

void download(const Release& release, const fs::path& target, const Event& cancel, const Progress& progress, http::Client& client) {
    std::ofstream file = create(target);
    Sha256 digest;
    uint64_t done = 0;
    http::Request request;
    request.url = release.url;
    request.cancel = &cancel;
    request.on_data = [&](std::string_view chunk) {
        done += chunk.size();
        if (done > release.size) throw BadDownload("the download is larger than expected");
        digest.update(chunk);
        file.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        if (progress) progress(done, release.size);
    };
    client.send(request).raise_for_status();
    file.close();
    if (done != release.size || digest.hex_digest() != release.sha256) throw BadDownload("the download does not match its checksum");
}

// The names in the archive are trusted: its checksum is pinned
void unpack(const fs::path& archive, const fs::path& folder, const Event& cancel) {
    zip::Reader reader(archive);
    for (const zip::Entry& entry : reader.entries()) {
        const fs::path target = folder / paths::from_utf8(entry.name);
        fs::create_directories(entry.directory ? target : target.parent_path());
        if (entry.directory) continue;
        std::ofstream file = create(target);
        bool program = false;
        reader.read(entry, [&, first = true](std::string_view block) mutable {
            if (cancel.is_set()) cancelled();
            if (std::exchange(first, false)) program = block.starts_with("\x7f" "ELF");
            file.write(block.data(), static_cast<std::streamsize>(block.size()));
        });
        file.close();
        if (program) fs::permissions(target, fs::perms::owner_all);
    }
}

}  // namespace

fs::path data_home() {
#ifdef _WIN32
    return paths::windows_data_home();
#else
    const std::string data = paths::env("XDG_DATA_HOME");
    return (data.empty() ? paths::home_dir() / ".local" / "share" : paths::from_utf8(data)) / "EyeTrackVR";
#endif
}

fs::path installed(const Release& release, const fs::path& home) {
    const fs::path program = home / release.name / release.program;
    std::error_code ec;
    return fs::is_regular_file(program, ec) ? program : fs::path();
}

void install(const Release& release, const fs::path& home, const Event& cancel,
                    const Progress& progress, http::Client& client) {
    private_files::make_private_directory(home);
    const fs::path lock_file = home / "install.lock";
    FileLock lock;
    for (;;) {
        const FileLock::Result result = lock.try_lock(lock_file);
        if (result == FileLock::Result::Locked) break;
        if (result == FileLock::Result::Unavailable)
            throw fs::filesystem_error("cannot lock", lock_file, std::make_error_code(std::errc::permission_denied));
        if (cancel.wait_for(kPollS)) cancelled();
    }
    if (!installed(release, home).empty()) return;
    // Older versions, and what an installation that was killed has left
    for (const fs::directory_entry& entry : fs::directory_iterator(home)) {
        if (entry.path() != lock_file) fs::remove_all(entry.path());
    }
    const private_files::TempDir work("download-", home);
    const fs::path archive = work.path() / "archive.zip", folder = work.path() / "content";
    try {
        download(release, archive, cancel, progress, client);
        unpack(archive, folder, cancel);
    } catch (const std::ios_base::failure&) {
        throw fs::filesystem_error("cannot write", folder, std::make_error_code(std::errc::io_error));
    } catch (const zip::Error& error) {
        throw BadDownload(error.what());
    }
#ifndef _WIN32
    ::sync();  // the new name must not reach the disk before the files do: nothing would ever repair them
#endif
    fs::rename(folder, home / release.name);  // only ever there when complete
}

}  // namespace etvr::pinned
