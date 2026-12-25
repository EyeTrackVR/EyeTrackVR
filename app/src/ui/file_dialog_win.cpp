#include "platform/win_util.hpp"  // before windows.h: it brings winsock2.h

#include <shobjidl.h>

#include <atomic>
#include <system_error>
#include <thread>
#include <utility>

#include "core/log.hpp"
#include "ui/file_dialog.hpp"

namespace etvr::native {

namespace {

const log::Logger logger("ui");

template <class T>
struct Released {
    T* ptr = nullptr;
    Released() = default;
    Released(const Released&) = delete;
    ~Released() {
        if (ptr) ptr->Release();
    }
    T* operator->() const { return ptr; }
};

void check(HRESULT result) {
    if (FAILED(result)) throw std::system_error(static_cast<int>(result), std::system_category());
}

paths::fs::path show(HWND window, const FileQuestion& question) {
    Released<IFileDialog> dialog;
    check(CoCreateInstance(question.save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileDialog,
                           reinterpret_cast<void**>(&dialog.ptr)));
    const std::wstring title = win::wide(question.title), name = win::wide(question.name), type = win::wide(question.type_name),
                       extension = win::wide(question.extension), pattern = L"*." + extension;
    const COMDLG_FILTERSPEC types[] = {{type.c_str(), pattern.c_str()}};
    FILEOPENDIALOGOPTIONS options = 0;
    check(dialog->GetOptions(&options));
    check(dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR));
    check(dialog->SetTitle(title.c_str()));
    check(dialog->SetFileTypes(1, types));
    check(dialog->SetDefaultExtension(extension.c_str()));
    if (question.save) check(dialog->SetFileName(name.c_str()));
    const HRESULT shown = dialog->Show(window);
    if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return {};
    check(shown);
    Released<IShellItem> item;
    check(dialog->GetResult(&item.ptr));
    wchar_t* file = nullptr;
    check(item->GetDisplayName(SIGDN_FILESYSPATH, &file));
    const paths::fs::path chosen(file);
    CoTaskMemFree(file);
    return chosen;
}

std::optional<paths::fs::path> ask(HWND window, const FileQuestion& question) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return std::nullopt;
    std::optional<paths::fs::path> file;
    try {
        file = show(window, question);
    } catch (const std::exception& e) {
        logger.warning("No file dialog: {}", e.what());
    }
    CoUninitialize();
    return file;
}

BOOL CALLBACK close_window(HWND window, LPARAM) {
    if (IsWindowVisible(window)) PostMessageW(window, WM_COMMAND, IDCANCEL, 0);
    return TRUE;
}

// The dialog has a message loop of its own on this thread, so the app's goes on
class Waiting final : public FileChooser {
public:
    Waiting(HWND window, FileQuestion question, FileChosen chosen)
        : thread_([this, window, question = std::move(question), chosen = std::move(chosen)] {
              id_ = GetCurrentThreadId();
              std::optional<paths::fs::path> file = ask(window, question);
              if (!closed_) chosen(std::move(file));
              SetEvent(ended_.get());
          }) {}
    ~Waiting() override {
        closed_ = true;
        // The dialog sends messages to the app's window while it closes: answer them, or both wait forever
        HANDLE ended = ended_.get();
        while (MsgWaitForMultipleObjects(1, &ended, FALSE, 50, QS_SENDMESSAGE) != WAIT_OBJECT_0) {
            MSG message;
            PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
            if (const DWORD id = id_) EnumThreadWindows(id, close_window, 0);
        }
        thread_.join();
    }

private:
    const win::Handle ended_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::atomic<DWORD> id_{0};
    std::atomic<bool> closed_{false};
    std::thread thread_;  // last: it uses the others
};

}  // namespace

std::unique_ptr<FileChooser> choose_file(void* window, const FileQuestion& question, FileChosen chosen) {
    return std::make_unique<Waiting>(static_cast<HWND>(window), question, std::move(chosen));
}

}  // namespace etvr::native
