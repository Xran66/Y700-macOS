// SPDX-License-Identifier: BSD-2-Clause-Patent
// Derived from OPPO-Pad-Mini-macOS-Release OPDUnlockMechanism.mm (BSD-2-Clause-Patent),
// adapted for Lenovo Legion Y700 Gen 4 (TB322FC / elden, 1904x3040 16:10 display).
//
// Runs inside SecurityAgentHelper-arm64 (mechanism: EldenUnlockPlugin:pin, replacing loginwindow:login).

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Security/AuthorizationPlugin.h>
#import <Security/AuthorizationTags.h>
#import <os/log.h>

#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string>

#include "EldenUnlockCore.h"
#include "EldenUnlockBridge.h"

using namespace elden_unlock;

namespace {

static constexpr const char *kDaemonSockPath = "/var/run/org.elden.unlock.sock";

void pluginLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void pluginLog(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    os_log(OS_LOG_DEFAULT, "[EldenUnlockPlugin] %{public}s", msg);
}

bool daemonRpc(const std::string &reqJson, std::string &respJson) {
    respJson.clear();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { 4, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kDaemonSockPath, sizeof(addr.sun_path));
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    std::string line = reqJson + "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t w = write(fd, line.data() + off, line.size() - off);
        if (w <= 0) {
            secureZeroString(line);
            close(fd);
            return false;
        }
        off += static_cast<size_t>(w);
    }
    secureZeroString(line);

    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        respJson.append(buf, static_cast<size_t>(n));
        if (respJson.find('\n') != std::string::npos || respJson.size() > 16384) break;
    }
    secureZero(buf, sizeof(buf));
    close(fd);
    return !respJson.empty();
}

typedef CGError (*SLSSetDisplayRotationFn)(CGDirectDisplayID display, uint32_t rotation);

CGError callSLSSetDisplayRotation(CGDirectDisplayID d, uint32_t deg) {
    static SLSSetDisplayRotationFn fn = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (h) fn = reinterpret_cast<SLSSetDisplayRotationFn>(dlsym(h, "SLSSetDisplayRotation"));
    });
    if (!fn) return kCGErrorNotImplemented;
    return fn(d, deg);
}

uint32_t readLiveDisplayRotationDeg(CGDirectDisplayID d) {
    return normalizeDisplayRotationDeg(static_cast<int>(llround(CGDisplayRotation(d))));
}

uint32_t readLiveEffectiveScaleMilli(CGDirectDisplayID d) {
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return 0u;
    size_t w = CGDisplayModeGetWidth(cur), h = CGDisplayModeGetHeight(cur);
    CGDisplayModeRelease(cur);
    size_t shortSide = (w < h) ? w : h;
    if (shortSide == 0u) return 0u;
    double eff = static_cast<double>(kEldenPanelShortPx) / static_cast<double>(shortSide);
    return clampDisplayScaleMilli(static_cast<uint32_t>(llround(eff * 1000.0)));
}

void applyHiDPIScaleForSession(CGDirectDisplayID d, uint32_t targetScaleMilli) {
    if (targetScaleMilli < 1000u) return;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return;
    size_t cw = CGDisplayModeGetWidth(cur), ch = CGDisplayModeGetHeight(cur);
    bool landscape = (cw > ch);
    CGDisplayModeRelease(cur);

    double targetEff = static_cast<double>(targetScaleMilli) / 1000.0;
    size_t shortTarget = static_cast<size_t>(llround(static_cast<double>(kEldenPanelShortPx) / targetEff));
    size_t longTarget  = static_cast<size_t>(llround(static_cast<double>(kEldenPanelLongPx) / targetEff));
    size_t tw = landscape ? longTarget : shortTarget;
    size_t th = landscape ? shortTarget : longTarget;
    if (cw == tw && ch == th) return;

    NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
    if (!modes) return;

    CGDisplayModeRef best = nullptr;
    double bestDiff = 1e9;
    for (CFIndex i = 0; i < CFArrayGetCount(modes); ++i) {
        CGDisplayModeRef m = reinterpret_cast<CGDisplayModeRef>(
            const_cast<void *>(CFArrayGetValueAtIndex(modes, i)));
        size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
        size_t pw = CGDisplayModeGetPixelWidth(m);
        if (pw != w * 2u) continue;
        if ((landscape && w <= h) || (!landscape && h <= w)) continue;
        double diff = fabs(static_cast<double>(w) - static_cast<double>(tw)) +
                      fabs(static_cast<double>(h) - static_cast<double>(th));
        if (diff < bestDiff) {
            bestDiff = diff;
            best = m;
        }
    }
    if (best && bestDiff <= 4.0) {
        CGDisplayConfigRef cfg = nullptr;
        if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
            CGConfigureDisplayWithDisplayMode(cfg, d, best, nullptr);
            CGError err = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
            pluginLog("Align HiDPI mode %zux%zu (target=%u/1000) -> err=%d",
                      CGDisplayModeGetWidth(best), CGDisplayModeGetHeight(best),
                      targetScaleMilli, static_cast<int>(err));
        }
    }
    CFRelease(modes);
}

