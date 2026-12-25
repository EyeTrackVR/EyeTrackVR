#import <Cocoa/Cocoa.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include "ui/file_dialog.hpp"

namespace etvr::native {

namespace {

NSString* text(const std::string& utf8) { return [NSString stringWithUTF8String:utf8.c_str()]; }

// A sheet on the app's window. The app's own event loop runs it
class Sheet final : public FileChooser {
public:
    Sheet(NSWindow* window, const FileQuestion& question, FileChosen chosen) {
        @autoreleasepool {
            NSSavePanel* const panel = question.save ? [NSSavePanel savePanel] : [NSOpenPanel openPanel];
            panel_ = CFBridgingRetain(panel);
            panel.message = text(question.title);  // a sheet has no title bar
            if (question.save) panel.nameFieldStringValue = text(question.name);
            if (UTType* const type = [UTType typeWithFilenameExtension:text(question.extension)]) panel.allowedContentTypes = @[ type ];
            [panel beginSheetModalForWindow:window
                          completionHandler:[chosen = std::move(chosen), panel, alive = std::weak_ptr(alive_)](NSModalResponse response) {
                              if (alive.expired()) return;
                              const char* const file = response == NSModalResponseOK ? panel.URL.fileSystemRepresentation : nullptr;
                              chosen(file ? paths::fs::path(file) : paths::fs::path());
                          }];
        }
    }
    ~Sheet() override {
        alive_.reset();
        @autoreleasepool {
            NSSavePanel* const panel = (__bridge NSSavePanel*)panel_;
            if (panel.sheetParent) [panel cancel:nil];
            CFRelease(panel_);
        }
    }

private:
    CFTypeRef panel_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

}  // namespace

std::unique_ptr<FileChooser> choose_file(void* window, const FileQuestion& question, FileChosen chosen) {
    return std::make_unique<Sheet>((__bridge NSWindow*)window, question, std::move(chosen));
}

}  // namespace etvr::native
