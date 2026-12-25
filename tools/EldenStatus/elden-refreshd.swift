// SPDX-License-Identifier: BSD-2-Clause-Patent
// elden-refreshd — Lightweight root LaunchDaemon for seamless adaptive refresh rate
// on Lenovo Legion Y700 Gen 4 (TB322FC / elden, CSOT PP8807HB1-1 unified-pclk 60/90/120/144/165 Hz).
// Zero subprocess forks on hot path: cached IOKit handles (IOHIDSystem HIDIdleTime,
// NativeGopDisplay, AppleSmartBattery) + event-gated state file writes + adaptive poll cadence.

import Foundation
import IOKit

private let kConfigPath        = "/Users/Shared/elden-refresh.json"
private let kHintPath          = "/Users/Shared/elden-refresh-hint.json"
private let kStatePath         = "/Users/Shared/elden-refresh-state.json"
private let kWsGlobalPlistPath = "/Library/Preferences/com.apple.windowserver.displays.plist"
private let kWsDisplayDomain   = "com.apple.windowserver.displays" as CFString

struct RefreshConfig: Codable {
    var mode: String = "auto"         // "auto" | "60" | "90" | "120" | "144" | "165"
    var daily_hz: Int = 120           // 90 or 120
    var idle_drop: Bool = true        // drop to 60 Hz after idle_sec
    var idle_sec: Double = 4.0        // seconds of HID idle before dropping to 60 Hz
    var game_hz: Int = 165            // 144 or 165
    var low_power_hz: Int = 60        // Hz when Low Power Mode is active or battery <= 20%
    var game_apps: [String] = [
        "steam", "moonlight", "dolphin", "ppsspp", "retroarch", "pcsx2",
        "crossover", "whisky", "minecraft", "genshin", "starrail", "wuthering",
        "ryujinx", "citra", "openemu", "geforcenow", "parsec", "chiaki", "rpcs3",
        "xcode", "blender", "unity"
    ]
}

struct RefreshHint: Codable {
    var front_bundle: String = ""
    var front_name: String = ""
    var fullscreen: Bool = false
    var low_power: Bool = false
    var updated_at: Double = 0
}

struct RefreshState: Codable {
    var active_hz: Int
    var mode_index: Int
    var config_mode: String
    var reason: String
    var idle_sec: Double
    var low_power: Bool
    var display_on: Bool
    var updated_at: Double
}

struct RefreshStateKey: Equatable {
    var active_hz: Int
    var mode_index: Int
    var config_mode: String
    var reason: String
    var low_power: Bool
    var display_on: Bool
}

// DPU mode index table matching boards/elden/board.toml (CSOT PP8807HB1-1 same-pclk modes)
private func modeIndex(forHz hz: Int) -> Int32 {
    switch hz {
    case 120: return 0
    case 165: return 1
    case 144: return 2
    case 90:  return 3
    case 60:  return 4
    default:  return 0
    }
}

private func hz(forModeIndex idx: Int32) -> Int {
    switch idx {
    case 0: return 120
    case 1: return 165
    case 2: return 144
    case 3: return 90
    case 4: return 60
    default: return 120
    }
}

private func readSysctlInt32(_ name: String) -> Int32? {
    var val: Int32 = 0
    var sz = MemoryLayout<Int32>.size
    guard sysctlbyname(name, &val, &sz, nil, 0) == 0 else { return nil }
    return val
}

private func writeSysctlInt32(_ name: String, _ newVal: Int32) -> Bool {
    var v = newVal
    return sysctlbyname(name, nil, nil, &v, MemoryLayout<Int32>.size) == 0
}

private func readSysctlString(_ name: String) -> String? {
    var sz = 0
    guard sysctlbyname(name, nil, &sz, nil, 0) == 0, sz > 0 else { return nil }
    var buf = [CChar](repeating: 0, count: sz)
    guard sysctlbyname(name, &buf, &sz, nil, 0) == 0 else { return nil }
    return String(cString: buf)
}

/// Reusable IOKit service handle cache to avoid repeated IOServiceGetMatchingService IPC on hot ticks.
private final class CachedIOService {
    private let className: String
    private var service: io_service_t = IO_OBJECT_NULL

    init(_ className: String) {
        self.className = className
    }

    deinit {
        invalidate()
    }

    func invalidate() {
        if service != IO_OBJECT_NULL {
            IOObjectRelease(service)
            service = IO_OBJECT_NULL
        }
    }

