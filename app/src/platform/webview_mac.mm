#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

#include <memory>
#include <stdexcept>

#include "platform/webview.hpp"
#include "platform/webview_worker.hpp"

// Keeps the page inside the window: no other windows, no downloads, no file addresses
@interface EtvrWebViewDelegate : NSObject <WKNavigationDelegate, WKUIDelegate, NSWindowDelegate>
@property(nonatomic, copy) void (^closed)(void);
@end

@implementation EtvrWebViewDelegate
- (void)webView:(WKWebView*)view
    decidePolicyForNavigationAction:(WKNavigationAction*)action
                    decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
    NSString* scheme = action.request.URL.scheme.lowercaseString;
    BOOL download = NO;
    if (@available(macOS 11.3, *)) download = action.shouldPerformDownload;
    decide(download || [scheme isEqualToString:@"file"] ? WKNavigationActionPolicyCancel : WKNavigationActionPolicyAllow);
}
- (void)webView:(WKWebView*)view
    decidePolicyForNavigationResponse:(WKNavigationResponse*)response
                      decisionHandler:(void (^)(WKNavigationResponsePolicy))decide {
    decide(response.canShowMIMEType ? WKNavigationResponsePolicyAllow : WKNavigationResponsePolicyCancel);
}
- (WKWebView*)webView:(WKWebView*)view
    createWebViewWithConfiguration:(WKWebViewConfiguration*)configuration
               forNavigationAction:(WKNavigationAction*)action
                    windowFeatures:(WKWindowFeatures*)features {
    return nil;
}
- (void)windowWillClose:(NSNotification*)notification {
    if (self.closed) self.closed();
}
@end

// Without the page's context menu, whose Reload and Download entries lead away from the check
@interface EtvrWebView : WKWebView
@end

@implementation EtvrWebView
- (void)willOpenMenu:(NSMenu*)menu withEvent:(NSEvent*)event {
    [menu removeAllItems];
}
@end

namespace etvr::webview {

namespace {

NSColor* color(uint32_t rgb) {
    return [NSColor colorWithSRGBRed:((rgb >> 16) & 0xFF) / 255.0 green:((rgb >> 8) & 0xFF) / 255.0 blue:(rgb & 0xFF) / 255.0 alpha:1];
}

// Copy and paste work through the menu's shortcuts, Cmd+W and Cmd+Q close the window
void set_menu() {
    NSMenu* bar = [[[NSMenu alloc] init] autorelease];
    const auto submenu = [&](NSString* title) {
        NSMenuItem* item = [bar addItemWithTitle:title action:nil keyEquivalent:@""];
        NSMenu* menu = [[[NSMenu alloc] initWithTitle:title] autorelease];
        item.submenu = menu;
        return menu;
    };
    NSMenu* app = submenu(@"EyeTrackVR");
    [app addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
    [app addItemWithTitle:@"Quit" action:@selector(performClose:) keyEquivalent:@"q"];
    NSMenu* edit = submenu(@"Edit");
    [edit addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    [edit addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    NSApp.mainMenu = bar;
}

class MacWindow final : public WindowBase {
public:
    explicit MacWindow(const Options& options) {
        NSURL* url = [NSURL URLWithString:@(options.url.c_str())];
        if (!url) throw std::runtime_error("the address is not valid");
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        set_menu();
        [NSApp finishLaunching];

        delegate_ = [[EtvrWebViewDelegate alloc] init];
        delegate_.closed = ^{
            page_open_ = false;
            mark_closed();
        };
        const NSRect frame = NSMakeRect(0, 0, options.width, options.height);
        window_ = [[NSWindow alloc] initWithContentRect:frame
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
        window_.releasedWhenClosed = NO;
        window_.title = @(options.title.c_str());
        window_.contentMinSize = NSMakeSize(options.min_width, options.min_height);
        window_.backgroundColor = color(options.background);
        window_.appearance = [NSAppearance appearanceNamed:options.light ? NSAppearanceNameAqua : NSAppearanceNameDarkAqua];
        window_.delegate = delegate_;

        WKWebViewConfiguration* configuration = [[[WKWebViewConfiguration alloc] init] autorelease];
        configuration.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        view_ = [[EtvrWebView alloc] initWithFrame:frame configuration:configuration];
        view_.navigationDelegate = delegate_;
        view_.UIDelegate = delegate_;
        if (@available(macOS 12.0, *)) view_.underPageBackgroundColor = color(options.background);
        // Transparent until the page paints, so the window's colour shows instead of white
        [view_ setValue:@NO forKey:@"drawsBackground"];
        window_.contentView = view_;
        [window_ center];
        [view_ loadRequest:[NSURLRequest requestWithURL:url]];
        page_open_ = true;
    }

    ~MacWindow() override {
        window_.delegate = nil;
        view_.navigationDelegate = nil;
        view_.UIDelegate = nil;
        [view_ stopLoading];
        [view_ release];
        [window_ release];
        [delegate_ release];
    }

    void show() {
        [window_ makeKeyAndOrderFront:nil];
        [window_ makeFirstResponder:view_];
        [NSApp activateIgnoringOtherApps:YES];
    }

    // Until the window is closed and the worker is done
    void run_loop() {
        while (!finished()) {
            @autoreleasepool {
                NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                    untilDate:[NSDate distantFuture]
                                                       inMode:NSDefaultRunLoopMode
                                                      dequeue:YES];
                if (event) [NSApp sendEvent:event];
            }
        }
    }

    void wake() override {
        dispatch_async(dispatch_get_main_queue(), ^{
            NSEvent* event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                                location:NSZeroPoint
                                           modifierFlags:0
                                               timestamp:0
                                            windowNumber:0
                                                 context:nil
                                                 subtype:0
                                                   data1:0
                                                   data2:0];
            [NSApp postEvent:event atStart:NO];
        });
    }

protected:
    void on_window_thread(std::function<void()> work) override {
        auto shared = std::make_shared<std::function<void()>>(std::move(work));
        dispatch_async(dispatch_get_main_queue(), ^{
            (*shared)();
        });
    }
    std::optional<std::string> page_url() override {
        NSString* address = page_open_ ? view_.URL.absoluteString : nil;
        return address.length ? std::optional<std::string>(address.UTF8String) : std::nullopt;
    }
    void evaluate(const std::string& expression, ScriptDone done) override {
        [view_ evaluateJavaScript:@(expression.c_str())
                completionHandler:^(id result, NSError* error) {
                    if (error)
                        done({ScriptResult::Kind::Failed, {}});
                    else if ([result isKindOfClass:NSString.class])
                        done({ScriptResult::Kind::Text, [result UTF8String]});
                    else
                        done({ScriptResult::Kind::Other, {}});
                }];
    }
    void close_window() override {
        if (page_open_) [window_ close];
    }

private:
    NSWindow* window_ = nil;
    WKWebView* view_ = nil;
    EtvrWebViewDelegate* delegate_ = nil;
    bool page_open_ = false;  // window's thread
};

}  // namespace

bool available() { return true; }

void run(const Options& options, const std::function<void(Window&)>& control) {
    @autoreleasepool {
        MacWindow window(options);
        window.show();
        Worker worker(window, control);
        window.run_loop();
        worker.finish();
    }
}

}  // namespace etvr::webview
