#include "platform/win_util.hpp"

#include <aclapi.h>
#include <sddl.h>

#include <algorithm>
#include <vector>

#include "platform/private_files.hpp"
#include "platform/private_files_detail.hpp"

namespace etvr::private_files {
namespace {

struct LocalFreer {
    void operator()(void* memory) const { LocalFree(memory); }
};
using Descriptor = std::unique_ptr<void, LocalFreer>;

[[noreturn]] void fail(const char* what, const std::filesystem::path& path, std::error_code error = win::last_error()) {
    throw std::filesystem::filesystem_error(what, path, error);
}

std::wstring owner_sid() {
    HANDLE opened = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &opened)) return {};
    const win::Handle token(opened);
    DWORD size = 0;
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    std::vector<char> buffer(size);
    if (size == 0 || !GetTokenInformation(token.get(), TokenUser, buffer.data(), size, &size)) return {};
    wchar_t* text = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &text)) return {};
    const std::unique_ptr<wchar_t, LocalFreer> owned(text);
    return text;
}

// Full access for this user and SYSTEM, nobody else, nothing inherited. A folder's entries pass on to what is made in it
Descriptor private_descriptor(const std::filesystem::path& path, bool directory) {
    const std::wstring sid = owner_sid();
    const std::wstring flags = directory ? L"OICI" : L"";
    const std::wstring sddl = L"D:P(A;" + flags + L";FA;;;" + sid + L")(A;" + flags + L";FA;;;SY)";
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (sid.empty() || !ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
        fail("cannot restrict access", path);
    }
    return Descriptor(descriptor);
}

}  // namespace

void restrict_access(const std::filesystem::path& path, bool directory) {
    const Descriptor descriptor = private_descriptor(path, directory);
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    if (!GetSecurityDescriptorDacl(descriptor.get(), &present, &dacl, &defaulted)) fail("cannot restrict access", path);
    std::wstring name = path.wstring();
    const DWORD error = SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                              nullptr, nullptr, dacl, nullptr);
    if (error != ERROR_SUCCESS) fail("cannot restrict access", path, win::error_code(error));
}

namespace detail {

void create_private_file(const std::filesystem::path& path, std::string_view data) {
    const Descriptor descriptor = private_descriptor(path, false);
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor.get(), FALSE};
    win::Handle file = win::own(CreateFileW(path.c_str(), GENERIC_WRITE, 0, &attributes, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) fail("cannot create", path);
    bool ok = true;
    while (ok && !data.empty()) {
        DWORD written = 0;
        ok = WriteFile(file.get(), data.data(), static_cast<DWORD>(std::min<size_t>(data.size(), 1u << 30)), &written, nullptr);
        data.remove_prefix(written);
    }
    ok = ok && FlushFileBuffers(file.get());
    if (ok) return;
    const std::error_code error = win::last_error();
    file.reset();
    DeleteFileW(path.c_str());
    fail("cannot write", path, error);
}

std::error_code create_private_directory(const std::filesystem::path& path) {
    const Descriptor descriptor = private_descriptor(path, true);
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor.get(), FALSE};
    return CreateDirectoryW(path.c_str(), &attributes) ? std::error_code() : win::last_error();
}

}  // namespace detail
}  // namespace etvr::private_files