    private func ensure() -> io_service_t {
        if service == IO_OBJECT_NULL {
            service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(className))
        }
        return service
    }

    func property(_ key: CFString) -> AnyObject? {
        for attempt in 0..<2 {
            let s = ensure()
            guard s != IO_OBJECT_NULL else { return nil }
            if let prop = IORegistryEntryCreateCFProperty(s, key, kCFAllocatorDefault, 0)?.takeRetainedValue() {
                return prop
            }
            if attempt == 0 { invalidate() }
        }
        return nil
    }

    func properties() -> [String: Any]? {
        for attempt in 0..<2 {
            let s = ensure()
            guard s != IO_OBJECT_NULL else { return nil }
            var propsRef: Unmanaged<CFMutableDictionary>?
            if IORegistryEntryCreateCFProperties(s, &propsRef, kCFAllocatorDefault, 0) == KERN_SUCCESS,
               let dict = propsRef?.takeRetainedValue() as? [String: Any] {
                return dict
            }
            if attempt == 0 { invalidate() }
        }
        return nil
    }
}

private let gHidService = CachedIOService("IOHIDSystem")
private let gGopService = CachedIOService("NativeGopDisplay")
private let gBattService = CachedIOService("AppleSmartBattery")

private func hidIdleSeconds() -> Double {
    guard let prop = gHidService.property("HIDIdleTime" as CFString) else { return 0 }
    if let n = prop as? NSNumber {
        return Double(n.uint64Value) / 1_000_000_000.0
    }
    return 0
}

private func isDisplayOn() -> Bool {
    if let prop = gGopService.property("sm8750-display-power" as CFString) {
        if let b = prop as? Bool { return b }
        if let n = prop as? NSNumber { return n.intValue != 0 }
    }
    return true
}

private func panelDisplayUUID() -> String? {
    if let s = gGopService.property("IOMFBUUID" as CFString) as? String, !s.isEmpty {
        return s
    }
    return nil
}

// MARK: - Dynamic Lockscreen Display-Config Sync (Zero-Hardcoding)
// WindowServer writes user resolution/scale/rotation changes to DisplayAnyUserSets,
// but leaves global DisplaySets and root's ByHost DisplaySets stale (e.g. legacy 120Hz or 1x).
// Mirroring DisplayAnyUserSets dynamically via CFPreferences keeps loginwindow matched to
// whatever resolution/rotation the user picks in System Settings with 0 steady-state writes.

private func intField(_ dict: [String: Any], _ key: String) -> Int? {
    if let n = dict[key] as? NSNumber { return n.intValue }
    if let i = dict[key] as? Int { return i }
    return nil
}

private func displayInfoValid(_ info: [String: Any]) -> Bool {
    guard let w = intField(info, "Wide"), let h = intField(info, "High"),
          let s = intField(info, "Scale"), let hz = intField(info, "Hz") else { return false }
    return w >= 320 && h >= 320 && s >= 1 && hz >= 30
}

private func displayInfoMatches(_ a: [String: Any], _ b: [String: Any]) -> Bool {
    for key in ["Wide", "High", "Scale", "Hz", "Depth"] {
        if intField(a, key) != intField(b, key) { return false }
    }
    return true
}

private func findSinglePanelEntry(in sets: [String: Any], uuid: String) -> (configIdx: Int, entry: [String: Any])? {
    guard let configs = sets["Configs"] as? [[String: Any]] else { return nil }
    for (idx, cfg) in configs.enumerated() {
        guard let dcs = cfg["DisplayConfig"] as? [[String: Any]], dcs.count == 1,
              let dc = dcs.first,
              (dc["UUID"] as? String) == uuid else { continue }
        return (idx, dc)
    }
    return nil
}

private func displaySetsMatchesTarget(_ existing: [String: Any]?, uuid: String, targetInfo: [String: Any], targetRotation: Int) -> Bool {
    guard let existing,
          let found = findSinglePanelEntry(in: existing, uuid: uuid),
          let cur = found.entry["CurrentInfo"] as? [String: Any],
          let unm = found.entry["UnmirrorInfo"] as? [String: Any],
          let rot = intField(found.entry, "Rotation") else { return false }
    return rot == targetRotation && displayInfoMatches(cur, targetInfo) && displayInfoMatches(unm, targetInfo)
}

