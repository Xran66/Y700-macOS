// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bridge between EldenUnlockMechanism.mm (AuthorizationPlugin) and SwiftUI Liquid Glass views.

#pragma once

#import <Cocoa/Cocoa.h>

NS_ASSUME_NONNULL_BEGIN

#ifdef __cplusplus
extern "C" {
#endif

typedef void (^EldenUnlockVerifyCallback)(BOOL ok,
                                          NSString * _Nullable errorCode,
                                          uint32_t failCount,
                                          uint32_t cooldownRemaining,
                                          uint32_t triesUntilNextLock,
                                          BOOL forceNativePassword);

typedef void (^EldenUnlockStatusCallback)(NSString *jsonStatus);

NSView *EldenCreateUnlockRootView(
    NSString *initialStatusJson,
    void (^onVerifyPin)(NSString *pin, EldenUnlockVerifyCallback done),
    void (^onVerifyPattern)(NSString *pattern, EldenUnlockVerifyCallback done),
    void (^onVerifyNative)(NSString *username, NSString *password, EldenUnlockVerifyCallback done),
    void (^onUpdatePrefs)(NSString *defaultMode, NSString *handedness, BOOL hidePattern),
    void (^onFetchStatus)(EldenUnlockStatusCallback done)
);

#ifdef __cplusplus
}
#endif

NS_ASSUME_NONNULL_END
