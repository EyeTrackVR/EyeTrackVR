#include "platform/win_util.hpp"

#include <objbase.h>
#include <shellapi.h>

#include "platform/shell.hpp"
#include "platform/shell_detail.hpp"

namespace etvr::shell {
namespace {

// The shell expects COM on the calling thread, and a worker thread has none of its own
class Com {
public:
    Com() : started_(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) {}
    ~Com() {
        if (started_) CoUninitialize();
    }
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;

private:
    const bool started_;
};

SHELLEXECUTEINFOW open_info(const std::wstring& file, const std::wstring& arguments) {
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOASYNC;  // the calling thread may end right after
    info.lpVerb = L"open";
    info.lpFile = file.c_str();
    info.lpParameters = arguments.empty() ? nullptr : arguments.c_str();
    info.nShow = SW_SHOWNORMAL;
    return info;
}

}  // namespace

namespace detail {

bool launch_browser(const std::string& url) {
    const Com com;
    const std::wstring file = win::wide(url), none;
    SHELLEXECUTEINFOW info = open_info(file, none);
    return ShellExecuteExW(&info) != FALSE;
}

}  // namespace detail

bool run_elevated(const std::string& cmd_arguments, unsigned timeout_ms) {
    const Com com;
    const std::wstring arguments = win::wide(cmd_arguments);
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"runas";
    info.lpFile = L"cmd.exe";
    info.lpParameters = arguments.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || !info.hProcess) return false;  // declined at the prompt, or could not start
    const win::Handle process(info.hProcess);
    WaitForSingleObject(process.get(), timeout_ms);
    return true;
}

void open_file(const std::filesystem::path& file, const std::string& arguments) {
    const Com com;
    const std::wstring name = file.wstring(), parameters = win::wide(arguments);
    SHELLEXECUTEINFOW info = open_info(name, parameters);
    if (ShellExecuteExW(&info)) return;
    const DWORD error = GetLastError();
    throw std::system_error(error == ERROR_CANCELLED ? std::make_error_code(std::errc::operation_canceled) : win::error_code(error),
                            paths::to_utf8(file));
}

}  // namespace etvr::shell