private func buildSyncedDisplaySets(base: [String: Any]?, sourceAnyUserSets: [String: Any], uuid: String, targetInfo: [String: Any], targetRotation: Int) -> [String: Any] {
    var result = base ?? sourceAnyUserSets
    var configs = (result["Configs"] as? [[String: Any]]) ?? []
    var updated = false
    for idx in configs.indices {
        guard var dcs = configs[idx]["DisplayConfig"] as? [[String: Any]],
              dcs.count == 1,
              (dcs[0]["UUID"] as? String) == uuid else { continue }
        var entry = dcs[0]
        entry["CurrentInfo"] = targetInfo
        entry["UnmirrorInfo"] = targetInfo
        entry["Rotation"] = targetRotation
        dcs[0] = entry
        configs[idx]["DisplayConfig"] = dcs
        updated = true
        break
    }
    if !updated, let srcFound = findSinglePanelEntry(in: sourceAnyUserSets, uuid: uuid) {
        var entry = srcFound.entry
        entry["CurrentInfo"] = targetInfo
        entry["UnmirrorInfo"] = targetInfo
        entry["Rotation"] = targetRotation
        configs.append([
            "ConfigVersion": 1,
            "DisplayConfig": [entry]
        ])
    }
    result["Configs"] = configs
    if result["Version"] == nil {
        result["Version"] = sourceAnyUserSets["Version"] ?? 2
    }
    if result["Underscan"] == nil, let u = sourceAnyUserSets["Underscan"] {
        result["Underscan"] = u
    }
    return result
}

private func syncLockscreenDisplayConfigIfNeeded() -> Bool {
    guard let uuid = panelDisplayUUID() else { return false }
    CFPreferencesSynchronize(kWsDisplayDomain, kCFPreferencesAnyUser, kCFPreferencesCurrentHost)
    guard let anyUserSets = CFPreferencesCopyValue(
        "DisplayAnyUserSets" as CFString,
        kWsDisplayDomain,
        kCFPreferencesAnyUser,
        kCFPreferencesCurrentHost
    ) as? [String: Any],
    let srcFound = findSinglePanelEntry(in: anyUserSets, uuid: uuid),
    let targetInfo = srcFound.entry["CurrentInfo"] as? [String: Any],
    displayInfoValid(targetInfo),
    let targetRotation = intField(srcFound.entry, "Rotation") else {
        return false
    }

    var wroteAny = false

    // 1. Sync global /Library/Preferences/com.apple.windowserver.displays.plist -> DisplaySets
    let globalSets = CFPreferencesCopyValue(
        "DisplaySets" as CFString,
        kWsDisplayDomain,
        kCFPreferencesAnyUser,
        kCFPreferencesCurrentHost
    ) as? [String: Any]
    if !displaySetsMatchesTarget(globalSets, uuid: uuid, targetInfo: targetInfo, targetRotation: targetRotation) {
        let synced = buildSyncedDisplaySets(
            base: globalSets,
            sourceAnyUserSets: anyUserSets,
            uuid: uuid,
            targetInfo: targetInfo,
            targetRotation: targetRotation
        )
        CFPreferencesSetValue(
            "DisplaySets" as CFString,
            synced as CFDictionary,
            kWsDisplayDomain,
            kCFPreferencesAnyUser,
            kCFPreferencesCurrentHost
        )
        CFPreferencesSynchronize(kWsDisplayDomain, kCFPreferencesAnyUser, kCFPreferencesCurrentHost)
        wroteAny = true
    }

    // 2. Sync root's ByHost DisplaySets (loginwindow runs as UID 0)
    CFPreferencesSynchronize(kWsDisplayDomain, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost)
    let rootSets = CFPreferencesCopyValue(
        "DisplaySets" as CFString,
        kWsDisplayDomain,
        kCFPreferencesCurrentUser,
        kCFPreferencesCurrentHost
    ) as? [String: Any]
    if !displaySetsMatchesTarget(rootSets, uuid: uuid, targetInfo: targetInfo, targetRotation: targetRotation) {
        let synced = buildSyncedDisplaySets(
            base: rootSets,
            sourceAnyUserSets: anyUserSets,
            uuid: uuid,
            targetInfo: targetInfo,
            targetRotation: targetRotation
        )
        CFPreferencesSetValue(
            "DisplaySets" as CFString,
            synced as CFDictionary,
            kWsDisplayDomain,
            kCFPreferencesCurrentUser,
            kCFPreferencesCurrentHost
        )
        CFPreferencesSynchronize(kWsDisplayDomain, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost)
        wroteAny = true
    }

    return wroteAny
}

private func readBatteryLow() -> Bool {
    guard let dict = gBattService.properties() else { return false }
    let ext = (dict["ExternalConnected"] as? Bool) ?? ((dict["ExternalConnected"] as? NSNumber)?.intValue != 0)
    let pct = (dict["CurrentCapacity"] as? NSNumber)?.intValue ?? 100
    return !ext && pct <= 20
}

