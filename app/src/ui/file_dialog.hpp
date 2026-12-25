// The system's dialogs for choosing one file. The app goes on while one is open (cui_app_file_dialog stops it)
#pragma once
#include <cui/cui.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "core/paths.hpp"

namespace etvr {

struct FileQuestion {
    bool save = false;  // else an existing file to open
    std::string title;
    std::string name;       // save: the suggested file name
    std::string type_name;  // what the files are, for the list of types
    std::string extension;  // without a dot. save: added to a name without one
};

// UI thread only
class FileDialog {
public:
    FileDialog();
    // Closes an open one without an answer
    ~FileDialog();
    FileDialog(const FileDialog&) = delete;

    // Does nothing while one is open. answer runs on the UI thread, and only when a file was chosen
    void ask(FileQuestion question, std::function<void(const paths::fs::path& file)> answer);
    bool open() const;
    // Call it every frame: where the system has no dialog, this draws one that asks for the path
    void frame(cui_ctx* ctx);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

namespace native {

// An open dialog of the system. Destroying it closes the dialog
class FileChooser {
public:
    virtual ~FileChooser() = default;
};
// nullopt: the system has no such dialog. An empty path: the user closed it
using FileChosen = std::function<void(std::optional<paths::fs::path> file)>;
// window: cui_app_native_window()'s. chosen runs once, on any thread, but never after the chooser is destroyed
std::unique_ptr<FileChooser> choose_file(void* window, const FileQuestion& question, FileChosen chosen);

}  // namespace native
}  // namespace etvr
