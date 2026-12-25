// SPDX-License-Identifier: BSD-2-Clause-Patent
// elden-unlock-preview — Safe non-intrusive fullscreen Liquid Glass lockscreen previewer.
// Renders the exact production EldenPinPadView + EldenPatternGridView without touching AuthorizationDB.
// Usage: elden-unlock-preview [--mode pin|pattern|native] [--handedness left|center|right] [--seconds N]

#import <Cocoa/Cocoa.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "EldenUnlockBridge.h"

@interface EldenPreviewWindow : NSWindow
@end
@implementation EldenPreviewWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
- (void)keyDown:(NSEvent *)event {
    if (event.keyCode == 53) { // ESC
        [NSApp terminate:nil];
        return;
    }
    [super keyDown:event];
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        std::string mode = "pin";
        std::string handedness = "center";
        double autoExitSec = 0.0;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) mode = argv[++i];
            else if (strcmp(argv[i], "--handedness") == 0 && i + 1 < argc) handedness = argv[++i];
            else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) autoExitSec = atof(argv[++i]);
        }

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];

        NSScreen *scr = [NSScreen mainScreen] ?: [[NSScreen screens] firstObject];
        NSRect frame = scr ? scr.frame : NSMakeRect(0, 0, 1520, 952);

        EldenPreviewWindow *win = [[EldenPreviewWindow alloc]
            initWithContentRect:frame
                      styleMask:NSWindowStyleMaskBorderless
                        backing:NSBackingStoreBuffered
                          defer:NO];
        win.backgroundColor = [NSColor blackColor];
        win.opaque = YES;
        win.level = NSScreenSaverWindowLevel + 10;

        bool forceNat = (mode == "native");
        NSString *initJson = [NSString stringWithFormat:
            @"{\"ok\":true,\"vaultPresent\":true,\"vaultCorrupt\":false,\"username\":\"erhai\","
             "\"pinEnabled\":true,\"pinLength\":4,\"patternEnabled\":true,"
             "\"defaultMode\":\"%s\",\"handedness\":\"%s\",\"hidePattern\":false,"
             "\"failCount\":0,\"cooldownRemaining\":0,\"triesUntilNextLock\":5,\"forceNativePassword\":%s}",
            (mode == "pattern" ? "pattern" : "pin"),
            handedness.c_str(),
            forceNat ? "true" : "false"];

        auto onPin = ^(NSString *pin, EldenUnlockVerifyCallback done) {
            if ([pin isEqualToString:@"0000"]) {
                if (done) done(YES, nil, 0, 0, 5, NO);
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.45 * NSEC_PER_SEC)),
                               dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
            } else {
                if (done) done(NO, @"wrong_secret", 1, 0, 4, NO);
            }
        };
        auto onPat = ^(NSString *pat, EldenUnlockVerifyCallback done) {
            if ([pat isEqualToString:@"0-1-2-5-8"]) {
                if (done) done(YES, nil, 0, 0, 5, NO);
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.45 * NSEC_PER_SEC)),
                               dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
            } else {
                if (done) done(NO, @"wrong_secret", 1, 0, 4, NO);
            }
        };
        auto onNat = ^(NSString *user, NSString *pw, EldenUnlockVerifyCallback done) {
            (void)user;
            if (pw.length > 0) {
                if (done) done(YES, nil, 0, 0, 5, NO);
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.35 * NSEC_PER_SEC)),
                               dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
            } else {
                if (done) done(NO, @"wrong_password", 0, 0, 0, YES);
            }
        };
        auto onPrefs = ^(NSString *dm, NSString *hd, BOOL hp) {
            (void)dm; (void)hd; (void)hp;
        };
        auto onStatus = ^(EldenUnlockStatusCallback done) {
            if (done) done(initJson);
        };

        NSView *root = EldenCreateUnlockRootView(initJson, onPin, onPat, onNat, onPrefs, onStatus);
        root.frame = NSMakeRect(0, 0, frame.size.width, frame.size.height);
        root.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        win.contentView = root;

        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        [win orderFrontRegardless];

        if (autoExitSec > 0.0) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(autoExitSec * NSEC_PER_SEC)),
                           dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
        }
        [NSApp run];
    }
    return 0;
}