private func isKernelLowPowerMode() -> Bool {
    if let policy = readSysctlString("machdep.sm8750_policy"), policy.contains("Low Power Mode 1") {
        return true
    }
    return false
}

private func fileMtime(_ path: String) -> TimeInterval {
    var st = stat()
    guard stat(path, &st) == 0 else { return 0 }
    return Double(st.st_mtimespec.tv_sec) + Double(st.st_mtimespec.tv_nsec) * 1e-9
}

private func loadJSON<T: Decodable>(_ type: T.Type, path: String) -> T? {
    guard let data = try? Data(contentsOf: URL(fileURLWithPath: path)) else { return nil }
    return try? JSONDecoder().decode(T.self, from: data)
}

private func saveState(_ state: RefreshState) {
    guard let data = try? JSONEncoder().encode(state) else { return }
    let tmp = kStatePath + ".tmp"
    let url = URL(fileURLWithPath: tmp)
    if (try? data.write(to: url, options: .atomic)) != nil {
        chmod(tmp, 0o644)
        rename(tmp, kStatePath)
    }
}

private func ensureDefaultConfig() {
    if !FileManager.default.fileExists(atPath: kConfigPath) {
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys]
        if let data = try? enc.encode(RefreshConfig()) {
            try? data.write(to: URL(fileURLWithPath: kConfigPath))
            chmod(kConfigPath, 0o666)
        }
    }
    // Ensure non-root GUI user (EldenStatus.app) can update config inside sticky /Users/Shared
    chmod(kConfigPath, 0o666)
}

/// Adaptive sleep interval (microseconds) to keep wakeups minimal while preserving <=100 ms touch ramp-up.
private func nextPollIntervalUs(displayOn: Bool, mode: String, idleDropped: Bool, fixedOverride: Bool) -> useconds_t {
    if !displayOn { return 1_000_000 }       // 1.0 s while display is off (10x fewer wakeups)
    if mode != "auto" { return 500_000 }     // 500 ms in manual fixed-Hz mode
    if fixedOverride { return 500_000 }      // 500 ms while locked by Low Power Mode or game app
    if idleDropped { return 100_000 }        // 100 ms fast HIDIdleTime check for instant ramp-up on touch
    return 250_000                           // 250 ms while active at daily Hz awaiting idle_sec
}

// MARK: - Main Loop

ensureDefaultConfig()

var cfg = loadJSON(RefreshConfig.self, path: kConfigPath) ?? RefreshConfig()
var hint = loadJSON(RefreshHint.self, path: kHintPath) ?? RefreshHint()
var cfgMtime = fileMtime(kConfigPath)
var hintMtime = fileMtime(kHintPath)
var wsPlistMtime: TimeInterval = -1   // force initial check on daemon startup
var lastWsSyncCheck: TimeInterval = 0

var lastAppliedMode: Int32 = readSysctlInt32("machdep.sm8750_dpu_mode") ?? 1
var lastWrittenKey: RefreshStateKey? = nil
var lastMetaCheck: TimeInterval = 0
var lastPowerCheck: TimeInterval = 0
var lastModeSync: TimeInterval = 0
var cachedLowPower = false
var cachedBattLow = false
var cachedDisplayOn = true
var cachedIsGame = false

func recomputeIsGame(_ cfg: RefreshConfig, _ hint: RefreshHint) -> Bool {
    let hay = (hint.front_bundle + " " + hint.front_name).lowercased()
    guard !hay.trimmingCharacters(in: .whitespaces).isEmpty else { return false }
    return cfg.game_apps.contains(where: { !$0.isEmpty && hay.contains($0.lowercased()) })
}
cachedIsGame = recomputeIsGame(cfg, hint)

