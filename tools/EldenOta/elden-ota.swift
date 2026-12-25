// SPDX-License-Identifier: BSD-2-Clause-Patent
// elden-ota — Safe on-device BOOT.BIN updater for Lenovo Legion Y700 Gen 4 (TB322FC / elden).
// Uses NativeUfs + EldenEspDisk lease-gated macos_esp (default RO; root arms machdep.elden_esp_rw_lease).
// Strictly NEVER touches sda1..sda15 or sda19; preserves DRID v2 EFI/DARWIN/IDENTITY.BIN byte-for-byte.
//
// Safety invariants:
//   - Parses CommandLine + ADT /chosen/erhai-boot-args and enforces verify_release.py hardware redlines.
//   - Flushes written files with O_RDWR + F_FULLFSYNC (fallback fsync) and verifies SHA-256 with F_NOCACHE.
//   - Renews the RW lease before backup, staging write, and final atomic POSIX rename(tmp, BOOT.BIN).
//   - Backs up previous BOOT.BIN to EFI/DARWIN/BOOT.PREV.BIN (the exact path UEFI DarwinLoader.c
//     auto-boots after 2 failed boots via macos_nvram boot_guard counters or KC load failure).
//   - Clears ErhaiBootMailbox boot-guard attempts after apply/rollback so the new image starts with
//     a clean 2-attempt runway; also exposes `elden-ota clear-attempts` for LoginWindow/Aqua LaunchAgent.
//   - Fails closed on battery telemetry failure (require AC Power or >= 50%; override via --force-battery)
//     and on insufficient free space for BOOT.PREV.BIN backup (override via --allow-no-backup).
//   - Clears com.apple.loginwindow autoLoginUserScreenLocked by default so headless OTA reboots cleanly
//     into desktop; pass --keep-screen-lock to preserve the lock preference.

import CryptoKit
import Darwin
import Foundation
import IOKit

enum OtaError: Error, CustomStringConvertible {
    case usage(String)
    case rootRequired
    case deviceNotFound(String)
    case safetyCheckFailed(String)
    case sysctlFailed(String)
    case commandFailed(String)
    case verificationFailed(String)

    var description: String {
        switch self {
        case .usage(let m): return "Usage error: \(m)"
        case .rootRequired: return "Root privileges required (run with sudo)"
        case .deviceNotFound(let m): return "ESP device error: \(m)"
        case .safetyCheckFailed(let m): return "SAFETY REDLINE BLOCKED: \(m)"
        case .sysctlFailed(let m): return "sysctl error: \(m)"
        case .commandFailed(let m): return "Command failed: \(m)"
        case .verificationFailed(let m): return "Verification failed: \(m)"
        }
    }
}

struct CmdResult {
    let code: Int32
    let out: String
}

func runCmd(_ path: String, _ args: [String]) -> CmdResult {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: path)
    p.arguments = args
    let pipe = Pipe()
    p.standardOutput = pipe
    p.standardError = pipe
    do {
        try p.run()
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        p.waitUntilExit()
        return CmdResult(code: p.terminationStatus, out: String(data: data, encoding: .utf8) ?? "")
    } catch {
        return CmdResult(code: -1, out: error.localizedDescription)
    }
}

func posixErrnoString(_ err: Int32) -> String {
    "errno=\(err) (\(String(cString: strerror(err))))"
}

/// Flush file data and metadata down to physical UFS media via F_FULLFSYNC (with verified fsync fallback).
func fullSyncFile(_ url: URL) throws {
    let fd = Darwin.open(url.path, O_RDWR)
    guard fd >= 0 else {
        throw OtaError.commandFailed("open(O_RDWR) failed for \(url.lastPathComponent): \(posixErrnoString(errno))")
    }
    defer { Darwin.close(fd) }

    if fcntl(fd, F_FULLFSYNC) == 0 {
        return
    }
    let fullErr = errno
    if fullErr == ENOTSUP || fullErr == EINVAL || fullErr == ENOTTY {
        fputs("[WARN] F_FULLFSYNC unsupported on \(url.lastPathComponent) (\(posixErrnoString(fullErr))); falling back to fsync()\n", stderr)
        if Darwin.fsync(fd) == 0 {
            return
        }
        throw OtaError.commandFailed("fsync() failed for \(url.lastPathComponent): \(posixErrnoString(errno))")
    }
    throw OtaError.commandFailed("F_FULLFSYNC failed for \(url.lastPathComponent): \(posixErrnoString(fullErr))")
}

/// Flush directory metadata after rename/create operations on FAT32.
func fullSyncDirectory(_ dirUrl: URL) {
    let fd = Darwin.open(dirUrl.path, O_RDONLY)
    guard fd >= 0 else { return }
    defer { Darwin.close(fd) }
    if fcntl(fd, F_FULLFSYNC) != 0 {
        _ = Darwin.fsync(fd)
    }
}

/// Atomic same-directory replacement via POSIX rename(2) (no delete-then-move disappearance window).
func atomicReplaceFile(from src: URL, to dst: URL) throws {
    if Darwin.rename(src.path, dst.path) != 0 {
        throw OtaError.commandFailed("rename(\(src.lastPathComponent) -> \(dst.lastPathComponent)) failed: \(posixErrnoString(errno))")
    }
    fullSyncDirectory(dst.deletingLastPathComponent())
}

/// Stream SHA-256 over a file; when `noCache` is true, sets F_NOCACHE to bypass VFS/UBC RAM cache.
func sha256Hex(file url: URL, noCache: Bool = false) throws -> String {
    let fd = Darwin.open(url.path, O_RDONLY)
    guard fd >= 0 else {
        throw OtaError.commandFailed("open(O_RDONLY) failed for \(url.lastPathComponent): \(posixErrnoString(errno))")
    }
    defer { Darwin.close(fd) }

    if noCache {
        if fcntl(fd, F_NOCACHE, 1) != 0 {
            fputs("[WARN] fcntl(F_NOCACHE) failed for \(url.lastPathComponent): \(posixErrnoString(errno))\n", stderr)
        }
    }

    var hasher = SHA256()
    let bufSize = 1024 * 1024
    let buf = UnsafeMutableRawPointer.allocate(byteCount: bufSize, alignment: 4096)
    defer { buf.deallocate() }

    while true {
        let n = Darwin.read(fd, buf, bufSize)
        if n > 0 {
            hasher.update(bufferPointer: UnsafeRawBufferPointer(start: buf, count: n))
        } else if n == 0 {
            break
        } else {
            if errno == EINTR { continue }
            throw OtaError.commandFailed("read() failed for \(url.lastPathComponent): \(posixErrnoString(errno))")
        }
    }
    return hasher.finalize().map { String(format: "%02x", $0) }.joined()
}