NSRect currentMainDisplayFrame(void) {
    CGDirectDisplayID d = CGMainDisplayID();
    CGRect b = CGDisplayBounds(d);
    if (b.size.width > 1.0 && b.size.height > 1.0) {
        return NSMakeRect(b.origin.x, b.origin.y, b.size.width, b.size.height);
    }
    NSScreen *scr = [NSScreen mainScreen] ?: [[NSScreen screens] firstObject];
    return scr ? scr.frame : NSMakeRect(0, 0, 1520, 952);
}

} // namespace

@interface EldenUnlockWindow : NSWindow
@end
@implementation EldenUnlockWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

struct EldenUnlockPluginCtx {
    const AuthorizationCallbacks *callbacks;
};

struct EldenUnlockMechCtx {
    EldenUnlockPluginCtx *plugin;
    AuthorizationEngineRef engine;
    char mechId[64];
    EldenUnlockWindow * __strong window;
    id __strong screenObserver;
    bool completed;
    bool touchAcquired;
    DisplayAlignState targetDisplayState;
    uint32_t realignRetries;
    uint32_t scaleRealignRetries;
};

static void releaseTouchAsync(EldenUnlockMechCtx *m) {
    if (!m || !m->touchAcquired) return;
    m->touchAcquired = false;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        std::string resp;
        daemonRpc("{\"cmd\":\"touch_release\"}", resp);
    });
}

static void teardownUnlockWindow(EldenUnlockMechCtx *m) {
    if (!m) return;
    EldenUnlockWindow *win = m->window;
    id obs = m->screenObserver;
    m->window = nil;
    m->screenObserver = nil;
    if (!win && !obs) return;

    void (^closeBlock)(void) = ^{
        if (obs) [[NSNotificationCenter defaultCenter] removeObserver:obs];
        if (win) {
            [win orderOut:nil];
            [win close];
        }
    };
    if ([NSThread isMainThread]) closeBlock();
    else dispatch_async(dispatch_get_main_queue(), closeBlock);
}

static void completeUnlock(EldenUnlockMechCtx *m,
                           const std::string &username,
                           std::string &password,
                           const char *providerTag) {
    if (!m || m->completed) {
        secureZeroString(password);
        return;
    }
    m->completed = true;
    releaseTouchAsync(m);

    AuthorizationValue uv = { username.size() + 1, const_cast<char *>(username.c_str()) };
    AuthorizationValue pv = { password.size() + 1, const_cast<char *>(password.c_str()) };
    OSStatus rcU = m->plugin->callbacks->SetContextValue(
        m->engine, kAuthorizationEnvironmentUsername, kAuthorizationContextFlagExtractable, &uv);
    OSStatus rcP = m->plugin->callbacks->SetContextValue(
        m->engine, kAuthorizationEnvironmentPassword, kAuthorizationContextFlagExtractable, &pv);

    secureZeroString(password);
    pluginLog("Unlock completed via provider=%s user=%s setUserRc=%d setPassRc=%d",
              providerTag, username.c_str(), (int)rcU, (int)rcP);
    m->plugin->callbacks->SetResult(m->engine, kAuthorizationResultAllow);
}