while true {
    let now = Date().timeIntervalSince1970

    // Throttle filesystem stat() and display-power checks to <= 2 Hz (every 500 ms).
    if now - lastMetaCheck >= 0.5 || lastWrittenKey == nil {
        lastMetaCheck = now
        let cm = fileMtime(kConfigPath)
        if cm != cfgMtime {
            cfgMtime = cm
            if let loaded = loadJSON(RefreshConfig.self, path: kConfigPath) {
                cfg = loaded
                cachedIsGame = recomputeIsGame(cfg, hint)
            }
        }

        let hm = fileMtime(kHintPath)
        if hm != hintMtime {
            hintMtime = hm
            if let loaded = loadJSON(RefreshHint.self, path: kHintPath) {
                hint = loaded
                cachedIsGame = recomputeIsGame(cfg, hint)
            }
        }

        let wm = fileMtime(kWsGlobalPlistPath)
        if wm != wsPlistMtime || (now - lastWsSyncCheck) >= 2.0 {
            lastWsSyncCheck = now
            wsPlistMtime = wm
            if syncLockscreenDisplayConfigIfNeeded() {
                wsPlistMtime = fileMtime(kWsGlobalPlistPath)
            }
        }

        cachedDisplayOn = isDisplayOn()
    }

    if now - lastPowerCheck >= 2.0 || lastWrittenKey == nil {
        lastPowerCheck = now
        cachedLowPower = isKernelLowPowerMode() || hint.low_power
        cachedBattLow = readBatteryLow()
    }

    var sleepUs: useconds_t = 1_000_000

    if cachedDisplayOn {
        let idle = (cfg.mode == "auto" && cfg.idle_drop && !(cachedLowPower || cachedBattLow) && !cachedIsGame)
            ? hidIdleSeconds()
            : 0.0

        var targetHz = 120
        var reason = "日常交互"
        var idleDropped = false
        var fixedOverride = false

        switch cfg.mode {
        case "60":
            targetHz = 60; reason = "手动省电"
        case "90":
            targetHz = 90; reason = "手动均衡"
        case "120":
            targetHz = 120; reason = "手动流畅"
        case "144":
            targetHz = 144; reason = "手动高刷"
        case "165":
            targetHz = 165; reason = "手动游戏"
        default: // "auto"
            let lowPwr = cachedLowPower || cachedBattLow
            let idleThreshold = max(1.5, cfg.idle_sec)

            if lowPwr {
                targetHz = cfg.low_power_hz
                reason = cachedLowPower ? "自动 · 低电量模式" : "自动 · 电量偏低"
                fixedOverride = true
            } else if cachedIsGame {
                targetHz = cfg.game_hz
                reason = "自动 · 游戏加速"
                fixedOverride = true
            } else if cfg.idle_drop && idle >= idleThreshold {
                targetHz = 60
                reason = "自动 · 静置省电"
                idleDropped = true
            } else {
                targetHz = (cfg.daily_hz == 90) ? 90 : 120
                reason = "自动 · 日常交互"
            }
        }

        let targetIdx = modeIndex(forHz: targetHz)
        // Re-read kernel sysctl only when switching or periodically (every 2 s) to detect external changes.
        if targetIdx != lastAppliedMode || (now - lastModeSync) >= 2.0 {
            lastModeSync = now
            let curIdx = readSysctlInt32("machdep.sm8750_dpu_mode") ?? lastAppliedMode
            if curIdx != targetIdx {
                if writeSysctlInt32("machdep.sm8750_dpu_mode", targetIdx) {
                    lastAppliedMode = targetIdx
                } else {
                    lastAppliedMode = curIdx
                }
            } else {
                lastAppliedMode = curIdx
            }
        }

        let lowPwrFlag = cachedLowPower || cachedBattLow
        let key = RefreshStateKey(
            active_hz: hz(forModeIndex: lastAppliedMode),
            mode_index: Int(lastAppliedMode),
            config_mode: cfg.mode,
            reason: reason,
            low_power: lowPwrFlag,
            display_on: true
        )
        // Event-gated write: zero steady-state APFS disk churn when refresh state is unchanged.
        if key != lastWrittenKey {
            saveState(RefreshState(
                active_hz: key.active_hz,
                mode_index: key.mode_index,
                config_mode: key.config_mode,
                reason: key.reason,
                idle_sec: idle,
                low_power: key.low_power,
                display_on: true,
                updated_at: now
            ))
            lastWrittenKey = key
        }

        sleepUs = nextPollIntervalUs(displayOn: true, mode: cfg.mode, idleDropped: idleDropped, fixedOverride: fixedOverride)
    } else {
        let lowPwrFlag = cachedLowPower || cachedBattLow
        let key = RefreshStateKey(
            active_hz: hz(forModeIndex: lastAppliedMode),
            mode_index: Int(lastAppliedMode),
            config_mode: cfg.mode,
            reason: "息屏休眠",
            low_power: lowPwrFlag,
            display_on: false
        )
        if key != lastWrittenKey {
            saveState(RefreshState(
                active_hz: key.active_hz,
                mode_index: key.mode_index,
                config_mode: key.config_mode,
                reason: key.reason,
                idle_sec: 0,
                low_power: key.low_power,
                display_on: false,
                updated_at: now
            ))
            lastWrittenKey = key
        }
        sleepUs = 1_000_000
    }

    usleep(sleepUs)
}
