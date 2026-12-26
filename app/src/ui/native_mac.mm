#import <Cocoa/Cocoa.h>

#include <atomic>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <vector>

#include "ui/native.hpp"

namespace etvr::native {

namespace {
std::atomic<bool> has_window{false};
}

void set_wake_window(void* window) {
    has_window = window != nullptr;
    // Or App Nap slows the tracking down while the window is covered
    static const id activity = [] {
        @autoreleasepool {
            const NSActivityOptions options = NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical;
            return [[[NSProcessInfo processInfo] beginActivityWithOptions:options reason:@"Eye tracking"] retain];
        }
    }();
    (void)activity;
}

void wake() {
    if (!has_window) return;
    @autoreleasepool {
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
    }
}

bool wants_window_icon() {
    @autoreleasepool {
        return ![[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleIconFile"];
    }
}

void set_window_icon(void*, const cv::Mat& rgba) {
    if (rgba.empty()) return;
    @autoreleasepool {
        cv::Mat bgra;
        cv::cvtColor(rgba, bgra, cv::COLOR_RGBA2BGRA);
        std::vector<unsigned char> png;
        cv::imencode(".png", bgra, png);
        NSImage* image = [[NSImage alloc] initWithData:[NSData dataWithBytes:png.data() length:png.size()]];
        if (image) [NSApp setApplicationIconImage:image];
#if !__has_feature(objc_arc)
        [image release];
#endif
    }
}

void set_title_bar(void* window, cui_color color, bool light) {
    @autoreleasepool {
        NSWindow* const target = (__bridge NSWindow*)window;
        target.appearance = [NSAppearance appearanceNamed:light ? NSAppearanceNameAqua : NSAppearanceNameDarkAqua];
        // Seen through the bar, and at an edge while the window grows
        target.titlebarAppearsTransparent = YES;
        target.backgroundColor = [NSColor colorWithSRGBRed:color.r / 255.0 green:color.g / 255.0 blue:color.b / 255.0 alpha:1];
    }
}

void hide_window(void* window) {
    @autoreleasepool {
        [(__bridge NSWindow*)window orderOut:nil];
    }
}

void show_window(void* window, bool maximized) {
    @autoreleasepool {
        NSWindow* const target = (__bridge NSWindow*)window;
        if (target.isMiniaturized) [target deminiaturize:nil];
        [target makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        if (maximized && !target.isZoomed) [target zoom:nil];
    }
}

void show_minimized(void* window) {
    @autoreleasepool {
        [(__bridge NSWindow*)window miniaturize:nil];
    }
}

bool animations_enabled() {
    @autoreleasepool {
        return ![[NSWorkspace sharedWorkspace] accessibilityDisplayShouldReduceMotion];
    }
}

}  // namespace etvr::native