static OSStatus eldenMechInvoke(AuthorizationMechanismRef inMechanism) {
    EldenUnlockMechCtx *m = static_cast<EldenUnlockMechCtx *>(inMechanism);
    pluginLog("INVOKE mech=%s pid=%d uid=%u", m->mechId, getpid(), getuid());

    // 0. Optional cold-boot dev auto-login fast path (only when autologin=1 boot-arg + autoLoginUser active)
    {
        std::string autoResp;
        bool rpcOk = false;
        for (int attempt = 0; attempt < 40; ++attempt) {
            if (access(kDaemonSockPath, F_OK) == 0 &&
                daemonRpc("{\"cmd\":\"try_boot_autologin\"}", autoResp)) {
                rpcOk = true;
                break;
            }
            usleep(100000);
        }
        if (rpcOk) {
            bool ok = false;
            std::string user, pass;
            (void)json_detail::findJsonBool(autoResp, "ok", ok);
            (void)json_detail::findJsonString(autoResp, "username", user);
            (void)json_detail::findJsonString(autoResp, "password", pass);
            secureZeroString(autoResp);
            if (ok && !user.empty() && !pass.empty()) {
                completeUnlock(m, user, pass, "boot_autologin");
                return noErr;
            }
            secureZeroString(pass);
        }
    }

    // 1. Notify daemon (arms audiomxd UID-0 spin guard & touch hook)
    std::string acqResp;
    if (daemonRpc("{\"cmd\":\"touch_acquire\"}", acqResp)) {
        m->touchAcquired = true;
    }

    // 2. Fetch status JSON (safe fallback to Touch QWERTY native password if daemon is down)
    std::string statusResp;
    if (!daemonRpc("{\"cmd\":\"status\"}", statusResp)) {
        statusResp = "{\"ok\":false,\"vaultPresent\":false,\"vaultCorrupt\":true,\"username\":\"erhai\",\"pinEnabled\":false,\"pinLength\":4,\"patternEnabled\":false,\"defaultMode\":\"pin\",\"handedness\":\"center\",\"hidePattern\":false,\"failCount\":0,\"cooldownRemaining\":0,\"triesUntilNextLock\":0,\"forceNativePassword\":true}";
        pluginLog("daemon status unreachable -> forcing native password fallback");
    }

    DisplayAlignState savedDisplay;
    {
        bool hasDisp = false;
        uint64_t rot = 0, sc = kDefaultScaleMilli;
        bool autoRot = true, locked = false;
        if (json_detail::findJsonBool(statusResp, "displayStatePresent", hasDisp) && hasDisp) {
            (void)json_detail::findJsonU64(statusResp, "displayRotationDeg", rot);
            (void)json_detail::findJsonU64(statusResp, "displayScaleMilli", sc);
            (void)json_detail::findJsonBool(statusResp, "autoRotateEnable", autoRot);
            (void)json_detail::findJsonBool(statusResp, "rotationLocked", locked);
            savedDisplay.hasSaved         = true;
            savedDisplay.rotationDeg      = normalizeDisplayRotationDeg(static_cast<int>(rot));
            savedDisplay.scaleMilli       = clampDisplayScaleMilli(static_cast<uint32_t>(sc));
            savedDisplay.autoRotateEnable = autoRot;
            savedDisplay.rotationLocked   = locked;
        }
    }
    m->targetDisplayState = savedDisplay;
    m->realignRetries = 0u;
    m->scaleRealignRetries = 0u;

    NSString *initialJson = [NSString stringWithUTF8String:statusResp.c_str()] ?: @"{}";

    dispatch_async(dispatch_get_main_queue(), ^{
        CGDirectDisplayID mainDisp = CGMainDisplayID();
        uint32_t liveDeg = readLiveDisplayRotationDeg(mainDisp);
        uint32_t liveScaleMilli = readLiveEffectiveScaleMilli(mainDisp);
        uint32_t targetDeg = computeLockscreenTargetRotation(savedDisplay, static_cast<int>(liveDeg));
        uint32_t targetScaleMilli = computeLockscreenTargetScaleMilli(savedDisplay, liveScaleMilli);

        if (savedDisplay.hasSaved) {
            if (targetDeg != liveDeg) {
                CGError rotErr = callSLSSetDisplayRotation(mainDisp, targetDeg);
                if (rotErr == 1014) m->realignRetries = 2u;
            }
            uint32_t curScaleMilli = readLiveEffectiveScaleMilli(mainDisp);
            int32_t scaleDiff = static_cast<int32_t>(curScaleMilli) - static_cast<int32_t>(targetScaleMilli);
            if (targetScaleMilli >= 1000u && (scaleDiff > 25 || scaleDiff < -25)) {
                applyHiDPIScaleForSession(mainDisp, targetScaleMilli);
            }
        }

        NSRect scrFrame = currentMainDisplayFrame();
        EldenUnlockWindow *win = [[EldenUnlockWindow alloc]
            initWithContentRect:scrFrame
                      styleMask:NSWindowStyleMaskBorderless
                        backing:NSBackingStoreBuffered
                          defer:NO];
        win.backgroundColor = [NSColor blackColor];
        win.opaque = YES;
        win.hasShadow = NO;
        win.releasedWhenClosed = NO;
        win.level = NSScreenSaverWindowLevel + 10;
        win.canBecomeVisibleWithoutLogin = YES;
        win.hidesOnDeactivate = NO;
        win.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                 NSWindowCollectionBehaviorStationary |
                                 NSWindowCollectionBehaviorFullScreenAuxiliary;

        auto makeVerifyBlock = ^(const char *rpcCmd, const char *providerTag) {
            return ^(NSString *secret, EldenUnlockVerifyCallback done) {
                std::string secStr = secret ? [secret UTF8String] : "";
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    std::string req = std::string("{\"cmd\":\"") + rpcCmd +
                                      "\",\"secret\":\"" + json_detail::escape(secStr) + "\"}";
                    std::string sCopy = secStr;
                    secureZeroString(sCopy);

                    std::string resp;
                    bool rpcOk = daemonRpc(req, resp);
                    secureZeroString(req);

                    bool ok = false;
                    std::string errCode = "daemon_unreachable";
                    std::string user = kDefaultUser;
                    std::string pass;
                    uint64_t failCnt = 0, cdRem = 0, triesLeft = 0;
                    bool forceNative = !rpcOk;

                    if (rpcOk) {
                        (void)json_detail::findJsonBool(resp, "ok", ok);
                        (void)json_detail::findJsonString(resp, "error", errCode);
                        (void)json_detail::findJsonString(resp, "username", user);
                        (void)json_detail::findJsonString(resp, "password", pass);
                        (void)json_detail::findJsonU64(resp, "failCount", failCnt);
                        (void)json_detail::findJsonU64(resp, "cooldownRemaining", cdRem);
                        (void)json_detail::findJsonU64(resp, "triesUntilNextLock", triesLeft);
                        (void)json_detail::findJsonBool(resp, "forceNativePassword", forceNative);
                    }
                    secureZeroString(resp);

                    if (ok && !pass.empty()) {
                        std::string passMove = std::move(pass);
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (done) done(YES, nil, 0, 0, 5, NO);
                            std::string pLocal = passMove;
                            completeUnlock(m, user, pLocal, providerTag);
                        });
                        secureZeroString(passMove);
                    } else {
                        secureZeroString(pass);
                        NSString *nsErr = [NSString stringWithUTF8String:errCode.c_str()];
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (done) {
                                done(NO, nsErr,
                                     static_cast<uint32_t>(failCnt),
                                     static_cast<uint32_t>(cdRem),
                                     static_cast<uint32_t>(triesLeft),
                                     forceNative ? YES : NO);
                            }
                        });
                    }
                });
            };
        };

        auto onVerifyPin = makeVerifyBlock("verify_pin", "pin");
        auto onVerifyPattern = makeVerifyBlock("verify_pattern", "pattern");

        auto onVerifyNative = ^(NSString *username, NSString *password, EldenUnlockVerifyCallback done) {
            std::string uStr = (username && username.length > 0) ? [username UTF8String] : kDefaultUser;
            std::string pStr = password ? [password UTF8String] : "";
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                std::string req = "{\"cmd\":\"verify_native\",\"username\":\"" +
                                  json_detail::escape(uStr) + "\",\"password\":\"" +
                                  json_detail::escape(pStr) + "\"}";
                std::string resp;
                bool rpcOk = daemonRpc(req, resp);
                secureZeroString(req);

                bool ok = false;
                if (rpcOk) (void)json_detail::findJsonBool(resp, "ok", ok);
                secureZeroString(resp);

                // Even if elden-unlockd is dead, pass credentials to builtin:authenticate so user is NEVER locked out
                if (ok || !rpcOk) {
                    std::string pLocal = pStr;
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (done) done(YES, nil, 0, 0, 5, NO);
                        std::string pPass = pLocal;
                        completeUnlock(m, uStr, pPass, rpcOk ? "native_password" : "native_direct_fallback");
                    });
                    secureZeroString(pLocal);
                } else {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (done) done(NO, @"wrong_password", 0, 0, 0, YES);
                    });
                }
            });
        };

        auto onUpdatePrefs = ^(NSString *defaultMode, NSString *handedness, BOOL hidePattern) {
            std::string dm = defaultMode ? [defaultMode UTF8String] : "pin";
            std::string hd = handedness ? [handedness UTF8String] : "center";
            bool hp = hidePattern ? true : false;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string req = "{\"cmd\":\"set_prefs\",\"defaultMode\":\"" +
                                  json_detail::escape(dm) + "\",\"handedness\":\"" +
                                  json_detail::escape(hd) + "\",\"hidePattern\":" +
                                  (hp ? "true" : "false") + "}";
                std::string resp;
                daemonRpc(req, resp);
            });
        };

        auto onFetchStatus = ^(EldenUnlockStatusCallback done) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string resp;
                if (!daemonRpc("{\"cmd\":\"status\"}", resp)) resp = "{}";
                NSString *ns = [NSString stringWithUTF8String:resp.c_str()] ?: @"{}";
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (done) done(ns);
                });
            });
        };

        NSView *rootView = EldenCreateUnlockRootView(
            initialJson, onVerifyPin, onVerifyPattern, onVerifyNative, onUpdatePrefs, onFetchStatus);
        rootView.frame = NSMakeRect(0, 0, scrFrame.size.width, scrFrame.size.height);
        rootView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        win.contentView = rootView;
        m->window = win;

        __weak EldenUnlockWindow *weakWin = win;
        m->screenObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:NSApplicationDidChangeScreenParametersNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            EldenUnlockWindow *w = weakWin;
            if (!w || m->completed) return;
            NSRect f = currentMainDisplayFrame();
            [w setFrame:f display:YES];
            w.contentView.frame = NSMakeRect(0, 0, f.size.width, f.size.height);
        }];

        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        [win orderFrontRegardless];
        pluginLog("UI SHOWN scr=%s rot=%u effScale=%u",
                  [NSStringFromRect(scrFrame) UTF8String],
                  readLiveDisplayRotationDeg(mainDisp),
                  readLiveEffectiveScaleMilli(mainDisp));
    });

    return errAuthorizationSuccess;
}