func readSysctlInt(_ name: String) -> Int32? {
    var val: Int32 = 0
    var sz = MemoryLayout<Int32>.size
    if sysctlbyname(name, &val, &sz, nil, 0) != 0 { return nil }
    return val
}

func writeSysctlInt(_ name: String, _ value: Int32) throws {
    var v = value
    if sysctlbyname(name, nil, nil, &v, MemoryLayout<Int32>.size) != 0 {
        throw OtaError.sysctlFailed("\(name)=\(value) \(posixErrnoString(errno))")
    }
}

func renewEspRwLease(seconds: Int32 = 120) throws {
    try writeSysctlInt("machdep.elden_esp_rw_lease", seconds)
    let rem = readSysctlInt("machdep.elden_esp_rw_lease") ?? 0
    guard rem >= max(10, seconds / 2) else {
        throw OtaError.sysctlFailed("machdep.elden_esp_rw_lease renewal failed (remaining=\(rem)s, requested=\(seconds)s)")
    }
}

struct EspDeviceInfo {
    let bsdName: String
    let firstLba: UInt64
    let blocks: UInt64
    var devPath: String { "/dev/\(bsdName)" }
    var rawDevPath: String { "/dev/r\(bsdName)" }
}

func findEldenEspDevice() throws -> EspDeviceInfo {
    guard let match = IOServiceMatching("EldenEspDisk") else {
        throw OtaError.deviceNotFound("IOServiceMatching(EldenEspDisk) failed")
    }
    var it: io_iterator_t = 0
    let kr = IOServiceGetMatchingServices(kIOMainPortDefault, match, &it)
    guard kr == KERN_SUCCESS else {
        throw OtaError.deviceNotFound("IOServiceGetMatchingServices kr=\(kr)")
    }
    defer { IOObjectRelease(it) }

    let svc = IOIteratorNext(it)
    guard svc != 0 else {
        throw OtaError.deviceNotFound("EldenEspDisk not found in IORegistry (kernel lacks leased ESP support)")
    }
    defer { IOObjectRelease(svc) }

    let firstLba = (IORegistryEntryCreateCFProperty(svc, "EldenEspFirstLba" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() as? NSNumber)?.uint64Value ?? 0
    let blocks = (IORegistryEntryCreateCFProperty(svc, "EldenEspBlocks" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() as? NSNumber)?.uint64Value ?? 0
    guard firstLba >= 6_000_000 && blocks >= 65_536 else {
        throw OtaError.safetyCheckFailed("Refusing suspicious ESP bounds firstLba=\(firstLba) blocks=\(blocks)")
    }

    // BFS children for IOMedia BSD Name
    var queue: [io_registry_entry_t] = [svc]
    IOObjectRetain(svc)
    var foundBsd: String? = nil
    while !queue.isEmpty && foundBsd == nil {
        let cur = queue.removeFirst()
        defer { IOObjectRelease(cur) }
        if IOObjectConformsTo(cur, "IOMedia") != 0 {
            if let bsd = IORegistryEntryCreateCFProperty(cur, "BSD Name" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() as? String,
               bsd.hasPrefix("disk") {
                foundBsd = bsd
                break
            }
        }
        var childIt: io_iterator_t = 0
        if IORegistryEntryGetChildIterator(cur, kIOServicePlane, &childIt) == KERN_SUCCESS {
            defer { IOObjectRelease(childIt) }
            while true {
                let child = IOIteratorNext(childIt)
                if child == 0 { break }
                queue.append(child)
            }
        }
    }
    while !queue.isEmpty { IOObjectRelease(queue.removeFirst()) }

    guard let bsd = foundBsd else {
        throw OtaError.deviceNotFound("EldenEspDisk has no child IOMedia BSD Name")
    }
    return EspDeviceInfo(bsdName: bsd, firstLba: firstLba, blocks: blocks)
}

func checkBatterySafe(forceBattery: Bool) throws {
    let minBatteryPct = 50
    let r = runCmd("/usr/bin/pmset", ["-g", "batt"])
    if r.code != 0 {
        let msg = "pmset -g batt failed (exit \(r.code)); cannot verify battery safety"
        if forceBattery {
            fputs("[WARN] \(msg) — continuing due to --force-battery\n", stderr)
            return
        }
        throw OtaError.safetyCheckFailed("\(msg) (pass --force-battery to override)")
    }
    if r.out.contains("AC Power") { return }
    if let range = r.out.range(of: #"\d+%"#, options: .regularExpression) {
        let pctStr = r.out[range].dropLast()
        if let pct = Int(pctStr), pct >= minBatteryPct { return }
        let msg = "Battery too low for OTA (\(pctStr)%, require >= \(minBatteryPct)% or AC Power)"
        if forceBattery {
            fputs("[WARN] \(msg) — continuing due to --force-battery\n", stderr)
            return
        }
        throw OtaError.safetyCheckFailed("\(msg) (plug in power or pass --force-battery)")
    }
    let msg = "Could not parse battery percentage from pmset -g batt output"
    if forceBattery {
        fputs("[WARN] \(msg) — continuing due to --force-battery\n", stderr)
        return
    }
    throw OtaError.safetyCheckFailed("\(msg) (pass --force-battery to override)")
}

/// Parse decimal or 0x-prefixed hexadecimal integer strings (matching Python int(s, 0)).
func parseIntAuto(_ raw: String) -> Int? {
    let s = raw.trimmingCharacters(in: .whitespacesAndNewlines)
    if s.hasPrefix("0x") || s.hasPrefix("0X") {
        return Int(s.dropFirst(2), radix: 16)
    }
    return Int(s, radix: 10)
}

/// Mirror scripts/verify_release.py::extract_boot_args (CommandLine + ADT /chosen/erhai-boot-args).
func extractBootArgs(from data: Data) -> String? {
    let primaryNeedle = Data("-v sheng-smp=".utf8)
    let fallbackNeedle = Data("sheng-smp=".utf8)
    guard let startRange = data.range(of: primaryNeedle) ?? data.range(of: fallbackNeedle) else {
        return nil
    }
    let start = startRange.lowerBound
    let scanEnd = min(data.endIndex, start + 2048)
    let nulRange = data.range(of: Data([0]), options: [], in: start..<scanEnd)
    let headEnd = nulRange?.lowerBound ?? scanEnd
    let head = String(decoding: data[start..<headEnd], as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)

    // ADT property encoding: 32-byte NUL-padded name + uint32le length + value bytes.
    var adtKey = Data("erhai-boot-args".utf8)
    adtKey.append(Data(repeating: 0, count: max(0, 32 - adtKey.count)))
    if let kRange = data.range(of: adtKey) {
        let lenOff = kRange.lowerBound + 32
        if lenOff + 4 <= data.endIndex {
            let b0 = UInt32(data[lenOff])
            let b1 = UInt32(data[lenOff + 1]) << 8
            let b2 = UInt32(data[lenOff + 2]) << 16
            let b3 = UInt32(data[lenOff + 3]) << 24
            let valLen = Int(b0 | b1 | b2 | b3)
            let valStart = lenOff + 4
            if valLen > 0 && valLen <= 4096 && valStart + valLen <= data.endIndex {
                var slice = data[valStart..<(valStart + valLen)]
                while let last = slice.last, last == 0 {
                    slice = slice.dropLast()
                }
                let tail = String(decoding: slice, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
                if !tail.isEmpty {
                    return "\(head) \(tail)"
                }
            }
        }
    }
    return head
}

func containsAscii(_ data: Data, _ needle: String) -> Bool {
    data.range(of: Data(needle.utf8)) != nil
}

func readUInt32LE(_ data: Data, at offset: Int) -> UInt32 {
    let b0 = UInt32(data[offset])
    let b1 = UInt32(data[offset + 1]) << 8
    let b2 = UInt32(data[offset + 2]) << 16
    let b3 = UInt32(data[offset + 3]) << 24
    return b0 | b1 | b2 | b3
}

func readUInt64LE(_ data: Data, at offset: Int) -> UInt64 {
    let lo = UInt64(readUInt32LE(data, at: offset))
    let hi = UInt64(readUInt32LE(data, at: offset + 4))
    return lo | (hi << 32)
}

/// Scope SmartSens marker checks to the Mach-O MH_FILESET kernelcollection payload
/// (excluding appended project.img APFS NOTICE/LICENSE prose); synthetic buffers
/// without an MH_FILESET header fall back to scanning the full buffer.
func kernelPayloadSlice(_ data: Data) -> Data {
    let magic = Data([0xcf, 0xfa, 0xed, 0xfe])
    let scanLimit = min(data.endIndex, 65536)
    var searchStart = data.startIndex
    while searchStart < scanLimit,
          let range = data.range(of: magic, options: [], in: searchStart..<scanLimit) {
        let pos = range.lowerBound
        if pos + 32 <= data.endIndex {
            let ftype = readUInt32LE(data, at: pos + 12)
            let ncmds = Int(readUInt32LE(data, at: pos + 16))
            if ftype == 12 { // MH_FILESET
                var end: UInt64 = 0
                var off = pos + 32
                for _ in 0..<ncmds {
                    if off + 8 > data.endIndex { break }
                    let cmd = readUInt32LE(data, at: off)
                    let csz = Int(readUInt32LE(data, at: off + 4))
                    if csz < 8 { break }
                    if cmd == 0x19 && off + 56 <= data.endIndex { // LC_SEGMENT_64
                        let foff = readUInt64LE(data, at: off + 40)
                        let fsz = readUInt64LE(data, at: off + 48)
                        let (segEnd, overflow) = foff.addingReportingOverflow(fsz)
                        if !overflow && segEnd > end {
                            end = segEnd
                        }
                    }
                    off += csz
                }
                if end > 0 && end <= UInt64(data.endIndex - pos) {
                    return data[data.startIndex..<(pos + Int(end))]
                }
            }
        }
        searchStart = pos + 4
    }
    return data
}

func tokenValues(_ tokens: [String], prefix: String) -> [String] {
    tokens.compactMap { tok in
        guard tok.hasPrefix(prefix) else { return nil }
        return String(tok.dropFirst(prefix.count))
    }
}

/// Validate BOOT.BIN against size, optional SHA-256, banned hardware hazards, boot-args, and marker pairings.
func validateBootBin(_ path: URL, expectedSha: String?) throws -> String {
    let resolved = path.resolvingSymlinksInPath()
    let attrs = try FileManager.default.attributesOfItem(atPath: resolved.path)
    let size = (attrs[.size] as? NSNumber)?.uint64Value ?? 0
    guard size >= 80 * 1024 * 1024 && size <= 300 * 1024 * 1024 else {
        throw OtaError.safetyCheckFailed("BOOT.BIN size \(size) B outside safe range 80..300 MiB")
    }
    let sha = try sha256Hex(file: resolved)
    if let exp = expectedSha?.lowercased(), !exp.isEmpty, sha != exp {
        throw OtaError.verificationFailed("Input SHA-256 mismatch: got \(sha), expected \(exp)")
    }

    let data = try Data(contentsOf: resolved, options: .mappedIfSafe)

    // 1. Permanently banned OnePlus hardware-hazard modules / strings
    let banned: [String] = [
        "org.erhai.driver.ErhaiPump",
        "org.erhai.driver.ErhaiPenCharger",
        "org.erhai.driver.ErhaiKeyboard",
        "ErhaiAudio: AW88261",
        "all six AW88261",
        "ErhaiAudio: amp probe bus",
    ]
    for bad in banned {
        if containsAscii(data, bad) {
            throw OtaError.safetyCheckFailed("Banned OnePlus marker '\(bad)' found in \(path.lastPathComponent)")
        }
    }

    // 2. Parse boot-args (CommandLine + ADT /chosen/erhai-boot-args)
    guard let bootArgsStr = extractBootArgs(from: data), !bootArgsStr.isEmpty else {
        throw OtaError.safetyCheckFailed("Could not locate boot-args string ('sheng-smp=') in \(path.lastPathComponent)")
    }
    let tokens = bootArgsStr.split(whereSeparator: { $0.isWhitespace }).map(String.init)
    let tokenSet = Set(tokens)

    // 3. Hardware watchdog boot guard >= 180s
    let guardVals = tokenValues(tokens, prefix: "erhai-boot-guard=")
    guard let guardRaw = guardVals.first, let guardSec = parseIntAuto(guardRaw) else {
        throw OtaError.safetyCheckFailed("Required boot-arg 'erhai-boot-guard=<seconds>' missing or unparseable (32s hardware watchdog hazard!)")
    }
    if guardSec < 180 {
        throw OtaError.safetyCheckFailed("erhai-boot-guard=\(guardSec) is too short (< 180s)")
    } else if guardSec < 300 {
        fputs("[WARN] erhai-boot-guard=\(guardSec) < 300s (may trip on slow post-power-cut APFS fsck)\n", stderr)
    }

    // 4. Touch / Display rotation & flip invariants
    let hasTouch = containsAscii(data, "org.erhai.driver.ErhaiTouch")
    if hasTouch && tokenSet.contains("native-gop-display-builtin=0") {
        throw OtaError.safetyCheckFailed("FORBIDDEN: native-gop-display-builtin=0 breaks ErhaiTouch direct-touch routing")
    }
    let dispRot = tokenValues(tokens, prefix: "native-gop-display-rotate=").first ?? "0"
    let touchRot = tokenValues(tokens, prefix: "erhai-touch-fixed-rotate=").first ?? "0"
    if dispRot != "0" && dispRot != "90" {
        throw OtaError.safetyCheckFailed("FORBIDDEN: unsupported native-gop-display-rotate=\(dispRot) (only 0 or 90)")
    }
    if touchRot != "0" && touchRot != "90" {
        throw OtaError.safetyCheckFailed("FORBIDDEN: unsupported erhai-touch-fixed-rotate=\(touchRot) (only 0 or 90)")
    }
    if hasTouch && dispRot != touchRot {
        throw OtaError.safetyCheckFailed("FORBIDDEN: native-gop-display-rotate=\(dispRot) != erhai-touch-fixed-rotate=\(touchRot)")
    }
    if tokenSet.contains("native-gop-display-flip=1") && dispRot == "90" {
        throw OtaError.safetyCheckFailed("FORBIDDEN: native-gop-display-flip=1 cannot be combined with native-gop-display-rotate=90")
    }

    // 5. USB cold-steps safety: forbid bit 1 (kStepRepeater @fd00) when sm8750-usb=2
    if tokenSet.contains("sm8750-usb=2") {
        let stepVals = tokenValues(tokens, prefix: "sm8750-usb-cold-steps=")
        guard let stepRaw = stepVals.first, let stepVal = parseIntAuto(stepRaw) else {
            throw OtaError.safetyCheckFailed("sm8750-usb=2 requires sm8750-usb-cold-steps (missing/unparseable; use 0x15 to avoid PMIC repeater @fd00)")
        }
        if (stepVal & 0x02) != 0 {
            throw OtaError.safetyCheckFailed("FORBIDDEN: sm8750-usb-cold-steps=\(stepRaw) has bit 1 (kStepRepeater @fd00) set; elden uses PTN3222 @4f (use 0x15)")
        }
        if (stepVal & 0x01) == 0 {
            fputs("[WARN] sm8750-usb-cold-steps=\(stepRaw) omits bit 0 (kStepRails); cold USB may fail (recommended 0x15)\n", stderr)
        }
    }

    // 6. Dual AW88461 audio redlines: marker + mode + elden-audio-atten >= 107 (~-9 dB floor)
    let hasAudioDrv = containsAscii(data, "org.erhai.driver.ErhaiAudio") || containsAscii(data, "org.erhai.driver.ErhaiAudioOutput")
    let audioModes = tokenValues(tokens, prefix: "elden-audio=")
    let audioActive = hasAudioDrv || audioModes.contains(where: { $0 != "0" })
    if audioActive {
        guard containsAscii(data, "EldenAw88461:") else {
            throw OtaError.safetyCheckFailed("AUDIO SAFETY REDLINE: 'EldenAw88461:' marker missing in \(path.lastPathComponent)")
        }
        if let amode = audioModes.first, amode != "1" && amode != "2" {
            throw OtaError.safetyCheckFailed("AUDIO SAFETY REDLINE: unsupported elden-audio=\(amode) (must be 1 or 2)")
        } else if audioModes.isEmpty && hasAudioDrv {
            throw OtaError.safetyCheckFailed("AUDIO SAFETY REDLINE: ErhaiAudio present without elden-audio=1 or 2")
        }
        let attenVals = tokenValues(tokens, prefix: "elden-audio-atten=")
        guard let attenRaw = attenVals.first, let attenN = parseIntAuto(attenRaw) else {
            throw OtaError.safetyCheckFailed("AUDIO SAFETY REDLINE: missing/unparseable elden-audio-atten (require >= 107 anti-burnout floor)")
        }
        if attenN < 107 {
            throw OtaError.safetyCheckFailed("AUDIO SAFETY REDLINE: elden-audio-atten=\(attenN) < 107 (~-9 dB anti-burnout floor)!")
        }
    }

    // 7. DP-0 read-only FSA4480 & erhai-port-events redline
    let dpVals = tokenValues(tokens, prefix: "elden-dp=")
    if let dp = dpVals.first {
        if dp != "0" && dp != "1" {
            throw OtaError.safetyCheckFailed("DP-0 REDLINE: unsupported elden-dp=\(dp) (only 0 or 1 read-only allowed)")
        }
        if dp == "1" && !containsAscii(data, "EldenDpFsa4480:") {
            throw OtaError.safetyCheckFailed("DP-0 REDLINE: elden-dp=1 requires 'EldenDpFsa4480:' marker")
        }
    }
    let peVals = tokenValues(tokens, prefix: "erhai-port-events=")
    if let pe = peVals.first, pe != "0" {
        let dp0Ok = (pe == "1") && (dpVals.first == "1") && containsAscii(data, "EldenDpFsa4480:")
        if !dp0Ok {
            throw OtaError.safetyCheckFailed("FORBIDDEN: erhai-port-events=\(pe) requires elden-dp=1 + EldenDpFsa4480: marker (no WCD9390-USBSS on elden)")
        }
    }

    // 8. Wave 2 clean-room feature marker pairings
    let wave2Pairs: [(arg: String, marker: String, label: String)] = [
        ("elden-charge-ctrl=", "EldenChargeLimit:", "CHARGE LIMIT"),
        ("elden-haptics=", "EldenHaptics:", "HAPTICS"),
        ("elden-pen=", "EldenPen:", "STYLUS"),
        ("elden-cam-probe=", "EldenCameraC0:", "CAMERA C0"),
    ]
    for pair in wave2Pairs {
        if let val = tokenValues(tokens, prefix: pair.arg).first {
            if val != "0" && val != "1" {
                throw OtaError.safetyCheckFailed("\(pair.label) REDLINE: unsupported \(pair.arg)\(val) (must be 0 or 1)")
            }
            if val == "1" && !containsAscii(data, pair.marker) {
                throw OtaError.safetyCheckFailed("\(pair.label) REDLINE: \(pair.arg)1 requires '\(pair.marker)' marker in \(path.lastPathComponent)")
            }
        }
    }

    // 9. Camera C1-C3 GC08A8 redline (ban unadapted OnePlus SmartSens sensors inside MH_FILESET)
    let hasCamDrv = containsAscii(data, "org.erhai.driver.Sm8750Camera")
    if hasCamDrv {
        let kcData = kernelPayloadSlice(data)
        guard containsAscii(kcData, "EldenCameraGC08A8:") else {
            throw OtaError.safetyCheckFailed("CAMERA REDLINE: org.erhai.driver.Sm8750Camera missing 'EldenCameraGC08A8:' marker")
        }
        for badCam in ["SC820CS", "sc820cs", "SC1300CS", "sc1300cs", "SmartSens"] {
            if containsAscii(kcData, badCam) {
                throw OtaError.safetyCheckFailed("CAMERA REDLINE: banned OnePlus camera sensor marker '\(badCam)' found alongside Sm8750Camera")
            }
        }
    }
    if let ecam = tokenValues(tokens, prefix: "elden-cam=").first {
        if ecam != "0" && ecam != "1" {
            throw OtaError.safetyCheckFailed("CAMERA REDLINE: unsupported elden-cam=\(ecam) (must be 0 or 1)")
        }
        if ecam == "1" {
            if !hasCamDrv {
                throw OtaError.safetyCheckFailed("CAMERA REDLINE: elden-cam=1 requires org.erhai.driver.Sm8750Camera")
            }
            if !containsAscii(data, "EldenCameraGC08A8:") {
                throw OtaError.safetyCheckFailed("CAMERA REDLINE: elden-cam=1 requires 'EldenCameraGC08A8:' marker")
            }
        }
    }
    if let ecamC2 = tokenValues(tokens, prefix: "elden-cam-c2=").first {
        if ecamC2 != "0" && ecamC2 != "1" {
            throw OtaError.safetyCheckFailed("CAMERA C2 REDLINE: unsupported elden-cam-c2=\(ecamC2) (must be 0 or 1)")
        }
        if ecamC2 == "1" {
            if tokenValues(tokens, prefix: "elden-cam=").first != "1" {
                throw OtaError.safetyCheckFailed("CAMERA C2 REDLINE: elden-cam-c2=1 requires elden-cam=1")
            }
            if !hasCamDrv || !containsAscii(data, "EldenCamC2:") {
                throw OtaError.safetyCheckFailed("CAMERA C2 REDLINE: elden-cam-c2=1 requires Sm8750Camera + 'EldenCamC2:' marker")
            }
        }
    }

    // 10. TB322FC rear torch (0x09 2-ch / 500 mA cap) & SDCC2 microSD (RO-first) gates
    let hasTorchDrv = containsAscii(data, "org.erhai.driver.Sm8750Torch")
    if hasTorchDrv && !containsAscii(data, "EldenTorch:") {
        throw OtaError.safetyCheckFailed("TORCH REDLINE: org.erhai.driver.Sm8750Torch missing 'EldenTorch:' marker (require ERHAI_BOARD=elden 0x09 500 mA build)")
    }
    if let tv = tokenValues(tokens, prefix: "sm8750-torch=").first {
        if tv != "0" && tv != "1" && tv != "2" {
            throw OtaError.safetyCheckFailed("TORCH REDLINE: unsupported sm8750-torch=\(tv) (must be 0, 1, or 2)")
        }
        if (tv == "1" || tv == "2") && (!hasTorchDrv || !containsAscii(data, "EldenTorch:")) {
            throw OtaError.safetyCheckFailed("TORCH REDLINE: sm8750-torch=\(tv) requires Sm8750Torch + 'EldenTorch:' marker")
        }
    }
    if let sv = tokenValues(tokens, prefix: "elden-sdhc=").first {
        if sv != "0" && sv != "1" && sv != "2" {
            throw OtaError.safetyCheckFailed("SDHC REDLINE: unsupported elden-sdhc=\(sv) (must be 0, 1=RO, or 2=RW)")
        }
        if (sv == "1" || sv == "2") && !containsAscii(data, "EldenSdhc:") {
            throw OtaError.safetyCheckFailed("SDHC REDLINE: elden-sdhc=\(sv) requires 'EldenSdhc:' marker")
        }
    }

    return sha
}

func withMountedEsp<T>(_ dev: EspDeviceInfo, writable: Bool, body: (URL) throws -> T) throws -> T {
    if writable && geteuid() != 0 { throw OtaError.rootRequired }
    _ = runCmd("/usr/sbin/diskutil", ["unmount", "force", dev.devPath])

    var leaseArmed = false
    if writable {
        try renewEspRwLease(seconds: 120)
        leaseArmed = true
        usleep(250_000) // Allow IOMedia::isWritable() notification to settle
    }
    defer {
        if leaseArmed {
            try? writeSysctlInt("machdep.elden_esp_rw_lease", 0)
        }
    }

    let mnt = URL(fileURLWithPath: "/private/tmp/elden-ota-esp-\(getpid())-\(UInt32.random(in: 1000...9999))")
    try FileManager.default.createDirectory(at: mnt, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: mnt) }

    let mArgs = writable
        ? ["mount", "-mountPoint", mnt.path, dev.devPath]
        : ["mount", "readOnly", "-mountPoint", mnt.path, dev.devPath]
    let mRes = runCmd("/usr/sbin/diskutil", mArgs)
    guard mRes.code == 0 else {
        throw OtaError.commandFailed("diskutil \(mArgs.joined(separator: " ")) failed (\(mRes.code)): \(mRes.out)")
    }

    var outVal: T? = nil
    var bodyErr: Error? = nil
    do {
        outVal = try body(mnt)
    } catch {
        bodyErr = error
    }

    if writable {
        // Ensure lease stays valid during final dirty-buffer flush and unmount FAT update.
        try? renewEspRwLease(seconds: 60)
    }
    sync()
    let uRes = runCmd("/usr/sbin/diskutil", ["unmount", dev.devPath])
    if uRes.code != 0 {
        _ = runCmd("/usr/sbin/diskutil", ["unmount", "force", dev.devPath])
    }

    if writable {
        try? writeSysctlInt("machdep.elden_esp_rw_lease", 0)
        leaseArmed = false
        let fsck = runCmd("/sbin/fsck_msdos", ["-n", dev.rawDevPath])
        if fsck.code != 0 {
            throw OtaError.verificationFailed("fsck_msdos -n \(dev.rawDevPath) FAILED (\(fsck.code)):\n\(fsck.out)")
        }
    }
    if let err = bodyErr { throw err }
    return outVal!
}

func finalizeLoginLockAndSync(keepScreenLock: Bool) {
    if !keepScreenLock {
        _ = runCmd("/usr/bin/defaults", ["delete", "/Library/Preferences/com.apple.loginwindow", "autoLoginUserScreenLocked"])
    }
    sync()
}

/// Clear macos_nvram boot-guard attempt counters through ErhaiBootMailbox (matches boot-switch clear-attempts).
@discardableResult
func clearBootGuardAttempts(strict: Bool) throws -> Bool {
    let svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ErhaiBootMailbox"))
    guard svc != 0 else {
        let msg = "ErhaiBootMailbox kernel service not loaded"
        if strict { throw OtaError.deviceNotFound(msg) }
        fputs("[WARN] \(msg); skipping macos_nvram boot-guard clear-attempts\n", stderr)
        return false
    }
    defer { IOObjectRelease(svc) }
    let kr = IORegistryEntrySetCFProperty(svc, "clear-attempts" as CFString, kCFBooleanTrue)
    guard kr == KERN_SUCCESS else {
        let msg = "ErhaiBootMailbox refused clear-attempts (kr=0x\(String(kr, radix: 16)))"
        if strict { throw OtaError.commandFailed(msg) }
        fputs("[WARN] \(msg)\n", stderr)
        return false
    }
    return true
}

func cmdClearAttempts() throws {
    _ = try clearBootGuardAttempts(strict: true)
    print("PASS: ErhaiBootMailbox cleared macos_nvram boot-guard attempt counters.")
}

func cmdStatus() throws {
    let dev = try findEldenEspDevice()
    let lease = readSysctlInt("machdep.elden_esp_rw_lease") ?? -1
    let mbSvc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ErhaiBootMailbox"))
    let hasMailbox = (mbSvc != 0)
    if mbSvc != 0 { IOObjectRelease(mbSvc) }
    let fm = FileManager.default
    let healthyAgent = fm.fileExists(atPath: "/Library/LaunchAgents/org.erhai.boot-healthy.plist")
        || fm.fileExists(atPath: "/Library/LaunchAgents/org.elden.boot-healthy.plist")

    print("EldenEspDisk : \(dev.devPath) (LBA \(dev.firstLba)..\(dev.firstLba + dev.blocks - 1), \((dev.blocks * 4096) >> 20) MiB)")
    print("RW Lease     : \(lease) s (\(lease > 0 ? "RW ARMED" : "LOCKED RO"))")
    print("BootGuard    : ErhaiBootMailbox=\(hasMailbox ? "UP" : "MISSING") | healthy-agent=\(healthyAgent ? "INSTALLED" : "NOT INSTALLED")")
    if hasMailbox && !healthyAgent {
        fputs("[WARN] Neither org.erhai.boot-healthy.plist nor org.elden.boot-healthy.plist found in /Library/LaunchAgents — install one so successful boots clear macos_nvram counters!\n", stderr)
    }
    if geteuid() == 0 {
        try withMountedEsp(dev, writable: false) { mnt in
            let darwin = mnt.appendingPathComponent("EFI/DARWIN")
            let boot = darwin.appendingPathComponent("BOOT.BIN")
            let prev = darwin.appendingPathComponent("BOOT.PREV.BIN")
            let legacyPrev = darwin.appendingPathComponent("BOOT.BIN.prev")
            let id = darwin.appendingPathComponent("IDENTITY.BIN")
            if fm.fileExists(atPath: boot.path) {
                let sz = ((try? fm.attributesOfItem(atPath: boot.path)[.size]) as? NSNumber)?.uint64Value ?? 0
                let h = (try? sha256Hex(file: boot, noCache: true)) ?? "?"
                print("BOOT.BIN     : \(sz) B | sha256=\(h)")
            }
            if fm.fileExists(atPath: prev.path) {
                let h = (try? sha256Hex(file: prev, noCache: true)) ?? "?"
                print("BOOT.PREV.BIN: sha256=\(h) (UEFI auto-rollback active)")
            } else {
                print("BOOT.PREV.BIN: (none)")
            }
            if fm.fileExists(atPath: legacyPrev.path) {
                let h = (try? sha256Hex(file: legacyPrev, noCache: true)) ?? "?"
                print("BOOT.BIN.prev: sha256=\(h) (legacy backup; apply will migrate to BOOT.PREV.BIN)")
            }
            if fm.fileExists(atPath: id.path) {
                let sz = ((try? fm.attributesOfItem(atPath: id.path)[.size]) as? NSNumber)?.uint64Value ?? 0
                let h = (try? sha256Hex(file: id, noCache: true)) ?? "?"
                print("IDENTITY.BIN : \(sz) B | sha256=\(h)")
            }
        }
    } else {
        print("(Run with sudo to inspect mounted EFI/DARWIN/BOOT.BIN, BOOT.PREV.BIN & IDENTITY.BIN hashes)")
    }
}

func cmdVerify(_ bootPath: String, expectedSha: String?) throws {
    let srcUrl = URL(fileURLWithPath: bootPath)
    let sha = try validateBootBin(srcUrl, expectedSha: expectedSha)
    print("PASS: \(srcUrl.lastPathComponent) passed all elden-ota hardware & boot-args gates (sha256=\(sha))")
}

struct ApplyOptions {
    let expectedSha: String?
    let doReboot: Bool
    let allowNoBackup: Bool
    let forceBattery: Bool
    let keepScreenLock: Bool
}

func cmdApply(_ bootPath: String, opts: ApplyOptions) throws {
    guard geteuid() == 0 else { throw OtaError.rootRequired }
    try checkBatterySafe(forceBattery: opts.forceBattery)
    let srcUrl = URL(fileURLWithPath: bootPath).resolvingSymlinksInPath()
    let newSha = try validateBootBin(srcUrl, expectedSha: opts.expectedSha)
    let newSize = ((try? FileManager.default.attributesOfItem(atPath: srcUrl.path)[.size]) as? NSNumber)?.uint64Value ?? 0
    let dev = try findEldenEspDevice()
    print("[1/4] Validated \(srcUrl.lastPathComponent) (sha256=\(newSha.prefix(12))...)")

    try withMountedEsp(dev, writable: true) { mnt in
        let darwin = mnt.appendingPathComponent("EFI/DARWIN")
        let boot = darwin.appendingPathComponent("BOOT.BIN")
        let prev = darwin.appendingPathComponent("BOOT.PREV.BIN")
        let legacyPrev = darwin.appendingPathComponent("BOOT.BIN.prev")
        let prevTmp = darwin.appendingPathComponent("BOOT.PREV.TMP")
        let tmp = darwin.appendingPathComponent("BOOT.BIN.tmp")
        let id = darwin.appendingPathComponent("IDENTITY.BIN")

        let fm = FileManager.default
        let idShaBefore = fm.fileExists(atPath: id.path) ? try sha256Hex(file: id, noCache: true) : nil
        if fm.fileExists(atPath: tmp.path) { try fm.removeItem(at: tmp) }
        if fm.fileExists(atPath: prevTmp.path) { try fm.removeItem(at: prevTmp) }

        if fm.fileExists(atPath: boot.path) {
            let oldSha = try sha256Hex(file: boot, noCache: true)
            let oldSize = ((try? fm.attributesOfItem(atPath: boot.path)[.size]) as? NSNumber)?.uint64Value ?? 0
            if oldSha == newSha {
                print("[2/4] ESP BOOT.BIN already matches \(newSha.prefix(12)) (rewriting cleanly anyway)")
            } else {
                let free = ((try? fm.attributesOfFileSystem(forPath: mnt.path)[.systemFreeSize]) as? NSNumber)?.uint64Value ?? 0
                let prevSize = fm.fileExists(atPath: prev.path)
                    ? (((try? fm.attributesOfItem(atPath: prev.path)[.size]) as? NSNumber)?.uint64Value ?? 0)
                    : 0
                let legacySize = fm.fileExists(atPath: legacyPrev.path)
                    ? (((try? fm.attributesOfItem(atPath: legacyPrev.path)[.size]) as? NSNumber)?.uint64Value ?? 0)
                    : 0
                // Need room for backup + staged BOOT.BIN.tmp + 32 MiB FAT headroom
                let margin: UInt64 = 32 * 1024 * 1024
                let needBackup = oldSize + newSize + margin

                if free >= needBackup {
                    try renewEspRwLease(seconds: 120)
                    try fm.copyItem(at: boot, to: prevTmp)
                    try fullSyncFile(prevTmp)
                    try atomicReplaceFile(from: prevTmp, to: prev)
                    if fm.fileExists(atPath: legacyPrev.path) { try? fm.removeItem(at: legacyPrev) }
                    print("[2/4] Backed up previous BOOT.BIN (\(oldSha.prefix(12))) -> BOOT.PREV.BIN (atomic; UEFI auto-rollback armed)")
                } else if (prevSize + legacySize) > 0 && (free + prevSize + legacySize) >= needBackup {
                    try renewEspRwLease(seconds: 120)
                    if fm.fileExists(atPath: legacyPrev.path) { try fm.removeItem(at: legacyPrev) }
                    if fm.fileExists(atPath: prev.path) { try fm.removeItem(at: prev) }
                    try fm.copyItem(at: boot, to: prev)
                    try fullSyncFile(prev)
                    fullSyncDirectory(darwin)
                    print("[2/4] Backed up previous BOOT.BIN (\(oldSha.prefix(12))) -> BOOT.PREV.BIN (reclaimed old backup)")
                } else {
                    let msg = "Insufficient ESP free space to update BOOT.PREV.BIN (free=\(free >> 20) MiB, reclaimable=\((prevSize + legacySize) >> 20) MiB, need=\(needBackup >> 20) MiB)"
                    if opts.allowNoBackup {
                        fputs("[WARN] \(msg) — skipping backup due to --allow-no-backup (existing BOOT.PREV.BIN may be stale)\n", stderr)
                    } else {
                        throw OtaError.safetyCheckFailed("\(msg); free space on ESP or pass --allow-no-backup")
                    }
                }
            }
        }

        // Renew RW lease before writing staged BOOT.BIN.tmp
        try renewEspRwLease(seconds: 120)
        try fm.copyItem(at: srcUrl, to: tmp)
        try fullSyncFile(tmp)

        let readbackSha = try sha256Hex(file: tmp, noCache: true)
        guard readbackSha == newSha else {
            try? fm.removeItem(at: tmp)
            throw OtaError.verificationFailed("Uncached ESP readback SHA-256 mismatch! got=\(readbackSha) expected=\(newSha)")
        }

        // Renew RW lease immediately prior to atomic POSIX rename(tmp, BOOT.BIN)
        try renewEspRwLease(seconds: 120)
        try atomicReplaceFile(from: tmp, to: boot)

        if let before = idShaBefore {
            let after = try sha256Hex(file: id, noCache: true)
            guard before == after else {
                throw OtaError.verificationFailed("IDENTITY.BIN changed unexpectedly!")
            }
            print("[3/4] Verified BOOT.BIN=\(readbackSha.prefix(12)) (F_FULLFSYNC + F_NOCACHE) & IDENTITY.BIN=\(after.prefix(12)) preserved")
        } else {
            print("[3/4] Verified BOOT.BIN=\(readbackSha.prefix(12)) (F_FULLFSYNC + F_NOCACHE)")
        }
    }

    let cleared = (try? clearBootGuardAttempts(strict: false)) ?? false
    finalizeLoginLockAndSync(keepScreenLock: opts.keepScreenLock)
    let lockNote = opts.keepScreenLock ? "autoLoginUserScreenLocked preserved" : "autoLoginUserScreenLocked cleared"
    let guardNote = cleared ? "boot-guard attempts cleared" : "boot-guard clear skipped"
    print("[4/4] PASS: fsck_msdos -n OK, RW lease revoked (RO), \(guardNote), APFS synced (\(lockNote))!")
    if opts.doReboot {
        print("Rebooting into updated BOOT.BIN now...")
        fflush(stdout)
        _ = runCmd("/sbin/reboot", [])
    }
}

func cmdRollback(doReboot: Bool, forceBattery: Bool, keepScreenLock: Bool) throws {
    guard geteuid() == 0 else { throw OtaError.rootRequired }
    try checkBatterySafe(forceBattery: forceBattery)
    let dev = try findEldenEspDevice()
    try withMountedEsp(dev, writable: true) { mnt in
        let darwin = mnt.appendingPathComponent("EFI/DARWIN")
        let boot = darwin.appendingPathComponent("BOOT.BIN")
        let prevPrimary = darwin.appendingPathComponent("BOOT.PREV.BIN")
        let prevLegacy = darwin.appendingPathComponent("BOOT.BIN.prev")
        let tmp = darwin.appendingPathComponent("BOOT.BIN.tmp")
        let fm = FileManager.default
        let prev: URL
        if fm.fileExists(atPath: prevPrimary.path) {
            prev = prevPrimary
        } else if fm.fileExists(atPath: prevLegacy.path) {
            fputs("[WARN] Using legacy EFI/DARWIN/BOOT.BIN.prev backup (UEFI auto-rollback uses BOOT.PREV.BIN)\n", stderr)
            prev = prevLegacy
        } else {
            throw OtaError.verificationFailed("No EFI/DARWIN/BOOT.PREV.BIN (or legacy BOOT.BIN.prev) backup found on ESP")
        }
        let prevSha = try validateBootBin(prev, expectedSha: nil)
        if fm.fileExists(atPath: tmp.path) { try fm.removeItem(at: tmp) }

        try renewEspRwLease(seconds: 120)
        try fm.copyItem(at: prev, to: tmp)
        try fullSyncFile(tmp)

        let rb = try sha256Hex(file: tmp, noCache: true)
        guard rb == prevSha else {
            try? fm.removeItem(at: tmp)
            throw OtaError.verificationFailed("Uncached rollback readback mismatch (got=\(rb) expected=\(prevSha))")
        }

        try renewEspRwLease(seconds: 120)
        try atomicReplaceFile(from: tmp, to: boot)
        print("Restored \(prev.lastPathComponent) -> BOOT.BIN atomically (sha256=\(prevSha.prefix(12)), F_FULLFSYNC + F_NOCACHE)")
    }
    let cleared = (try? clearBootGuardAttempts(strict: false)) ?? false
    finalizeLoginLockAndSync(keepScreenLock: keepScreenLock)
    let lockNote = keepScreenLock ? "autoLoginUserScreenLocked preserved" : "autoLoginUserScreenLocked cleared"
    let guardNote = cleared ? "boot-guard attempts cleared" : "boot-guard clear skipped"
    print("PASS: Rollback verified with fsck_msdos -n, lease locked RO, \(guardNote) (\(lockNote)).")
    if doReboot { _ = runCmd("/sbin/reboot", []) }
}

func printUsage() {
    fputs("""
    Usage:
      elden-ota status
      elden-ota verify <BOOT.BIN> [--expected-sha256 <hex>]
      elden-ota clear-attempts
      sudo elden-ota apply <BOOT.BIN> [--expected-sha256 <hex>] [--reboot] [--allow-no-backup] [--force-battery] [--keep-screen-lock]
      sudo elden-ota rollback [--reboot] [--force-battery] [--keep-screen-lock]

    Notes:
      - Backs up previous image to EFI/DARWIN/BOOT.PREV.BIN (UEFI DarwinLoader auto-falls back after 2 failed boots).
      - Requires AC Power or battery >= 50% (fails closed if pmset fails; override with --force-battery).
      - Clears com.apple.loginwindow autoLoginUserScreenLocked by default for headless reboot safety;
        pass --keep-screen-lock to preserve it.

    """, stderr)
}

func main() {
    let args = Array(CommandLine.arguments.dropFirst())
    guard let cmd = args.first else {
        printUsage()
        exit(2)
    }
    let rest = Array(args.dropFirst())
    func flag(_ name: String) -> String? {
        guard let i = rest.firstIndex(of: name), i + 1 < rest.count else { return nil }
        return rest[i + 1]
    }
    do {
        switch cmd {
        case "-h", "--help", "help":
            printUsage()
        case "status":
            try cmdStatus()
        case "verify":
            guard let path = rest.first, !path.hasPrefix("-") else {
                throw OtaError.usage("verify requires <BOOT.BIN>")
            }
            try cmdVerify(path, expectedSha: flag("--expected-sha256"))
        case "clear-attempts":
            try cmdClearAttempts()
        case "apply":
            guard let path = rest.first, !path.hasPrefix("-") else {
                throw OtaError.usage("apply requires <BOOT.BIN>")
            }
            let opts = ApplyOptions(
                expectedSha: flag("--expected-sha256"),
                doReboot: rest.contains("--reboot"),
                allowNoBackup: rest.contains("--allow-no-backup"),
                forceBattery: rest.contains("--force-battery"),
                keepScreenLock: rest.contains("--keep-screen-lock")
            )
            try cmdApply(path, opts: opts)
        case "rollback":
            try cmdRollback(
                doReboot: rest.contains("--reboot"),
                forceBattery: rest.contains("--force-battery"),
                keepScreenLock: rest.contains("--keep-screen-lock")
            )
        default:
            throw OtaError.usage("unknown command '\(cmd)'")
        }
    } catch {
        fputs("ERROR: \(error)\n", stderr)
        exit(1)
    }
}

main()
