#include "platform/win_util.hpp"

#include <tlhelp32.h>

#include <algorithm>
#include <array>
#include <cwctype>
#include <limits>

#include "core/clock.hpp"
#include "platform/process_detail.hpp"

namespace etvr::process {
namespace {

using win::Handle;

[[noreturn]] void fail(const std::string& what, DWORD code = GetLastError()) { throw std::system_error(win::error_code(code), what); }

class WindowsChild final : public Child {
public:
    WindowsChild(Handle process, int pid) : process_(std::move(process)), pid_(pid) {}
    int pid() const override { return pid_; }
    std::optional<int> poll() override { return wait(0); }
    std::optional<int> wait(double timeout_s) override {
        if (WaitForSingleObject(process_.get(), win::wait_ms(timeout_s)) != WAIT_OBJECT_0) return std::nullopt;
        DWORD code = 0;
        GetExitCodeProcess(process_.get(), &code);
        return static_cast<int>(code);
    }
    void terminate() override { TerminateProcess(process_.get(), 1); }  // fails harmlessly once it has ended
    void kill() override { terminate(); }

private:
    const Handle process_;
    const int pid_;
};

SECURITY_ATTRIBUTES inheritable() { return {sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE}; }

Handle open_inheritable(const std::wstring& path, DWORD access, DWORD creation) {
    SECURITY_ATTRIBUTES attributes = inheritable();
    Handle file = win::own(CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &attributes, creation,
                                       FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) fail(win::utf8(path));
    return file;
}
Handle open_null(DWORD access) { return open_inheritable(L"NUL", access, OPEN_EXISTING); }

// The child's end can be inherited, ours can't
struct Pipe {
    Handle read, write;
    Pipe() = default;
    explicit Pipe(bool child_reads) {
        SECURITY_ATTRIBUTES attributes = inheritable();
        HANDLE ends[2];
        if (!CreatePipe(&ends[0], &ends[1], &attributes, 65536)) fail("pipe");
        read = Handle(ends[0]);
        write = Handle(ends[1]);
        SetHandleInformation((child_reads ? write : read).get(), HANDLE_FLAG_INHERIT, 0);
    }
};

std::wstring environment_block(const Environment& env) {
    std::wstring block;
    for (const auto& [name, value] : env) block += win::wide(name + "=" + value) + L'\0';
    return block + (block.empty() ? std::wstring(2, L'\0') : std::wstring(1, L'\0'));
}

std::shared_ptr<WindowsChild> start(const std::vector<std::string>& args, const std::optional<Environment>& env,
                                    const std::filesystem::path& directory, bool detached, HANDLE in, HANDLE out, HANDLE err) {
    detail::check_command(args);
    // A bare name is looked up here, as CreateProcess would try the working directory before PATH
    std::wstring program;
    if (args[0].find_first_of("\\/:") == std::string::npos) {
        const auto found = find_executable(args[0]);
        if (!found) fail(args[0], ERROR_FILE_NOT_FOUND);
        program = found->wstring();
    }
    std::wstring line = win::wide(windows_command_line(args));
    std::wstring block = env ? environment_block(*env) : std::wstring();

    // Only these handles go to the child, not every inheritable one of this process
    HANDLE handles[] = {in, out, err};
    const size_t handle_count = err == out ? 2 : 3;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> storage(size);
    STARTUPINFOEXW info{};
    info.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(info.lpAttributeList, 1, 0, &size)) fail(args[0]);
    const std::unique_ptr<_PROC_THREAD_ATTRIBUTE_LIST, void (*)(LPPROC_THREAD_ATTRIBUTE_LIST)> cleanup(info.lpAttributeList,
                                                                                                       [](auto* list) { DeleteProcThreadAttributeList(list); });
    if (!UpdateProcThreadAttribute(info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, handle_count * sizeof(HANDLE), nullptr,
                                   nullptr)) {
        fail(args[0]);
    }
    info.StartupInfo.cb = sizeof(info);
    info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    info.StartupInfo.hStdInput = in;
    info.StartupInfo.hStdOutput = out;
    info.StartupInfo.hStdError = err;
    const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT |
                        (detached ? DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP : CREATE_NO_WINDOW);
    PROCESS_INFORMATION started{};
    if (!CreateProcessW(program.empty() ? nullptr : program.c_str(), line.data(), nullptr, nullptr, TRUE, flags, env ? block.data() : nullptr,
                        directory.empty() ? nullptr : directory.c_str(), &info.StartupInfo, &started)) {
        fail(args[0]);
    }
    CloseHandle(started.hThread);
    return std::make_shared<WindowsChild>(Handle(started.hProcess), static_cast<int>(started.dwProcessId));
}

// Appends what is there, up to 1 MB, so that a program that never stops writing can't hold it past the deadline. Closes the
// pipe at its end. True when something came
bool drain(Handle& pipe, std::string& out) {
    bool any = false;
    std::array<char, 65536> buffer;
    DWORD waiting = 0;
    for (int reads = 0; pipe && reads < 16; ++reads) {
        if (!PeekNamedPipe(pipe.get(), nullptr, 0, nullptr, &waiting, nullptr)) {
            pipe.reset();
            break;
        }
        if (waiting == 0) break;
        DWORD count = 0;
        if (!ReadFile(pipe.get(), buffer.data(), std::min<DWORD>(waiting, static_cast<DWORD>(buffer.size())), &count, nullptr)) {
            pipe.reset();
            break;
        }
        out.append(buffer.data(), count);
        any = true;
    }
    return any;
}

template <class Entry, class First, class Next, class Visit>
void walk(HANDLE snapshot, First first, Next next, Visit visit) {
    Entry entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL ok = first(snapshot, &entry); ok; ok = next(snapshot, &entry)) visit(entry);
}