static OSStatus eldenMechDeactivate(AuthorizationMechanismRef inMechanism) {
    EldenUnlockMechCtx *m = static_cast<EldenUnlockMechCtx *>(inMechanism);
    dispatch_async(dispatch_get_main_queue(), ^{
        releaseTouchAsync(m);
        teardownUnlockWindow(m);
        m->plugin->callbacks->DidDeactivate(m->engine);
    });
    return errAuthorizationSuccess;
}

static OSStatus eldenMechDestroy(AuthorizationMechanismRef inMechanism) {
    EldenUnlockMechCtx *m = static_cast<EldenUnlockMechCtx *>(inMechanism);
    releaseTouchAsync(m);
    teardownUnlockWindow(m);
    delete m;
    return errAuthorizationSuccess;
}

static OSStatus eldenMechCreate(AuthorizationPluginRef inPlugin,
                                AuthorizationEngineRef inEngine,
                                AuthorizationMechanismId mechanismId,
                                AuthorizationMechanismRef *outMechanism) {
    EldenUnlockMechCtx *m = new EldenUnlockMechCtx();
    m->plugin = static_cast<EldenUnlockPluginCtx *>(inPlugin);
    m->engine = inEngine;
    m->completed = false;
    m->touchAcquired = false;
    strlcpy(m->mechId, mechanismId ? mechanismId : "", sizeof(m->mechId));
    *outMechanism = m;
    return errAuthorizationSuccess;
}

static OSStatus eldenPluginDestroy(AuthorizationPluginRef inPlugin) {
    delete static_cast<EldenUnlockPluginCtx *>(inPlugin);
    return errAuthorizationSuccess;
}

static AuthorizationPluginInterface gEldenPluginInterface = {
    kAuthorizationPluginInterfaceVersion,
    eldenPluginDestroy,
    eldenMechCreate,
    eldenMechInvoke,
    eldenMechDeactivate,
    eldenMechDestroy,
};

extern "C" OSStatus AuthorizationPluginCreate(
    const AuthorizationCallbacks *callbacks,
    AuthorizationPluginRef *outPlugin,
    const AuthorizationPluginInterface **outPluginInterface)
{
    EldenUnlockPluginCtx *p = new EldenUnlockPluginCtx();
    p->callbacks = callbacks;
    *outPlugin = p;
    *outPluginInterface = &gEldenPluginInterface;
    pluginLog("AuthorizationPluginCreate OK callbacksVer=%u", (unsigned)callbacks->version);
    return errAuthorizationSuccess;
}
