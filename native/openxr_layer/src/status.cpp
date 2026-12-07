#include "status.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace etvr_status {
    namespace {

        constexpr auto kCoalesce = std::chrono::milliseconds(250);

        uint32_t processId() {
#ifdef _WIN32
            return uint32_t(GetCurrentProcessId());
#else
            return uint32_t(getpid());
#endif
        }

#ifdef _WIN32
        std::wstring widen(const std::string& s) {
            if (s.empty())
                return {};
            const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
            std::wstring w(size_t(n), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
            return w;
        }
        std::string narrow(const wchar_t* w, size_t len) {
            if (!len)
                return {};
            const int n = WideCharToMultiByte(CP_UTF8, 0, w, int(len), nullptr, 0, nullptr, nullptr);
            std::string s(size_t(n), '\0');
            WideCharToMultiByte(CP_UTF8, 0, w, int(len), s.data(), n, nullptr, nullptr);
            return s;
        }
#endif

        // The status folder, created if needed; "" when there is none (then nothing is written).
        std::string statusDir() {
            if (const char* overridden = std::getenv("ETVR_XR_STATUS_DIR"); overridden && *overridden)
                return overridden;
#ifdef _WIN32
            const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
            if (!local || !*local)
                return {};
            std::wstring dir = local;
            for (const wchar_t* part : {L"\\EyeTrackVR", L"\\openxr_apps"}) {
                dir += part;
                if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
                    return {};
            }
            return narrow(dir.c_str(), dir.size());
#else
            const std::string dir = "/dev/shm/eyetrackvr_openxr_apps_" + std::to_string(getuid());
            if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST)
                return {};
            // Only our own real folder: /dev/shm is shared by every user.
            struct stat st {};
            if (lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid())
                return {};
            return dir;
#endif
        }

        void writeFile(const std::string& dir, const std::string& key, const std::string& content) {
            const std::string path = dir + "/" + key + ".json";
            const std::string temp = dir + "/" + key + ".tmp";
#ifdef _WIN32
            const std::wstring wpath = widen(path), wtemp = widen(temp);
            HANDLE file = CreateFileW(wtemp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE)
                return;
            DWORD written = 0;
            const bool ok = WriteFile(file, content.data(), DWORD(content.size()), &written, nullptr) && written == content.size();
            CloseHandle(file);
            if (!ok || !MoveFileExW(wtemp.c_str(), wpath.c_str(), MOVEFILE_REPLACE_EXISTING))
                DeleteFileW(wtemp.c_str());
#else
            const int fd = open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd < 0)
                return;
            const bool ok = write(fd, content.data(), content.size()) == ssize_t(content.size());
            close(fd);
            if (!ok || rename(temp.c_str(), path.c_str()) != 0)
                unlink(temp.c_str());
#endif
        }

        void removeFile(const std::string& dir, const std::string& key) {
            const std::string path = dir + "/" + key + ".json";
#ifdef _WIN32
            DeleteFileW(widen(path).c_str());
#else
            unlink(path.c_str());
#endif
        }

        // Heap allocated and never freed: a static std::thread still running at process exit
        // (an app that never destroys its instance) would call std::terminate.
        struct Writer {
            std::mutex lifecycle;
            std::mutex mutex;
            std::condition_variable wake;
            std::map<std::string, std::optional<std::string>> pending; // nullopt: remove
            std::thread thread;
            int live = 0;
            bool stop = false;
            bool disabled = std::getenv("ETVR_GAZE_LAYER_NO_STATUS") != nullptr;
            std::string dir;
            bool dirChecked = false;

            void run() {
                std::unique_lock lock(mutex);
                for (;;) {
                    wake.wait(lock, [&] { return stop || !pending.empty(); });
                    // Let bursts settle: a throwaway instance (QVF's probe) is gone before this.
                    if (!stop)
                        wake.wait_for(lock, kCoalesce, [&] { return stop; });
                    auto batch = std::move(pending);
                    pending.clear();
                    const bool last = stop;
                    lock.unlock();
                    if (!dirChecked) {
                        dir = statusDir();
                        dirChecked = true;
                    }
                    if (!dir.empty()) {
                        for (const auto& [key, content] : batch) {
                            if (content)
                                writeFile(dir, key, *content);
                            else
                                removeFile(dir, key);
                        }
                    }
                    lock.lock();
                    if (last && pending.empty())
                        return;
                }
            }
        };

        Writer& writer() {
            static Writer* w = new Writer;
            return *w;
        }

        void appendEscaped(std::string& out, const std::string& s) {
            out += '"';
            for (const unsigned char c : s) {
                switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out += char(c); // UTF-8 passes through; the reader decodes with replacement
                    }
                }
            }
            out += '"';
        }

    } // namespace

    void acquire() {
        Writer& w = writer();
        std::lock_guard lifecycle(w.lifecycle);
        std::lock_guard lock(w.mutex);
        if (w.disabled)
            return;
        if (w.live++ == 0 && !w.thread.joinable()) {
            w.stop = false;
            w.thread = std::thread([&w] { w.run(); });
        }
    }

    void release() {
        Writer& w = writer();
        std::lock_guard lifecycle(w.lifecycle);
        std::thread finished;
        {
            std::lock_guard lock(w.mutex);
            if (w.disabled || w.live == 0 || --w.live > 0)
                return;
            w.stop = true;
            finished = std::move(w.thread);
        }
        w.wake.notify_all();
        // Before the loader unloads this library: removals still queued are written first.
        if (finished.joinable())
            finished.join();
    }

    void post(const std::string& key, const AppReport& report) {
        Writer& w = writer();
        std::string json = toJson(report, unixMs());
        {
            std::lock_guard lock(w.mutex);
            if (w.disabled || !w.thread.joinable())
                return;
            w.pending[key] = std::move(json);
        }
        w.wake.notify_all();
    }

    void remove(const std::string& key) {
        Writer& w = writer();
        {
            std::lock_guard lock(w.mutex);
            if (w.disabled || !w.thread.joinable())
                return;
            w.pending[key] = std::nullopt;
        }
        w.wake.notify_all();
    }

    std::string newKey() {
        static std::atomic<uint32_t> counter{0};
        return std::to_string(processId()) + "-" + std::to_string(++counter);
    }

    std::string currentExePath() {
#ifdef _WIN32
        std::wstring buffer(32768, L'\0');
        const DWORD n = GetModuleFileNameW(nullptr, buffer.data(), DWORD(buffer.size()));
        return narrow(buffer.c_str(), n);
#else
        char buffer[PATH_MAX];
        const ssize_t n = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
        return n > 0 ? std::string(buffer, size_t(n)) : std::string();
#endif
    }

    int64_t unixMs() {
        using namespace std::chrono;
        return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    }

    std::string toJson(const AppReport& r, int64_t updatedUnixMs) {
        std::string out = "{\"version\":1,\"pid\":" + std::to_string(processId());
        auto str = [&](const char* name, const std::string& value) {
            out += ",\"";
            out += name;
            out += "\":";
            appendEscaped(out, value);
        };
        auto flag = [&](const char* name, bool value) {
            out += ",\"";
            out += name;
            out += value ? "\":true" : "\":false";
        };
        auto num = [&](const char* name, long long value) {
            out += ",\"";
            out += name;
            out += "\":" + std::to_string(value);
        };
        str("exe", r.exe);
        str("app", r.app);
        str("engine", r.engine);
        str("runtime", r.runtime);
        str("system", r.system);
        str("graphics", r.graphics);
        flag("eye_gaze_enabled", r.eyeGazeEnabled);
        flag("quad_views_requested", r.quadViewsRequested);
        str("gaze_source", r.gazeSource);
        flag("gaze_published", r.gazePublished);
        if (r.supportsReported < 0)
            out += ",\"supports_reported\":null";
        else
            flag("supports_reported", r.supportsReported != 0);
        flag("qvf", r.qvf);
        num("qvf_gaze_reads", (long long)r.qvfGazeReads);
        num("app_gaze_reads", (long long)r.appGazeReads);
        num("last_gaze_unix_ms", r.lastGazeUnixMs);
        num("updated_unix_ms", updatedUnixMs);
        out += "}\n";
        return out;
    }

} // namespace etvr_status