Handle open_process(int pid) {
    return pid > 0 ? Handle(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid))) : Handle();
}

}  // namespace

int current_pid() { return static_cast<int>(GetCurrentProcessId()); }

std::vector<std::string> list_names() {
    std::vector<std::string> names;
    const Handle snapshot = win::own(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (snapshot) {
        walk<PROCESSENTRY32W>(snapshot.get(), Process32FirstW, Process32NextW,
                              [&](const PROCESSENTRY32W& entry) { names.push_back(win::utf8(entry.szExeFile)); });
    }
    return names;
}

bool pid_alive(int pid) {
    if (pid <= 0) return false;
    const Handle process = open_process(pid);
    if (!process) return GetLastError() == ERROR_ACCESS_DENIED;  // it exists
    DWORD code = 0;
    return GetExitCodeProcess(process.get(), &code) && code == STILL_ACTIVE;
}

std::string executable_of(int pid) {
    const Handle process = open_process(pid);
    if (!process) return "";
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process.get(), 0, path.data(), &size)) return "";
    path.resize(size);
    return win::utf8(path);
}

std::optional<std::set<std::string>> modules_of(int pid) {
    if (pid <= 0) return std::nullopt;
    Handle snapshot;
    for (int attempt = 0; attempt < 5 && !snapshot; ++attempt) {
        snapshot = win::own(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, static_cast<DWORD>(pid)));
        if (!snapshot && GetLastError() != ERROR_BAD_LENGTH) break;  // bad length: the list changed under us, ask again
    }
    if (!snapshot) return std::nullopt;
    std::set<std::string> modules;
    walk<MODULEENTRY32W>(snapshot.get(), Module32FirstW, Module32NextW, [&](const MODULEENTRY32W& entry) {
        std::wstring name = entry.szModule;
        std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
        modules.insert(win::utf8(name));
    });
    return modules;
}

Environment environment() {
    Environment env;
    const std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)> block(GetEnvironmentStringsW(), FreeEnvironmentStringsW);
    for (const wchar_t* variable = block.get(); variable && *variable; variable += std::wcslen(variable) + 1) {
        const std::wstring_view text(variable);
        const size_t equals = text.find(L'=', 1);  // drive folders are stored as "=C:"
        if (text[0] == L'=' || equals == std::wstring_view::npos) continue;
        // Names ignore case here: upper case, as Python's os.environ has them, so that a lookup finds "Path"
        std::string name = win::utf8(text.substr(0, equals));
        std::transform(name.begin(), name.end(), name.begin(), [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 32) : c; });
        env.emplace(std::move(name), win::utf8(text.substr(equals + 1)));
    }
    return env;
}

std::shared_ptr<Child> spawn(const SpawnOptions& options) {
    const Handle in = open_null(GENERIC_READ);
    const Handle out = options.output_file.empty() ? open_null(GENERIC_WRITE)
                                                   : open_inheritable(options.output_file.wstring(), GENERIC_WRITE, CREATE_ALWAYS);
    return start(options.args, options.env, options.directory, options.detached, in.get(), out.get(), out.get());
}

RunResult run(const std::vector<std::string>& args, const RunOptions& options) {
    const double deadline = options.timeout_s < 0 ? std::numeric_limits<double>::infinity() : now_s() + options.timeout_s;
    Pipe in, out, err;
    if (options.input.empty()) {
        in.read = open_null(GENERIC_READ);
    } else {
        in = Pipe(true);
        DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;  // a full pipe must not block past the deadline
        SetNamedPipeHandleState(in.write.get(), &mode, nullptr, nullptr);
    }
    if (options.capture) {
        out = Pipe(false);
        err = Pipe(false);
    } else {
        out.write = open_null(GENERIC_WRITE);
        err.write = open_null(GENERIC_WRITE);
    }
    const auto child = start(args, options.env, options.directory, false, in.read.get(), out.write.get(), err.write.get());
    in.read.reset();
    out.write.reset();
    err.write.reset();

    RunResult result;
    size_t written = 0;
    DWORD pause_ms = 1;
    while (in.write || out.read || err.read) {
        if (now_s() >= deadline || (options.cancel && options.cancel->is_set())) break;
        bool moved = drain(out.read, result.out);
        moved = drain(err.read, result.err) || moved;
        if (in.write) {
            DWORD count = 0;
            const DWORD size = static_cast<DWORD>(std::min<size_t>(options.input.size() - written, 4096));
            const bool open = WriteFile(in.write.get(), options.input.data() + written, size, &count, nullptr);  // 0 bytes when full
            written += count;
            moved = moved || count > 0;
            if (!open || written == options.input.size()) in.write.reset();
        }
        pause_ms = moved ? 1 : std::min<DWORD>(pause_ms * 2, 16);
        if (!moved) Sleep(pause_ms);
    }
    in.write.reset();
    detail::finish(*child, deadline, options.cancel, result);
    if (result.timed_out) {  // what came just before the end
        drain(out.read, result.out);
        drain(err.read, result.err);
    }
    return result;
}

}  // namespace etvr::process
