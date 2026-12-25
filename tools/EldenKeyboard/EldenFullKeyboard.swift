// SPDX-License-Identifier: BSD-2-Clause-Patent
// EldenKeyboard.app v3.4 — Pure Native macOS Liquid Glass Multi-Touch 6-Row Keyboard
// for Lenovo Legion Y700 Gen 4 (TB322FC / elden) bare-metal macOS 27.3.
//
// Design rules:
//   - STRICT ZERO EMOJI: every icon is a monochrome vector macOS SF Symbol tinted dynamically.
//   - Primary transport: Kernel Virtual Hardware HID (EldenVirtualKbdHID / EldenKbdCtrlHID, zero TCC, Secure Input ready).
//   - Fallback transport: Isolated CGEventSource(stateID: .privateState): zero stuck modifiers, clean SCIM Pinyin.
//   - True Multi-Touch (NSTouch .direct) + Hold-to-Chord + Fire-on-Release (slide-off cancels).
//   - Full 6-row macOS layout with native Brightness / Mission Control / Spotlight / Media / Volume row.

private let kEldenKeyboardVersion = "3.4"

import AppKit
import ApplicationServices
import AVFoundation
import Carbon
import CoreGraphics
import Foundation
import IOKit
import IOKit.hid

// MARK: - Key Specification

private enum MediaKeyType: Int32 {
    case soundUp        = 0
    case soundDown      = 1
    case brightnessUp   = 2
    case brightnessDown = 3
    case mute           = 7
    case play           = 16
    case next           = 17
    case previous       = 18
}

private enum KeyAction {
    case vk(CGKeyCode)
    case combo(CGKeyCode, CGEventFlags)
    case media(MediaKeyType)
    case modifier(ModKind)
    case capsLock
    case globe
}

private enum ModKind: CaseIterable {
    case shift, ctrl, opt, cmd

    var flag: CGEventFlags {
        switch self {
        case .shift: return .maskShift
        case .ctrl:  return .maskControl
        case .opt:   return .maskAlternate
        case .cmd:   return .maskCommand
        }
    }
}

private enum KeyStyle {
    case normal
    case function
    case accent
    case space
}

private struct KeyDef {
    let id: String
    let label: String
    let shiftLabel: String?
    let secondaryTop: String?
    let subLabel: String?
    let fnVk: CGKeyCode?
    let sfSymbol: String?
    let activeSfSymbol: String?
    let weight: CGFloat
    let action: KeyAction
    let style: KeyStyle
    let repeatable: Bool

    init(
        _ id: String,
        _ label: String = "",
        shift: String? = nil,
        top: String? = nil,
        sub: String? = nil,
        fnVk: CGKeyCode? = nil,
        symbol: String? = nil,
        activeSymbol: String? = nil,
        w: CGFloat = 1.0,
        action: KeyAction,
        style: KeyStyle = .normal,
        repeat rep: Bool = false
    ) {
        self.id = id
        self.label = label
        self.shiftLabel = shift
        self.secondaryTop = top
        self.subLabel = sub
        self.fnVk = fnVk
        self.sfSymbol = symbol
        self.activeSfSymbol = activeSymbol
        self.weight = w
        self.action = action
        self.style = style
        self.repeatable = rep
    }
}

private enum StickyState {
    case off
    case oneShot
    case locked
}

// MARK: - Synthesized 8 ms Mechanical Click Sound

private final class KeyClickPlayer {
    var enabled: Bool = true
    private let queue = DispatchQueue(label: "org.elden.keyboard.sound", qos: .userInteractive)
    private var engine: AVAudioEngine?
    private var player: AVAudioPlayerNode?
    private var clickBuf: AVAudioPCMBuffer?

    init() {
        queue.async { [weak self] in self?.setup() }
    }

    private func setup() {
        let eng = AVAudioEngine()
        let node = AVAudioPlayerNode()
        let sr: Double = 44100
        guard let fmt = AVAudioFormat(standardFormatWithSampleRate: sr, channels: 1) else { return }
        let frames = AVAudioFrameCount(sr * 0.008)
        guard let buf = AVAudioPCMBuffer(pcmFormat: fmt, frameCapacity: frames) else { return }
        buf.frameLength = frames
        if let ch = buf.floatChannelData?[0] {
            for i in 0..<Int(frames) {
                let t = Double(i) / sr
                let env = exp(-t * 520.0)
                let wave = sin(2.0 * .pi * 1650.0 * t) * 0.65 + sin(2.0 * .pi * 3400.0 * t) * 0.35
                ch[i] = Float(wave * env * 0.20)
            }
        }
        eng.attach(node)
        eng.connect(node, to: eng.mainMixerNode, format: fmt)
        eng.prepare()
        try? eng.start()
        self.engine = eng
        self.player = node
        self.clickBuf = buf
    }

    func playClick() {
        guard enabled else { return }
        queue.async { [weak self] in
            guard let self, let eng = self.engine, let node = self.player, let buf = self.clickBuf else { return }
            if !eng.isRunning { try? eng.start() }
            if !node.isPlaying { node.play() }
            node.scheduleBuffer(buf, at: nil, options: .interrupts, completionHandler: nil)
        }
    }
}

// MARK: - Carbon Input Source Helper

private final class InputSourceHelper {
    static func currentShortBadge() -> String {
        guard let src = TISCopyCurrentKeyboardInputSource()?.takeRetainedValue(),
              let raw = TISGetInputSourceProperty(src, kTISPropertyInputSourceID) else {
            return ""
        }
        let sid = Unmanaged<CFString>.fromOpaque(raw).takeUnretainedValue() as String
        let lower = sid.lowercased()
        if lower.contains("pinyin") || lower.contains("chinese") || lower.contains("zh") ||
           lower.contains("scim") || lower.contains("rime") || lower.contains("squirrel") || lower.contains("wubi") {
            return "中"
        }
        return "EN"
    }

    static func cycleInputSource() {
        let filter = [kTISPropertyInputSourceCategory as String: kTISCategoryKeyboardInputSource as Any,
                      kTISPropertyInputSourceIsSelectCapable as String: true] as CFDictionary
        guard let listRef = TISCreateInputSourceList(filter, false)?.takeRetainedValue() else { return }
        let list = listRef as NSArray
        let sources: [TISInputSource] = list.compactMap { item in
            let s = item as! TISInputSource
            guard let tRaw = TISGetInputSourceProperty(s, kTISPropertyInputSourceType) else { return nil }
            let t = Unmanaged<CFString>.fromOpaque(tRaw).takeUnretainedValue() as String
            if t == (kTISTypeKeyboardLayout as String) || t == (kTISTypeKeyboardInputMode as String) {
                return s
            }
            return nil
        }
        guard sources.count > 1,
              let cur = TISCopyCurrentKeyboardInputSource()?.takeRetainedValue(),
              let curIdRaw = TISGetInputSourceProperty(cur, kTISPropertyInputSourceID) else { return }
        let curId = Unmanaged<CFString>.fromOpaque(curIdRaw).takeUnretainedValue() as String
        var curIdx = 0
        for (i, s) in sources.enumerated() {
            if let r = TISGetInputSourceProperty(s, kTISPropertyInputSourceID) {
                let sid = Unmanaged<CFString>.fromOpaque(r).takeUnretainedValue() as String
                if sid == curId { curIdx = i; break }
            }
        }
        let next = sources[(curIdx + 1) % sources.count]
        TISSelectInputSource(next)
    }
}

// MARK: - Zero-TCC Kernel Virtual HID Bridge (EldenKbdCtrlHID 0x1af4:0x4b43)

private final class KernelHidBridge: @unchecked Sendable {
    static let shared = KernelHidBridge()

    private let lock = NSLock()
    private var mgr: IOHIDManager?
    private var dev: IOHIDDevice?

    private static let vendorId: Int = 0x1af4
    private static let ctrlProductId: Int = 0x4b43
    private static let reportId: UInt8 = 0x07
    private static let reportLen: Int = 12
    private static let version: UInt8 = 1
    private static let checksumSeed: UInt8 = 0x5A

    private static let opSetKeyState: UInt8 = 1
    private static let opConsumerTap: UInt8 = 2
    private static let opClearAll: UInt8 = 3
    private static let opKeyTap: UInt8 = 4

    var isConnected: Bool {
        lock.lock()
        defer { lock.unlock() }
        if dev != nil { return true }
        return connectLocked()
    }

    private func closeLocked() {
        if let d = dev {
            IOHIDDeviceClose(d, IOOptionBits(kIOHIDOptionsTypeNone))
            dev = nil
        }
        if let m = mgr {
            IOHIDManagerClose(m, IOOptionBits(kIOHIDOptionsTypeNone))
            mgr = nil
        }
    }

    private func connectLocked() -> Bool {
        closeLocked()
        let manager = IOHIDManagerCreate(kCFAllocatorDefault, IOOptionBits(kIOHIDOptionsTypeNone))
        let matching: [String: Any] = [
            kIOHIDVendorIDKey as String: Self.vendorId,
            kIOHIDProductIDKey as String: Self.ctrlProductId,
            kIOHIDPrimaryUsagePageKey as String: 0xff00,
            kIOHIDPrimaryUsageKey as String: 0x01,
        ]
        IOHIDManagerSetDeviceMatching(manager, matching as CFDictionary)
        let rc = IOHIDManagerOpen(manager, IOOptionBits(kIOHIDOptionsTypeNone))
        guard rc == kIOReturnSuccess else {
            return false
        }
        guard let devs = IOHIDManagerCopyDevices(manager) as? Set<IOHIDDevice>,
              let found = devs.first else {
            IOHIDManagerClose(manager, IOOptionBits(kIOHIDOptionsTypeNone))
            return false
        }
        let orc = IOHIDDeviceOpen(found, IOOptionBits(kIOHIDOptionsTypeNone))
        if orc != kIOReturnSuccess && orc != kIOReturnExclusiveAccess {
            IOHIDManagerClose(manager, IOOptionBits(kIOHIDOptionsTypeNone))
            return false
        }
        mgr = manager
        dev = found
        return true
    }

    private func sendPacketLocked(_ packet: [UInt8]) -> Bool {
        if dev == nil && !connectLocked() { return false }
        guard let d = dev else { return false }
        var buf = packet
        var rc = IOHIDDeviceSetReport(d, kIOHIDReportTypeFeature, CFIndex(Self.reportId), &buf, buf.count)
        if rc != kIOReturnSuccess {
            rc = buf.withUnsafeMutableBufferPointer { ptr in
                IOHIDDeviceSetReport(d, kIOHIDReportTypeFeature, CFIndex(Self.reportId), ptr.baseAddress! + 1, ptr.count - 1)
            }
        }
        if rc == kIOReturnSuccess { return true }
        // One reconnect retry if driver reloaded
        if connectLocked(), let d2 = dev {
            rc = IOHIDDeviceSetReport(d2, kIOHIDReportTypeFeature, CFIndex(Self.reportId), &buf, buf.count)
            if rc != kIOReturnSuccess {
                rc = buf.withUnsafeMutableBufferPointer { ptr in
                    IOHIDDeviceSetReport(d2, kIOHIDReportTypeFeature, CFIndex(Self.reportId), ptr.baseAddress! + 1, ptr.count - 1)
                }
            }
            return rc == kIOReturnSuccess
        }
        return false
    }

    private static func finalize(_ pkt: inout [UInt8]) {
        var cs: UInt8 = checksumSeed
        for i in 0..<(reportLen - 1) { cs ^= pkt[i] }
        pkt[reportLen - 1] = cs
    }

    func sendKeyTap(mods: UInt8, usage: UInt8) -> Bool {
        guard usage >= 0x04 && usage <= 0xDF else { return false }
        var pkt = [UInt8](repeating: 0, count: Self.reportLen)
        pkt[0] = Self.reportId
        pkt[1] = (Self.version << 4) | Self.opKeyTap
        pkt[2] = mods
        pkt[3] = usage
        Self.finalize(&pkt)
        lock.lock()
        defer { lock.unlock() }
        return sendPacketLocked(pkt)
    }

    func sendConsumerTap(usage: UInt16) -> Bool {
        guard usage > 0 && usage <= 0x03FF else { return false }
        var pkt = [UInt8](repeating: 0, count: Self.reportLen)
        pkt[0] = Self.reportId
        pkt[1] = (Self.version << 4) | Self.opConsumerTap
        pkt[9] = UInt8(usage & 0xff)
        pkt[10] = UInt8((usage >> 8) & 0xff)
        Self.finalize(&pkt)
        lock.lock()
        defer { lock.unlock() }
        return sendPacketLocked(pkt)
    }

    func sendClearAll() -> Bool {
        var pkt = [UInt8](repeating: 0, count: Self.reportLen)
        pkt[0] = Self.reportId
        pkt[1] = (Self.version << 4) | Self.opClearAll
        Self.finalize(&pkt)
        lock.lock()
        defer { lock.unlock() }
        return sendPacketLocked(pkt)
    }

    static func hidModifiers(from flags: CGEventFlags) -> UInt8 {
        var m: UInt8 = 0
        if flags.contains(.maskControl)   { m |= 0x01 }
        if flags.contains(.maskShift)     { m |= 0x02 }
        if flags.contains(.maskAlternate) { m |= 0x04 }
        if flags.contains(.maskCommand)   { m |= 0x08 }
        return m
    }

    static func hidUsage(from vk: CGKeyCode) -> UInt8? {
        vkToHidTable[Int(vk)]
    }

    static func consumerUsage(from key: MediaKeyType) -> UInt16 {
        switch key {
        case .soundUp:        return 0x00E9
        case .soundDown:      return 0x00EA
        case .mute:           return 0x00E2
        case .brightnessUp:   return 0x006F
        case .brightnessDown: return 0x0070
        case .play:           return 0x00CD
        case .next:           return 0x00B5
        case .previous:       return 0x00B6
        }
    }

    private static let vkToHidTable: [Int: UInt8] = [
        kVK_ANSI_A: 0x04, kVK_ANSI_B: 0x05, kVK_ANSI_C: 0x06, kVK_ANSI_D: 0x07,
        kVK_ANSI_E: 0x08, kVK_ANSI_F: 0x09, kVK_ANSI_G: 0x0A, kVK_ANSI_H: 0x0B,
        kVK_ANSI_I: 0x0C, kVK_ANSI_J: 0x0D, kVK_ANSI_K: 0x0E, kVK_ANSI_L: 0x0F,
        kVK_ANSI_M: 0x10, kVK_ANSI_N: 0x11, kVK_ANSI_O: 0x12, kVK_ANSI_P: 0x13,
        kVK_ANSI_Q: 0x14, kVK_ANSI_R: 0x15, kVK_ANSI_S: 0x16, kVK_ANSI_T: 0x17,
        kVK_ANSI_U: 0x18, kVK_ANSI_V: 0x19, kVK_ANSI_W: 0x1A, kVK_ANSI_X: 0x1B,
        kVK_ANSI_Y: 0x1C, kVK_ANSI_Z: 0x1D,
        kVK_ANSI_1: 0x1E, kVK_ANSI_2: 0x1F, kVK_ANSI_3: 0x20, kVK_ANSI_4: 0x21,
        kVK_ANSI_5: 0x22, kVK_ANSI_6: 0x23, kVK_ANSI_7: 0x24, kVK_ANSI_8: 0x25,
        kVK_ANSI_9: 0x26, kVK_ANSI_0: 0x27,
        kVK_Return: 0x28, kVK_Escape: 0x29, kVK_Delete: 0x2A, kVK_Tab: 0x2B, kVK_Space: 0x2C,
        kVK_ANSI_Minus: 0x2D, kVK_ANSI_Equal: 0x2E,
        kVK_ANSI_LeftBracket: 0x2F, kVK_ANSI_RightBracket: 0x30, kVK_ANSI_Backslash: 0x31,
        kVK_ANSI_Semicolon: 0x33, kVK_ANSI_Quote: 0x34, kVK_ANSI_Grave: 0x35,
        kVK_ANSI_Comma: 0x36, kVK_ANSI_Period: 0x37, kVK_ANSI_Slash: 0x38,
        kVK_CapsLock: 0x39,
        kVK_F1: 0x3A, kVK_F2: 0x3B, kVK_F3: 0x3C, kVK_F4: 0x3D,
        kVK_F5: 0x3E, kVK_F6: 0x3F, kVK_F7: 0x40, kVK_F8: 0x41,
        kVK_F9: 0x42, kVK_F10: 0x43, kVK_F11: 0x44, kVK_F12: 0x45,
        kVK_ForwardDelete: 0x4C,
        kVK_RightArrow: 0x4F, kVK_LeftArrow: 0x50, kVK_DownArrow: 0x51, kVK_UpArrow: 0x52,
    ]
}

// MARK: - Key & Media Injector (Kernel Virtual HID first, CGEvent .privateState fallback)

private final class KeyInjector {
    private let queue = DispatchQueue(label: "org.elden.keyboard.post", qos: .userInteractive)

    func releaseAllStuckModifiers() {
        queue.async {
            if KernelHidBridge.shared.sendClearAll() {
                return
            }
            let src = CGEventSource(stateID: .privateState)
            let vks: [CGKeyCode] = [
                CGKeyCode(kVK_Command), CGKeyCode(kVK_RightCommand),
                CGKeyCode(kVK_Control), CGKeyCode(kVK_RightControl),
                CGKeyCode(kVK_Option),  CGKeyCode(kVK_RightOption),
                CGKeyCode(kVK_Shift),   CGKeyCode(kVK_RightShift),
            ]
            for vk in vks {
                if let e = CGEvent(keyboardEventSource: src, virtualKey: vk, keyDown: false) {
                    e.flags = []
                    e.post(tap: .cghidEventTap)
                }
            }
        }
    }

    func tapKey(_ vk: CGKeyCode, flags: CGEventFlags = []) {
        queue.async {
            if let usage = KernelHidBridge.hidUsage(from: vk) {
                let mods = KernelHidBridge.hidModifiers(from: flags)
                if KernelHidBridge.shared.sendKeyTap(mods: mods, usage: usage) {
                    return
                }
            }
            let src = CGEventSource(stateID: .privateState)
            src?.keyboardType = 40
            if let down = CGEvent(keyboardEventSource: src, virtualKey: vk, keyDown: true) {
                down.flags = flags
                down.post(tap: .cghidEventTap)
            }
            usleep(10_000)
            if let up = CGEvent(keyboardEventSource: src, virtualKey: vk, keyDown: false) {
                up.flags = flags
                up.post(tap: .cghidEventTap)
            }
        }
    }

    func tapMediaKey(_ key: MediaKeyType) {
        queue.async {
            let cu = KernelHidBridge.consumerUsage(from: key)
            if KernelHidBridge.shared.sendConsumerTap(usage: cu) {
                return
            }
            let postAux: (Int32) -> Void = { state in
                let data1 = Int((key.rawValue << 16) | (state << 8))
                if let ev = NSEvent.otherEvent(
                    with: .systemDefined,
                    location: .zero,
                    modifierFlags: NSEvent.ModifierFlags(rawValue: UInt(state << 8)),
                    timestamp: 0,
                    windowNumber: 0,
                    context: nil,
                    subtype: 8,
                    data1: data1,
                    data2: -1
                ), let cg = ev.cgEvent {
                    cg.post(tap: .cghidEventTap)
                }
            }
            postAux(0x0A)
            usleep(10_000)
            postAux(0x0B)
        }
    }
}

// MARK: - SF Symbol Vector Drawing Helper (Monochrome, Zero Emoji)

@MainActor
private func renderSymbol(
    _ name: String,
    in rect: CGRect,
    pointSize: CGFloat,
    weight: NSFont.Weight = .medium,
    color: NSColor
) {
    let cfg = NSImage.SymbolConfiguration(pointSize: pointSize, weight: weight)
    guard let base = NSImage(systemSymbolName: name, accessibilityDescription: nil)?.withSymbolConfiguration(cfg) else {
        return
    }
    let tinted = NSImage(size: base.size, flipped: false) { dst in
        base.draw(in: dst)
        color.set()
        dst.fill(using: .sourceAtop)
        return true
    }
    let sz = base.size
    let drawRect = CGRect(
        x: round(rect.midX - sz.width / 2),
        y: round(rect.midY - sz.height / 2),
        width: sz.width,
        height: sz.height
    )
    tinted.draw(in: drawRect, from: .zero, operation: .sourceOver, fraction: 1.0, respectFlipped: true, hints: nil)
}

// MARK: - Full 6-Row Native macOS ANSI Layout (100% SF Symbols, Zero Emoji)

private enum FullMacLayout {
    static let rows: [[KeyDef]] = [
        // Row 1: Authentic MacBook Function Row (SF Symbol + F1..F12 sub-label; fn toggle sends raw F1..F12)
        [
            KeyDef("esc",  "esc", w: 1.25, action: .vk(CGKeyCode(kVK_Escape)), style: .function),
            KeyDef("brdn", sub: "F1",  fnVk: CGKeyCode(kVK_F1),  symbol: "sun.min",             w: 1.0, action: .media(.brightnessDown), style: .function, repeat: true),
            KeyDef("brup", sub: "F2",  fnVk: CGKeyCode(kVK_F2),  symbol: "sun.max",             w: 1.0, action: .media(.brightnessUp),   style: .function, repeat: true),
            KeyDef("mc",   sub: "F3",  fnVk: CGKeyCode(kVK_F3),  symbol: "rectangle.3.group",   w: 1.0, action: .combo(CGKeyCode(kVK_UpArrow), .maskControl), style: .function),
            KeyDef("spot", sub: "F4",  fnVk: CGKeyCode(kVK_F4),  symbol: "magnifyingglass",     w: 1.0, action: .combo(CGKeyCode(kVK_Space), .maskCommand),   style: .function),
            KeyDef("f5",   sub: "F5",  fnVk: CGKeyCode(kVK_F5),  symbol: "mic",                 w: 1.0, action: .vk(CGKeyCode(kVK_F5)),  style: .function),
            KeyDef("f6",   sub: "F6",  fnVk: CGKeyCode(kVK_F6),  symbol: "moon",                w: 1.0, action: .vk(CGKeyCode(kVK_F6)),  style: .function),
            KeyDef("prev", sub: "F7",  fnVk: CGKeyCode(kVK_F7),  symbol: "backward.fill",       w: 1.0, action: .media(.previous),       style: .function),
            KeyDef("play", sub: "F8",  fnVk: CGKeyCode(kVK_F8),  symbol: "playpause.fill",      w: 1.0, action: .media(.play),           style: .function),
            KeyDef("next", sub: "F9",  fnVk: CGKeyCode(kVK_F9),  symbol: "forward.fill",        w: 1.0, action: .media(.next),           style: .function),
            KeyDef("mute", sub: "F10", fnVk: CGKeyCode(kVK_F10), symbol: "speaker.slash.fill",  w: 1.0, action: .media(.mute),           style: .function),
            KeyDef("vold", sub: "F11", fnVk: CGKeyCode(kVK_F11), symbol: "speaker.wave.1.fill", w: 1.0, action: .media(.soundDown),      style: .function, repeat: true),
            KeyDef("volu", sub: "F12", fnVk: CGKeyCode(kVK_F12), symbol: "speaker.wave.3.fill", w: 1.0, action: .media(.soundUp),        style: .function, repeat: true),
            KeyDef("del",  symbol: "delete.right",               w: 1.45, action: .vk(CGKeyCode(kVK_ForwardDelete)), style: .function, repeat: true),
        ],
        // Row 2: Number Row
        [
            KeyDef("grave", "`", shift: "~", top: "~", action: .vk(CGKeyCode(kVK_ANSI_Grave))),
            KeyDef("n1",    "1", shift: "!", top: "!", action: .vk(CGKeyCode(kVK_ANSI_1))),
            KeyDef("n2",    "2", shift: "@", top: "@", action: .vk(CGKeyCode(kVK_ANSI_2))),
            KeyDef("n3",    "3", shift: "#", top: "#", action: .vk(CGKeyCode(kVK_ANSI_3))),
            KeyDef("n4",    "4", shift: "$", top: "$", action: .vk(CGKeyCode(kVK_ANSI_4))),
            KeyDef("n5",    "5", shift: "%", top: "%", action: .vk(CGKeyCode(kVK_ANSI_5))),
            KeyDef("n6",    "6", shift: "^", top: "^", action: .vk(CGKeyCode(kVK_ANSI_6))),
            KeyDef("n7",    "7", shift: "&", top: "&", action: .vk(CGKeyCode(kVK_ANSI_7))),
            KeyDef("n8",    "8", shift: "*", top: "*", action: .vk(CGKeyCode(kVK_ANSI_8))),
            KeyDef("n9",    "9", shift: "(", top: "(", action: .vk(CGKeyCode(kVK_ANSI_9))),
            KeyDef("n0",    "0", shift: ")", top: ")", action: .vk(CGKeyCode(kVK_ANSI_0))),
            KeyDef("minus", "-", shift: "_", top: "_", action: .vk(CGKeyCode(kVK_ANSI_Minus))),
            KeyDef("equal", "=", shift: "+", top: "+", action: .vk(CGKeyCode(kVK_ANSI_Equal))),
            KeyDef("bs",    symbol: "delete.left", w: 1.7, action: .vk(CGKeyCode(kVK_Delete)), style: .function, repeat: true),
        ],
        // Row 3: Tab + QWERTY + Brackets
        [
            KeyDef("tab", symbol: "arrow.right.to.line", w: 1.5, action: .vk(CGKeyCode(kVK_Tab)), style: .function),
            KeyDef("q", "q", shift: "Q", action: .vk(CGKeyCode(kVK_ANSI_Q))),
            KeyDef("w", "w", shift: "W", action: .vk(CGKeyCode(kVK_ANSI_W))),
            KeyDef("e", "e", shift: "E", action: .vk(CGKeyCode(kVK_ANSI_E))),
            KeyDef("r", "r", shift: "R", action: .vk(CGKeyCode(kVK_ANSI_R))),
            KeyDef("t", "t", shift: "T", action: .vk(CGKeyCode(kVK_ANSI_T))),
            KeyDef("y", "y", shift: "Y", action: .vk(CGKeyCode(kVK_ANSI_Y))),
            KeyDef("u", "u", shift: "U", action: .vk(CGKeyCode(kVK_ANSI_U))),
            KeyDef("i", "i", shift: "I", action: .vk(CGKeyCode(kVK_ANSI_I))),
            KeyDef("o", "o", shift: "O", action: .vk(CGKeyCode(kVK_ANSI_O))),
            KeyDef("p", "p", shift: "P", action: .vk(CGKeyCode(kVK_ANSI_P))),
            KeyDef("lb", "[", shift: "{", top: "{", action: .vk(CGKeyCode(kVK_ANSI_LeftBracket))),
            KeyDef("rb", "]", shift: "}", top: "}", action: .vk(CGKeyCode(kVK_ANSI_RightBracket))),
            KeyDef("bsl", "\\", shift: "|", top: "|", w: 1.2, action: .vk(CGKeyCode(kVK_ANSI_Backslash))),
        ],
        // Row 4: Caps + ASDF + Punctuation + Return
        [
            KeyDef("caps", symbol: "capslock", activeSymbol: "capslock.fill", w: 1.75, action: .capsLock, style: .function),
            KeyDef("a", "a", shift: "A", action: .vk(CGKeyCode(kVK_ANSI_A))),
            KeyDef("s", "s", shift: "S", action: .vk(CGKeyCode(kVK_ANSI_S))),
            KeyDef("d", "d", shift: "D", action: .vk(CGKeyCode(kVK_ANSI_D))),
            KeyDef("f", "f", shift: "F", action: .vk(CGKeyCode(kVK_ANSI_F))),
            KeyDef("g", "g", shift: "G", action: .vk(CGKeyCode(kVK_ANSI_G))),
            KeyDef("h", "h", shift: "H", action: .vk(CGKeyCode(kVK_ANSI_H))),
            KeyDef("j", "j", shift: "J", action: .vk(CGKeyCode(kVK_ANSI_J))),
            KeyDef("k", "k", shift: "K", action: .vk(CGKeyCode(kVK_ANSI_K))),
            KeyDef("l", "l", shift: "L", action: .vk(CGKeyCode(kVK_ANSI_L))),
            KeyDef("semi", ";", shift: ":", top: ":", action: .vk(CGKeyCode(kVK_ANSI_Semicolon))),
            KeyDef("quot", "'", shift: "\"", top: "\"", action: .vk(CGKeyCode(kVK_ANSI_Quote))),
            KeyDef("ret", symbol: "return", w: 1.95, action: .vk(CGKeyCode(kVK_Return)), style: .accent),
        ],
        // Row 5: Shift + ZXCV + Shift
        [
            KeyDef("lshift", symbol: "shift", activeSymbol: "shift.fill", w: 2.25, action: .modifier(.shift), style: .function),
            KeyDef("z", "z", shift: "Z", action: .vk(CGKeyCode(kVK_ANSI_Z))),
            KeyDef("x", "x", shift: "X", action: .vk(CGKeyCode(kVK_ANSI_X))),
            KeyDef("c", "c", shift: "C", action: .vk(CGKeyCode(kVK_ANSI_C))),
            KeyDef("v", "v", shift: "V", action: .vk(CGKeyCode(kVK_ANSI_V))),
            KeyDef("b", "b", shift: "B", action: .vk(CGKeyCode(kVK_ANSI_B))),
            KeyDef("n", "n", shift: "N", action: .vk(CGKeyCode(kVK_ANSI_N))),
            KeyDef("m", "m", shift: "M", action: .vk(CGKeyCode(kVK_ANSI_M))),
            KeyDef("comma", ",", shift: "<", top: "<", action: .vk(CGKeyCode(kVK_ANSI_Comma))),
            KeyDef("dot",   ".", shift: ">", top: ">", action: .vk(CGKeyCode(kVK_ANSI_Period))),
            KeyDef("slash", "/", shift: "?", top: "?", action: .vk(CGKeyCode(kVK_ANSI_Slash))),
            KeyDef("rshift", symbol: "shift", activeSymbol: "shift.fill", w: 2.45, action: .modifier(.shift), style: .function),
        ],
        // Row 6: Globe + Modifiers + Space + Arrow Cluster
        [
            KeyDef("globe", symbol: "globe",   w: 1.25, action: .globe, style: .function),
            KeyDef("lctrl", symbol: "control", w: 1.05, action: .modifier(.ctrl), style: .function),
            KeyDef("lopt",  symbol: "option",  w: 1.05, action: .modifier(.opt),  style: .function),
            KeyDef("lcmd",  symbol: "command", w: 1.25, action: .modifier(.cmd),  style: .function),
            KeyDef("space", "",                w: 4.55, action: .vk(CGKeyCode(kVK_Space)), style: .space, repeat: true),
            KeyDef("rcmd",  symbol: "command", w: 1.15, action: .modifier(.cmd),  style: .function),
            KeyDef("ropt",  symbol: "option",  w: 1.00, action: .modifier(.opt),  style: .function),
            KeyDef("left",  symbol: "arrow.left",  w: 0.85, action: .vk(CGKeyCode(kVK_LeftArrow)),  style: .function, repeat: true),
            KeyDef("up",    symbol: "arrow.up",    w: 0.85, action: .vk(CGKeyCode(kVK_UpArrow)),    style: .function, repeat: true),
            KeyDef("down",  symbol: "arrow.down",  w: 0.85, action: .vk(CGKeyCode(kVK_DownArrow)),  style: .function, repeat: true),
            KeyDef("right", symbol: "arrow.right", w: 0.85, action: .vk(CGKeyCode(kVK_RightArrow)), style: .function, repeat: true),
        ],
    ]
}

// MARK: - Non-Activating Floating Panel & Vector Callout Overlay

private final class FloatingKeyboardPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
}

@MainActor
private final class CalloutBubbleView: NSView {
    var text: String = ""
    var symbolName: String? = nil

    override var isFlipped: Bool { true }

    override func draw(_ dirtyRect: NSRect) {
        let isDark = effectiveAppearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
        let path = NSBezierPath(roundedRect: bounds.insetBy(dx: 0.5, dy: 0.5), xRadius: 13, yRadius: 13)
        let bg = isDark
            ? NSColor(white: 0.22, alpha: 0.96)
            : NSColor(white: 0.99, alpha: 0.97)
        bg.setFill()
        path.fill()

        let stroke = isDark
            ? NSColor.white.withAlphaComponent(0.24)
            : NSColor.black.withAlphaComponent(0.14)
        stroke.setStroke()
        path.lineWidth = 1.0
        path.stroke()

        let fg = isDark ? NSColor.white : NSColor(white: 0.08, alpha: 1.0)
        if let sym = symbolName {
            renderSymbol(sym, in: bounds, pointSize: 22, weight: .medium, color: fg)
        } else {
            let attrs: [NSAttributedString.Key: Any] = [
                .font: NSFont.systemFont(ofSize: 24, weight: .medium),
                .foregroundColor: fg,
            ]
            let sz = (text as NSString).size(withAttributes: attrs)
            (text as NSString).draw(
                at: NSPoint(x: bounds.midX - sz.width / 2, y: bounds.midY - sz.height / 2),
                withAttributes: attrs
            )
        }
    }
}

@MainActor
private final class KeyCalloutPopup {
    private let panel: FloatingKeyboardPanel
    private let bubble = CalloutBubbleView(frame: NSRect(x: 0, y: 0, width: 54, height: 54))
    private var hideTimer: Timer?

    init() {
        let p = FloatingKeyboardPanel(
            contentRect: NSRect(x: 0, y: 0, width: 54, height: 54),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        p.isOpaque = false
        p.backgroundColor = .clear
        p.hasShadow = true
        p.ignoresMouseEvents = true
        p.canBecomeVisibleWithoutLogin = true
        p.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.assistiveTechHighWindow)) + 2)
        p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
        p.contentView = bubble
        self.panel = p
    }

    func show(text: String, symbol: String?, aboveScreenRect keyScreenRect: NSRect) {
        hideTimer?.invalidate()
        hideTimer = nil
        bubble.text = text
        bubble.symbolName = symbol
        let w: CGFloat = symbol != nil ? 54 : max(52, min(96, CGFloat(text.count) * 16 + 26))
        let h: CGFloat = 54
        panel.setFrame(NSRect(x: keyScreenRect.midX - w / 2, y: keyScreenRect.maxY + 6, width: w, height: h), display: true)
        bubble.frame = NSRect(x: 0, y: 0, width: w, height: h)
        bubble.needsDisplay = true
        panel.orderFrontRegardless()
    }

    func hideSoon(_ delay: TimeInterval = 0.08) {
        hideTimer?.invalidate()
        hideTimer = Timer.scheduledTimer(withTimeInterval: delay, repeats: false) { [weak self] _ in
            Task { @MainActor [weak self] in self?.panel.orderOut(nil) }
        }
    }

    func hideNow() {
        hideTimer?.invalidate()
        hideTimer = nil
        panel.orderOut(nil)
    }
}

// MARK: - Direct Multi-Touch Gesture Recognizer

@MainActor
private final class DirectMultiTouchGR: NSGestureRecognizer {
    var onTouchesBegan: ((Set<NSTouch>, NSView) -> Void)?
    var onTouchesMoved: ((Set<NSTouch>, NSView) -> Void)?
    var onTouchesEnded: ((Set<NSTouch>, NSView, Bool) -> Void)?

    override init(target: Any?, action: Selector?) {
        super.init(target: target, action: action)
        allowedTouchTypes = [.direct]
        delaysPrimaryMouseButtonEvents = false
    }

    required init?(coder: NSCoder) { fatalError("unused") }

    override func touchesBegan(with event: NSEvent) {
        guard let v = view else { return }
        let ts = event.touches(matching: .began, in: v)
        if !ts.isEmpty {
            onTouchesBegan?(ts, v)
            if state == .possible { state = .began }
        }
    }

    override func touchesMoved(with event: NSEvent) {
        guard let v = view else { return }
        let ts = event.touches(matching: .moved, in: v)
        if !ts.isEmpty {
            onTouchesMoved?(ts, v)
            if state == .began || state == .changed { state = .changed }
        }
    }

    override func touchesEnded(with event: NSEvent) {
        guard let v = view else { return }
        let ts = event.touches(matching: .ended, in: v)
        if !ts.isEmpty { onTouchesEnded?(ts, v, false) }
        if event.touches(matching: .touching, in: v).isEmpty { state = .ended }
    }

    override func touchesCancelled(with event: NSEvent) {
        guard let v = view else { return }
        let ts = event.touches(matching: .cancelled, in: v)
        if !ts.isEmpty { onTouchesEnded?(ts, v, true) }
        if event.touches(matching: .touching, in: v).isEmpty { state = .cancelled }
    }
}

// MARK: - Multi-Touch Interactive Keyboard Canvas

@MainActor
private final class ActiveTouchSlot {
    let token: Int
    var key: KeyDef?
    var rect: CGRect = .zero
    var chordUsed: Bool = false
    var didAutoRepeat: Bool = false
    var repeatStartTimer: Timer?
    var repeatTickTimer: Timer?

    init(token: Int, key: KeyDef?, rect: CGRect) {
        self.token = token
        self.key = key
        self.rect = rect
    }

    func stopRepeat() {
        repeatStartTimer?.invalidate(); repeatStartTimer = nil
        repeatTickTimer?.invalidate(); repeatTickTimer = nil
    }
}

@MainActor
private final class FullKeyboardCanvasView: NSView {
    private let injector = KeyInjector()
    private let sound = KeyClickPlayer()
    private let callout = KeyCalloutPopup()

    private var stickyMods: [ModKind: StickyState] = [
        .shift: .off, .ctrl: .off, .opt: .off, .cmd: .off
    ]
    private var lastModTapTime: [ModKind: TimeInterval] = [:]
    private var capsOn: Bool = false
    var fnMode: Bool = false {
        didSet { needsDisplay = true }
    }

    private var activeSlots: [Int: ActiveTouchSlot] = [:]
    private var releaseFlashKeyIds: Set<String> = []
    private var keyRects: [(KeyDef, CGRect)] = []
    private var globeBadge: String = InputSourceHelper.currentShortBadge()
    private var lastDirectTouchTime: TimeInterval = 0

    var soundEnabled: Bool {
        get { sound.enabled }
        set { sound.enabled = newValue }
    }

    override var isFlipped: Bool { true }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.backgroundColor = NSColor.clear.cgColor
        allowedTouchTypes = [.direct]

        let gr = DirectMultiTouchGR()
        gr.onTouchesBegan = { [weak self] ts, v in
            guard let self else { return }
            self.lastDirectTouchTime = CACurrentMediaTime()
            for t in ts {
                let tok = ObjectIdentifier(t.identity as AnyObject).hashValue
                self.pointerDown(token: tok, point: t.location(in: v))
            }
        }
        gr.onTouchesMoved = { [weak self] ts, v in
            guard let self else { return }
            self.lastDirectTouchTime = CACurrentMediaTime()
            for t in ts {
                let tok = ObjectIdentifier(t.identity as AnyObject).hashValue
                self.pointerMoved(token: tok, point: t.location(in: v))
            }
        }
        gr.onTouchesEnded = { [weak self] ts, v, cancelled in
            guard let self else { return }
            self.lastDirectTouchTime = CACurrentMediaTime()
            for t in ts {
                let tok = ObjectIdentifier(t.identity as AnyObject).hashValue
                self.pointerUp(token: tok, point: t.location(in: v), cancelled: cancelled)
            }
        }
        addGestureRecognizer(gr)

        DistributedNotificationCenter.default().addObserver(
            self,
            selector: #selector(inputSourceChanged),
            name: Notification.Name(kTISNotifySelectedKeyboardInputSourceChanged as String),
            object: nil
        )
        injector.releaseAllStuckModifiers()
    }

    required init?(coder: NSCoder) { fatalError("unused") }

    @objc private func inputSourceChanged() {
        globeBadge = InputSourceHelper.currentShortBadge()
        needsDisplay = true
    }

    override func layout() {
        super.layout()
        recomputeRects()
    }

    private func recomputeRects() {
        keyRects.removeAll(keepingCapacity: true)
        let rows = FullMacLayout.rows
        let padX: CGFloat = 10
        let padY: CGFloat = 8
        let gapX: CGFloat = 5
        let gapY: CGFloat = 5
        let availW = max(100, bounds.width - padX * 2)
        let availH = max(80, bounds.height - padY * 2)

        let rowWeights: [CGFloat] = [0.76, 1.0, 1.0, 1.0, 1.0, 1.05]
        let totalRowW = rowWeights.reduce(0, +)
        let usableH = availH - gapY * CGFloat(rows.count - 1)

        var y = padY
        for (rIdx, row) in rows.enumerated() {
            let rh = floor(usableH * (rowWeights[rIdx] / totalRowW))
            let totalKeyW = row.reduce(0) { $0 + $1.weight }
            let usableW = availW - gapX * CGFloat(row.count - 1)
            var x = padX
            for (kIdx, key) in row.enumerated() {
                let kw = (kIdx == row.count - 1)
                    ? max(12, padX + availW - x)
                    : floor(usableW * (key.weight / totalKeyW))
                keyRects.append((key, CGRect(x: x, y: y, width: kw, height: rh)))
                x += kw + gapX
            }
            y += rh + gapY
        }
    }

    private func heldModifiers() -> Set<ModKind> {
        var out: Set<ModKind> = []
        for slot in activeSlots.values {
            if let k = slot.key, case .modifier(let m) = k.action { out.insert(m) }
        }
        return out
    }

    private func effectiveFlags() -> CGEventFlags {
        let held = heldModifiers()
        var f: CGEventFlags = []
        for m in ModKind.allCases {
            if held.contains(m) || (stickyMods[m] ?? .off) != .off { f.insert(m.flag) }
        }
        return f
    }

    private func isShiftEffective() -> Bool {
        heldModifiers().contains(.shift) || (stickyMods[.shift] ?? .off) != .off
    }

    private func markHeldModifiersAsChordUsed() {
        for slot in activeSlots.values {
            if let k = slot.key, case .modifier = k.action { slot.chordUsed = true }
        }
    }

    private func clearOneShotStickyModifiers() {
        var changed = false
        for m in ModKind.allCases {
            if stickyMods[m] == .oneShot {
                stickyMods[m] = .off
                changed = true
            }
        }
        if changed { needsDisplay = true }
    }

    private func hitKeyAndRect(at pt: CGPoint) -> (KeyDef, CGRect)? {
        for (k, rect) in keyRects {
            if rect.insetBy(dx: -2, dy: -2).contains(pt) { return (k, rect) }
        }
        return nil
    }

    private func displayText(for key: KeyDef) -> String {
        if let sl = key.shiftLabel {
            let isLetter = key.label.count == 1 && key.label.first!.isLetter
            let useShift = isLetter ? (isShiftEffective() || capsOn) : isShiftEffective()
            return useShift ? sl : key.label
        }
        return key.label
    }

    private func showCallout(for key: KeyDef, rect: CGRect) {
        guard key.style != .space, let w = window else { return }
        let winRect = convert(rect, to: nil)
        let screenRect = w.convertToScreen(winRect)
        callout.show(text: displayText(for: key), symbol: key.sfSymbol, aboveScreenRect: screenRect)
    }

    private func flashKeyBriefly(_ keyId: String) {
        releaseFlashKeyIds.insert(keyId)
        needsDisplay = true
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.11) { [weak self] in
            self?.releaseFlashKeyIds.remove(keyId)
            self?.needsDisplay = true
        }
    }

    private func emitKeyAction(_ key: KeyDef) {
        let flags = effectiveFlags()
        markHeldModifiersAsChordUsed()

        if fnMode, let fvk = key.fnVk {
            injector.tapKey(fvk, flags: flags)
            clearOneShotStickyModifiers()
            return
        }

        switch key.action {
        case .vk(let vk):
            var finalFlags = flags
            if capsOn && !finalFlags.contains(.maskShift) && !finalFlags.contains(.maskCommand) && !finalFlags.contains(.maskControl) {
                if key.label.count == 1 && key.label.first!.isLetter {
                    finalFlags.insert(.maskShift)
                }
            }
            injector.tapKey(vk, flags: finalFlags)
            clearOneShotStickyModifiers()

        case .combo(let vk, let presetFlags):
            injector.tapKey(vk, flags: presetFlags.union(flags))
            clearOneShotStickyModifiers()

        case .media(let m):
            injector.tapMediaKey(m)

        case .capsLock:
            capsOn.toggle()
            needsDisplay = true

        case .globe:
            InputSourceHelper.cycleInputSource()
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.08) { [weak self] in
                self?.globeBadge = InputSourceHelper.currentShortBadge()
                self?.needsDisplay = true
            }

        case .modifier:
            break
        }
    }

    private func startRepeatIfApplicable(token: Int) {
        guard let slot = activeSlots[token] else { return }
        slot.stopRepeat()
        guard let key = slot.key, key.repeatable else { return }
        let keyId = key.id
        slot.repeatStartTimer = Timer.scheduledTimer(withTimeInterval: 0.42, repeats: false) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, let cur = self.activeSlots[token], cur.key?.id == keyId else { return }
                cur.didAutoRepeat = true
                self.sound.playClick()
                self.emitKeyAction(key)
                cur.repeatTickTimer = Timer.scheduledTimer(withTimeInterval: 0.06, repeats: true) { [weak self] _ in
                    Task { @MainActor [weak self] in
                        guard let self, let cur2 = self.activeSlots[token], cur2.key?.id == keyId else { return }
                        self.sound.playClick()
                        self.emitKeyAction(key)
                    }
                }
            }
        }
    }

    private func pointerDown(token: Int, point: CGPoint) {
        if let prev = activeSlots.removeValue(forKey: token) { prev.stopRepeat() }
        guard let (key, rect) = hitKeyAndRect(at: point) else { return }
        activeSlots[token] = ActiveTouchSlot(token: token, key: key, rect: rect)
        showCallout(for: key, rect: rect)
        needsDisplay = true
        startRepeatIfApplicable(token: token)
    }

    private func pointerMoved(token: Int, point: CGPoint) {
        guard let slot = activeSlots[token] else { return }
        if let cur = slot.key, case .modifier = cur.action { return }
        if let (newKey, newRect) = hitKeyAndRect(at: point) {
            if slot.key?.id != newKey.id {
                slot.stopRepeat()
                slot.key = newKey
                slot.rect = newRect
                slot.didAutoRepeat = false
                showCallout(for: newKey, rect: newRect)
                startRepeatIfApplicable(token: token)
                needsDisplay = true
            }
        } else {
            slot.stopRepeat()
            slot.key = nil
            callout.hideNow()
            needsDisplay = true
        }
    }

    private func pointerUp(token: Int, point: CGPoint, cancelled: Bool) {
        guard let slot = activeSlots.removeValue(forKey: token) else { return }
        slot.stopRepeat()
        callout.hideSoon(0.08)

        guard !cancelled, let key = slot.key else {
            needsDisplay = true
            return
        }

        switch key.action {
        case .modifier(let m):
            if slot.chordUsed {
                if stickyMods[m] == .oneShot { stickyMods[m] = .off }
            } else {
                let now = CACurrentMediaTime()
                let last = lastModTapTime[m] ?? 0
                let cur = stickyMods[m] ?? .off
                switch cur {
                case .off:     stickyMods[m] = .oneShot
                case .oneShot: stickyMods[m] = ((now - last) < 0.40) ? .locked : .off
                case .locked:  stickyMods[m] = .off
                }
                lastModTapTime[m] = now
                sound.playClick()
            }
            needsDisplay = true

        default:
            if !slot.didAutoRepeat {
                sound.playClick()
                flashKeyBriefly(key.id)
                emitKeyAction(key)
            }
            needsDisplay = true
        }
    }

    override func mouseDown(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.15 { return }
        pointerDown(token: -1, point: convert(event.locationInWindow, from: nil))
    }

    override func mouseDragged(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.15 { return }
        pointerMoved(token: -1, point: convert(event.locationInWindow, from: nil))
    }

    override func mouseUp(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.15 { return }
        pointerUp(token: -1, point: convert(event.locationInWindow, from: nil), cancelled: false)
    }

    // MARK: - Native macOS Monochrome Liquid Glass Drawing

    override func draw(_ dirtyRect: NSRect) {
        if keyRects.isEmpty { recomputeRects() }
        let isDark = effectiveAppearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
        let shiftActive = isShiftEffective()
        let heldMods = heldModifiers()
        var pressedIds: Set<String> = releaseFlashKeyIds
        for slot in activeSlots.values {
            if let id = slot.key?.id { pressedIds.insert(id) }
        }

        for (key, rect) in keyRects {
            let pressed = pressedIds.contains(key.id)
            var modHeld = false
            var sticky: StickyState = .off
            if case .modifier(let m) = key.action {
                modHeld = heldMods.contains(m)
                sticky = stickyMods[m] ?? .off
            }
            if case .capsLock = key.action { sticky = capsOn ? .locked : .off }

            let drawRect = pressed ? rect.insetBy(dx: 1.0, dy: 1.0) : rect
            let radius: CGFloat = min(8.0, drawRect.height * 0.22)
            let path = NSBezierPath(roundedRect: drawRect, xRadius: radius, yRadius: radius)

            // Restrained native macOS keycap fills
            let bg: NSColor
            if pressed || modHeld {
                bg = NSColor.controlAccentColor.withAlphaComponent(0.92)
            } else if sticky == .locked {
                bg = NSColor.controlAccentColor.withAlphaComponent(0.84)
            } else if sticky == .oneShot {
                bg = NSColor.controlAccentColor.withAlphaComponent(0.42)
            } else {
                switch key.style {
                case .accent:
                    bg = isDark
                        ? NSColor(white: 0.34, alpha: 0.80)
                        : NSColor(white: 0.90, alpha: 0.88)
                case .function:
                    bg = isDark
                        ? NSColor(white: 0.19, alpha: 0.68)
                        : NSColor(white: 0.85, alpha: 0.72)
                case .normal, .space:
                    bg = isDark
                        ? NSColor(white: 0.28, alpha: 0.74)
                        : NSColor(white: 0.99, alpha: 0.86)
                }
            }
            bg.setFill()
            path.fill()

            let border = (pressed || modHeld)
                ? NSColor.white.withAlphaComponent(0.55)
                : (isDark ? NSColor.white.withAlphaComponent(0.14) : NSColor.black.withAlphaComponent(0.12))
            border.setStroke()
            path.lineWidth = (pressed || modHeld) ? 1.0 : 0.65
            path.stroke()

            let active = pressed || modHeld || sticky != .off
            let fg: NSColor = active
                ? .white
                : (isDark ? NSColor(white: 0.95, alpha: 1.0) : NSColor(white: 0.10, alpha: 1.0))

            if case .globe = key.action {
                // Monochrome SF Symbol globe + compact EN/中 indicator
                let iconRect = CGRect(x: drawRect.minX + 6, y: drawRect.minY, width: drawRect.width * 0.45, height: drawRect.height)
                renderSymbol("globe", in: iconRect, pointSize: min(14.5, drawRect.height * 0.36), weight: .regular, color: fg)
                let attrs: [NSAttributedString.Key: Any] = [
                    .font: NSFont.systemFont(ofSize: min(11.5, drawRect.height * 0.28), weight: .medium),
                    .foregroundColor: fg.withAlphaComponent(0.85),
                ]
                let bsz = (globeBadge as NSString).size(withAttributes: attrs)
                (globeBadge as NSString).draw(
                    at: NSPoint(x: drawRect.midX + 2, y: drawRect.midY - bsz.height / 2),
                    withAttributes: attrs
                )
            } else if let sym = (sticky == .locked ? (key.activeSfSymbol ?? key.sfSymbol) : key.sfSymbol) {
                if let sub = key.subLabel {
                    if fnMode {
                        // In fn mode, emphasize F1..F12 in center
                        let attrs: [NSAttributedString.Key: Any] = [
                            .font: NSFont.systemFont(ofSize: min(13.5, drawRect.height * 0.36), weight: .medium),
                            .foregroundColor: fg,
                        ]
                        let sz = (sub as NSString).size(withAttributes: attrs)
                        (sub as NSString).draw(
                            at: NSPoint(x: drawRect.midX - sz.width / 2, y: drawRect.midY - sz.height / 2),
                            withAttributes: attrs
                        )
                    } else {
                        // Authentic MacBook dual legend: SF Symbol on upper 62%, tiny F1..F12 on lower 38%
                        let iconRect = CGRect(x: drawRect.minX, y: drawRect.minY + 1, width: drawRect.width, height: drawRect.height * 0.62)
                        let pt = min(13.5, max(10.0, drawRect.height * 0.31))
                        renderSymbol(sym, in: iconRect, pointSize: pt, weight: active ? .semibold : .regular, color: fg)
                        let subAttrs: [NSAttributedString.Key: Any] = [
                            .font: NSFont.systemFont(ofSize: max(8.0, drawRect.height * 0.21), weight: .regular),
                            .foregroundColor: fg.withAlphaComponent(0.55),
                        ]
                        let ssz = (sub as NSString).size(withAttributes: subAttrs)
                        (sub as NSString).draw(
                            at: NSPoint(x: drawRect.midX - ssz.width / 2, y: drawRect.maxY - ssz.height - 2.5),
                            withAttributes: subAttrs
                        )
                    }
                } else {
                    let pt = min(15.5, max(11.0, drawRect.height * 0.36))
                    renderSymbol(sym, in: drawRect, pointSize: pt, weight: active ? .semibold : .regular, color: fg)
                }
            } else {
                let mainText = displayText(for: key)
                if !mainText.isEmpty {
                    let fontSize: CGFloat = min(16.5, max(11.0, drawRect.height * (key.style == .function ? 0.33 : 0.41)))
                    let font = NSFont.systemFont(ofSize: fontSize, weight: active ? .medium : .regular)
                    let attrs: [NSAttributedString.Key: Any] = [
                        .font: font,
                        .foregroundColor: fg,
                    ]
                    let sz = (mainText as NSString).size(withAttributes: attrs)
                    let yOffset: CGFloat = (key.secondaryTop != nil && !shiftActive) ? 3.5 : 0.0
                    (mainText as NSString).draw(
                        at: NSPoint(x: drawRect.midX - sz.width / 2, y: drawRect.midY - sz.height / 2 + yOffset),
                        withAttributes: attrs
                    )
                }
                if let top = key.secondaryTop, !shiftActive {
                    let topAttrs: [NSAttributedString.Key: Any] = [
                        .font: NSFont.systemFont(ofSize: max(9.0, drawRect.height * 0.22), weight: .regular),
                        .foregroundColor: fg.withAlphaComponent(0.48),
                    ]
                    (top as NSString).draw(
                        at: NSPoint(x: drawRect.minX + 5, y: drawRect.minY + 3),
                        withAttributes: topAttrs
                    )
                }
            }

            if sticky == .locked {
                let dotRect = CGRect(x: drawRect.maxX - 8.5, y: drawRect.minY + 5, width: 4, height: 4)
                NSColor.white.setFill()
                NSBezierPath(ovalIn: dotRect).fill()
            }
        }
    }

    func cleanup() {
        for slot in activeSlots.values { slot.stopRepeat() }
        activeSlots.removeAll()
        releaseFlashKeyIds.removeAll()
        for m in ModKind.allCases { stickyMods[m] = .off }
        callout.hideNow()
        injector.releaseAllStuckModifiers()
        needsDisplay = true
    }
}

// MARK: - Minimalist macOS Top Header Bar (Pure SF Symbols, Zero Emoji)

@MainActor
private final class HeaderBarView: NSView {
    var onClose: (() -> Void)?
    var onCycleSize: (() -> Void)?
    var onToggleSound: (() -> Bool)?
    var onToggleFn: (() -> Bool)?
    var onShortcut: ((CGKeyCode, CGEventFlags) -> Void)?
    var onOpenAccessibility: (() -> Void)?

    private var dragStartScreen: NSPoint = .zero
    private var windowStartOrigin: NSPoint = .zero
    private let trustBtn = NSButton()
    private let sizeBtn = NSButton()
    private let soundBtn = NSButton()
    private let fnBtn = NSButton()

    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        buildControls()
    }

    required init?(coder: NSCoder) { fatalError("unused") }

    private func makeTextBtn(_ title: String, action: Selector) -> NSButton {
        let b = NSButton(title: title, target: self, action: action)
        b.bezelStyle = .recessed
        b.isBordered = true
        b.controlSize = .small
        b.font = NSFont.systemFont(ofSize: 11.5, weight: .medium)
        b.translatesAutoresizingMaskIntoConstraints = false
        return b
    }

    private func makeSymbolBtn(_ symbol: String, tooltip: String, action: Selector) -> NSButton {
        let img = NSImage(systemSymbolName: symbol, accessibilityDescription: tooltip)
        let b = NSButton(image: img ?? NSImage(), target: self, action: action)
        b.bezelStyle = .recessed
        b.isBordered = true
        b.controlSize = .small
        b.imagePosition = .imageOnly
        b.toolTip = tooltip
        b.translatesAutoresizingMaskIntoConstraints = false
        return b
    }

    private func buildControls() {
        let stack = NSStackView()
        stack.orientation = .horizontal
        stack.spacing = 6
        stack.alignment = .centerY
        stack.translatesAutoresizingMaskIntoConstraints = false
        addSubview(stack)

        let gripIcon = NSImageView()
        gripIcon.image = NSImage(systemSymbolName: "line.3.horizontal", accessibilityDescription: "Drag")
        gripIcon.contentTintColor = .secondaryLabelColor
        gripIcon.translatesAutoresizingMaskIntoConstraints = false
        stack.addArrangedSubview(gripIcon)

        let titleLbl = NSTextField(labelWithString: "键盘")
        titleLbl.font = NSFont.systemFont(ofSize: 12, weight: .medium)
        titleLbl.textColor = .secondaryLabelColor
        stack.addArrangedSubview(titleLbl)

        stack.addArrangedSubview(makeTextBtn("⌘C", action: #selector(doCopy)))
        stack.addArrangedSubview(makeTextBtn("⌘V", action: #selector(doPaste)))
        stack.addArrangedSubview(makeTextBtn("⌘A", action: #selector(doAll)))
        stack.addArrangedSubview(makeTextBtn("⌘Z", action: #selector(doUndo)))
        stack.addArrangedSubview(makeTextBtn("⌘W", action: #selector(doCloseTab)))

        trustBtn.title = "授权辅助功能"
        trustBtn.image = NSImage(systemSymbolName: "exclamationmark.triangle", accessibilityDescription: "Accessibility")
        trustBtn.imagePosition = .imageLeading
        trustBtn.bezelStyle = .recessed
        trustBtn.controlSize = .small
        trustBtn.font = NSFont.systemFont(ofSize: 11.5, weight: .medium)
        trustBtn.target = self
        trustBtn.action = #selector(doOpenAX)
        trustBtn.translatesAutoresizingMaskIntoConstraints = false
        stack.addArrangedSubview(trustBtn)

        let spacer = NSView()
        spacer.setContentHuggingPriority(.defaultLow, for: .horizontal)
        stack.addArrangedSubview(spacer)

        fnBtn.title = "fn"
        fnBtn.bezelStyle = .recessed
        fnBtn.setButtonType(.pushOnPushOff)
        fnBtn.controlSize = .small
        fnBtn.font = NSFont.systemFont(ofSize: 11.5, weight: .medium)
        fnBtn.toolTip = "切换顶行：媒体功能 / F1–F12"
        fnBtn.target = self
        fnBtn.action = #selector(doToggleFn)
        stack.addArrangedSubview(fnBtn)

        soundBtn.image = NSImage(systemSymbolName: "speaker.wave.2", accessibilityDescription: "Sound")
        soundBtn.imagePosition = .imageOnly
        soundBtn.bezelStyle = .recessed
        soundBtn.controlSize = .small
        soundBtn.toolTip = "按键音开关"
        soundBtn.target = self
        soundBtn.action = #selector(doToggleSound)
        stack.addArrangedSubview(soundBtn)

        sizeBtn.title = "标准"
        sizeBtn.image = NSImage(systemSymbolName: "arrow.up.left.and.arrow.down.right", accessibilityDescription: "Resize")
        sizeBtn.imagePosition = .imageLeading
        sizeBtn.bezelStyle = .recessed
        sizeBtn.controlSize = .small
        sizeBtn.font = NSFont.systemFont(ofSize: 11.5, weight: .medium)
        sizeBtn.target = self
        sizeBtn.action = #selector(doCycleSize)
        stack.addArrangedSubview(sizeBtn)

        let closeBtn = makeSymbolBtn("xmark", tooltip: "关闭键盘", action: #selector(doClose))
        closeBtn.widthAnchor.constraint(equalToConstant: 28).isActive = true
        stack.addArrangedSubview(closeBtn)

        NSLayoutConstraint.activate([
            stack.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 12),
            stack.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -10),
            stack.topAnchor.constraint(equalTo: topAnchor, constant: 4),
            stack.bottomAnchor.constraint(equalTo: bottomAnchor, constant: -4),
        ])
        refreshTrustState()
    }

    func refreshTrustState() {
        if KernelHidBridge.shared.isConnected {
            trustBtn.isHidden = false
            trustBtn.title = "内核 HID"
            trustBtn.image = NSImage(systemSymbolName: "cpu", accessibilityDescription: "Kernel HID")
            trustBtn.contentTintColor = .systemGreen
            trustBtn.isEnabled = false
            trustBtn.toolTip = "硬件级内核虚拟键盘已就绪（免辅助功能授权 · 支持密码框）"
        } else {
            trustBtn.isEnabled = true
            trustBtn.title = "授权辅助功能"
            trustBtn.image = NSImage(systemSymbolName: "exclamationmark.triangle", accessibilityDescription: "Accessibility")
            trustBtn.contentTintColor = nil
            trustBtn.isHidden = AXIsProcessTrusted()
        }
    }

    func setSizeTitle(_ label: String) {
        sizeBtn.title = label
    }

    @objc private func doCopy()        { onShortcut?(CGKeyCode(kVK_ANSI_C), .maskCommand) }
    @objc private func doPaste()       { onShortcut?(CGKeyCode(kVK_ANSI_V), .maskCommand) }
    @objc private func doAll()         { onShortcut?(CGKeyCode(kVK_ANSI_A), .maskCommand) }
    @objc private func doUndo()        { onShortcut?(CGKeyCode(kVK_ANSI_Z), .maskCommand) }
    @objc private func doCloseTab()    { onShortcut?(CGKeyCode(kVK_ANSI_W), .maskCommand) }
    @objc private func doCycleSize()   { onCycleSize?() }
    @objc private func doClose()       { onClose?() }
    @objc private func doOpenAX()      { onOpenAccessibility?() }
    @objc private func doToggleSound() {
        let on = onToggleSound?() ?? true
        soundBtn.image = NSImage(systemSymbolName: on ? "speaker.wave.2" : "speaker.slash", accessibilityDescription: "Sound")
    }
    @objc private func doToggleFn() {
        let on = onToggleFn?() ?? false
        fnBtn.state = on ? .on : .off
    }

    override func mouseDown(with event: NSEvent) {
        guard let w = window else { return }
        dragStartScreen = NSEvent.mouseLocation
        windowStartOrigin = w.frame.origin
    }

    override func mouseDragged(with event: NSEvent) {
        guard let w = window else { return }
        let cur = NSEvent.mouseLocation
        w.setFrameOrigin(NSPoint(
            x: windowStartOrigin.x + (cur.x - dragStartScreen.x),
            y: windowStartOrigin.y + (cur.y - dragStartScreen.y)
        ))
    }
}

// MARK: - Window Controller & App Delegate

private enum PanelSizePreset: Int, CaseIterable {
    case compact = 0
    case standard = 1
    case wide = 2

    var title: String {
        switch self {
        case .compact:  return "紧凑"
        case .standard: return "标准"
        case .wide:     return "宽屏"
        }
    }

    func size(for screen: NSScreen) -> NSSize {
        let vf = screen.visibleFrame
        switch self {
        case .compact:
            return NSSize(width: min(vf.width - 32, 740), height: min(vf.height * 0.36, 300))
        case .standard:
            return NSSize(width: min(vf.width - 28, 920), height: min(vf.height * 0.41, 350))
        case .wide:
            return NSSize(width: min(vf.width - 20, 1140), height: min(vf.height * 0.45, 390))
        }
    }
}

// MARK: - Lock-Screen Floating Trigger Pill (Visible only on Lock Screen / LoginWindow)

@MainActor
private final class LockTriggerPillView: NSView {
    var onTap: (() -> Void)?
    private var hovered = false

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        let area = NSTrackingArea(rect: .zero, options: [.mouseEnteredAndExited, .activeAlways, .inVisibleRect], owner: self, userInfo: nil)
        addTrackingArea(area)
    }
    required init?(coder: NSCoder) { fatalError("unused") }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
    override func mouseEntered(with event: NSEvent) { hovered = true; needsDisplay = true }
    override func mouseExited(with event: NSEvent)  { hovered = false; needsDisplay = true }
    override func mouseUp(with event: NSEvent) {
        if bounds.contains(convert(event.locationInWindow, from: nil)) { onTap?() }
    }

    override func draw(_ dirtyRect: NSRect) {
        let r = bounds.insetBy(dx: 1, dy: 1)
        let path = NSBezierPath(roundedRect: r, xRadius: r.height / 2, yRadius: r.height / 2)
        NSColor(white: hovered ? 0.24 : 0.14, alpha: 0.88).setFill()
        path.fill()
        NSColor.white.withAlphaComponent(0.28).setStroke()
        path.lineWidth = 1.0
        path.stroke()

        let symRect = CGRect(x: 12, y: (bounds.height - 18) / 2, width: 22, height: 18)
        renderSymbol("keyboard", in: symRect, pointSize: 14, weight: .medium, color: .white)

        let attrs: [NSAttributedString.Key: Any] = [
            .font: NSFont.systemFont(ofSize: 12.5, weight: .semibold),
            .foregroundColor: NSColor.white,
        ]
        let txt = "键盘" as NSString
        let sz = txt.size(withAttributes: attrs)
        txt.draw(at: NSPoint(x: 38, y: (bounds.height - sz.height) / 2), withAttributes: attrs)
    }
}

@main
@MainActor
final class EldenKeyboardAppDelegate: NSObject, NSApplicationDelegate {
    private var panel: FloatingKeyboardPanel!
    private var headerBar: HeaderBarView!
    private var canvas: FullKeyboardCanvasView!
    private var lockPillPanel: FloatingKeyboardPanel?
    private var statusItem: NSStatusItem?
    private let shortcutInjector = KeyInjector()
    private var sizePreset: PanelSizePreset = .standard
    private var trustPollTimer: Timer?
    private var screenLocked: Bool = false
    private var openedForLock: Bool = false

    static func main() {
        let app = NSApplication.shared
        let delegate = EldenKeyboardAppDelegate()
        app.delegate = delegate
        app.setActivationPolicy(.accessory)
        app.run()
    }

    private static func isLoginWindowOrLockedSession() -> Bool {
        guard let dict = CGSessionCopyCurrentDictionary() as? [String: Any] else { return true }
        let onConsole = (dict["kCGSessionOnConsoleKey"] as? Bool) ?? true
        let loginDone = (dict["kCGSessionLoginDoneKey"] as? Bool) ?? true
        let screenLocked = (dict["CGSSessionScreenIsLocked"] as? Bool) ?? false
        return (!loginDone) || screenLocked || (!onConsole)
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        buildPanel()
        buildLockPill()
        buildStatusItem()
        let dnc = DistributedNotificationCenter.default()
        dnc.addObserver(
            self, selector: #selector(menuToggle),
            name: NSNotification.Name("org.elden.EldenKeyboard.toggle"), object: nil
        )
        dnc.addObserver(
            self, selector: #selector(onScreenLocked),
            name: NSNotification.Name("com.apple.screenIsLocked"), object: nil
        )
        dnc.addObserver(
            self, selector: #selector(onScreenUnlocked),
            name: NSNotification.Name("com.apple.screenIsUnlocked"), object: nil
        )
        if Self.isLoginWindowOrLockedSession() {
            screenLocked = true
            showLockPill()
        }
        NSLog("[EldenKeyboard] v%@ Kernel Virtual HID + LockScreen (level=1500, KernelHID=%d, locked=%d)",
              kEldenKeyboardVersion,
              KernelHidBridge.shared.isConnected ? 1 : 0, screenLocked ? 1 : 0)
    }

    private func buildLockPill() {
        let screen = NSScreen.main ?? NSScreen.screens.first!
        let w: CGFloat = 82
        let h: CGFloat = 36
        let origin = NSPoint(x: screen.frame.maxX - w - 24, y: screen.frame.minY + 24)
        let p = FloatingKeyboardPanel(
            contentRect: NSRect(origin: origin, size: NSSize(width: w, height: h)),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        p.isOpaque = false
        p.backgroundColor = .clear
        p.hasShadow = true
        p.isFloatingPanel = true
        p.hidesOnDeactivate = false
        p.canBecomeVisibleWithoutLogin = true
        p.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.assistiveTechHighWindow)) + 1)
        p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
        let view = LockTriggerPillView(frame: NSRect(x: 0, y: 0, width: w, height: h))
        view.onTap = { [weak self] in
            guard let self else { return }
            self.openedForLock = true
            self.togglePanel()
        }
        p.contentView = view
        lockPillPanel = p
    }

    private func showLockPill() {
        guard let p = lockPillPanel else { return }
        if let screen = NSScreen.main ?? NSScreen.screens.first {
            p.setFrameOrigin(NSPoint(x: screen.frame.maxX - p.frame.width - 24, y: screen.frame.minY + 24))
        }
        p.orderFrontRegardless()
    }

    @objc private func onScreenLocked() {
        screenLocked = true
        showLockPill()
        // Automatically bring up keyboard on lock screen so user can type password immediately
        if !panel.isVisible {
            openedForLock = true
            showPanel()
        }
    }

    @objc private func onScreenUnlocked() {
        screenLocked = false
        lockPillPanel?.orderOut(nil)
        if openedForLock {
            openedForLock = false
            hidePanel()
        }
    }

    func applicationWillTerminate(_ notification: Notification) {
        canvas.cleanup()
    }

    private func buildPanel() {
        let screen = NSScreen.main ?? NSScreen.screens.first!
        let sz = sizePreset.size(for: screen)
        let origin = NSPoint(
            x: screen.visibleFrame.midX - sz.width / 2,
            y: screen.visibleFrame.minY + 14
        )
        let p = FloatingKeyboardPanel(
            contentRect: NSRect(origin: origin, size: sz),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        p.isOpaque = false
        p.backgroundColor = .clear
        p.hasShadow = true
        p.isFloatingPanel = true
        p.hidesOnDeactivate = false
        p.canBecomeVisibleWithoutLogin = true
        p.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.assistiveTechHighWindow)))
        p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]

        let container: NSView
        if #available(macOS 26.0, *) {
            let glass = NSGlassEffectView(frame: NSRect(origin: .zero, size: sz))
            glass.cornerRadius = 18
            glass.autoresizingMask = [.width, .height]
            container = glass
        } else {
            let vfx = NSVisualEffectView(frame: NSRect(origin: .zero, size: sz))
            vfx.material = .hudWindow
            vfx.blendingMode = .behindWindow
            vfx.state = .active
            vfx.wantsLayer = true
            vfx.layer?.cornerRadius = 18
            vfx.layer?.masksToBounds = true
            vfx.autoresizingMask = [.width, .height]
            container = vfx
        }

        let headerH: CGFloat = 34
        let hb = HeaderBarView(frame: NSRect(x: 0, y: sz.height - headerH, width: sz.width, height: headerH))
        hb.autoresizingMask = [.width, .minYMargin]
        hb.onClose = { [weak self] in self?.hidePanel() }
        hb.onCycleSize = { [weak self] in self?.cycleSize() }
        hb.onShortcut = { [weak self] vk, flags in self?.shortcutInjector.tapKey(vk, flags: flags) }
        hb.onOpenAccessibility = { [weak self] in self?.openAccessibilitySettings() }

        let cv = FullKeyboardCanvasView(frame: NSRect(x: 0, y: 0, width: sz.width, height: sz.height - headerH))
        cv.autoresizingMask = [.width, .height]
        hb.onToggleSound = { [weak cv] in
            guard let cv else { return true }
            cv.soundEnabled.toggle()
            return cv.soundEnabled
        }
        hb.onToggleFn = { [weak cv] in
            guard let cv else { return false }
            cv.fnMode.toggle()
            return cv.fnMode
        }

        container.addSubview(hb)
        container.addSubview(cv)
        p.contentView = container

        self.panel = p
        self.headerBar = hb
        self.canvas = cv
    }

    private func buildStatusItem() {
        let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        if let btn = item.button {
            btn.image = NSImage(systemSymbolName: "keyboard", accessibilityDescription: "EldenKeyboard")
            btn.image?.isTemplate = true
            btn.target = self
            btn.action = #selector(statusClicked(_:))
            btn.sendAction(on: [.leftMouseUp, .rightMouseUp])
            btn.toolTip = "EldenKeyboard（左键显隐 / 右键菜单）"
        }
        statusItem = item
    }

    private func updateIcon() {
        guard let btn = statusItem?.button else { return }
        let name = panel.isVisible ? "keyboard.chevron.compact.down" : "keyboard"
        btn.image = NSImage(systemSymbolName: name, accessibilityDescription: "EldenKeyboard")
        btn.image?.isTemplate = true
    }

    private func showPanel() {
        headerBar.refreshTrustState()
        panel.orderFrontRegardless()
        updateIcon()
        if !KernelHidBridge.shared.isConnected && !AXIsProcessTrusted() && trustPollTimer == nil {
            trustPollTimer = Timer.scheduledTimer(withTimeInterval: 1.5, repeats: true) { [weak self] t in
                Task { @MainActor [weak self] in
                    guard let self else { t.invalidate(); return }
                    self.headerBar.refreshTrustState()
                    if KernelHidBridge.shared.isConnected || AXIsProcessTrusted() {
                        t.invalidate()
                        self.trustPollTimer = nil
                    }
                }
            }
        }
    }

    private func hidePanel() {
        canvas.cleanup()
        panel.orderOut(nil)
        updateIcon()
    }

    private func togglePanel() {
        if panel.isVisible { hidePanel() } else { showPanel() }
    }

    private func cycleSize() {
        let all = PanelSizePreset.allCases
        sizePreset = all[(sizePreset.rawValue + 1) % all.count]
        headerBar.setSizeTitle(sizePreset.title)
        let screen = panel.screen ?? NSScreen.main ?? NSScreen.screens.first!
        let newSz = sizePreset.size(for: screen)
        let oldF = panel.frame
        let newX = min(max(oldF.midX - newSz.width / 2, screen.visibleFrame.minX + 8),
                       screen.visibleFrame.maxX - newSz.width - 8)
        let newY = min(max(oldF.minY, screen.visibleFrame.minY + 8),
                       screen.visibleFrame.maxY - newSz.height - 8)
        panel.setFrame(NSRect(x: newX, y: newY, width: newSz.width, height: newSz.height), display: true, animate: true)
    }

    private func openAccessibilitySettings() {
        hidePanel()
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility") {
            NSWorkspace.shared.open(url)
        }
    }

    @objc private func statusClicked(_ sender: NSStatusBarButton) {
        let ev = NSApp.currentEvent
        if ev?.type == .rightMouseUp || (ev?.modifierFlags.contains(.control) == true) {
            let menu = NSMenu()
            let t = NSMenuItem(title: panel.isVisible ? "隐藏键盘" : "显示键盘", action: #selector(menuToggle), keyEquivalent: "")
            t.target = self; menu.addItem(t)

            let s = NSMenuItem(title: "切换尺寸（当前: \(sizePreset.title)）", action: #selector(menuSize), keyEquivalent: "")
            s.target = self; menu.addItem(s)

            let ax = NSMenuItem(title: AXIsProcessTrusted() ? "辅助功能已授权" : "打开辅助功能授权页…", action: #selector(menuAX), keyEquivalent: "")
            ax.target = self; ax.isEnabled = !AXIsProcessTrusted(); menu.addItem(ax)

            menu.addItem(.separator())
            let q = NSMenuItem(title: "退出 EldenKeyboard", action: #selector(menuQuit), keyEquivalent: "q")
            q.target = self; menu.addItem(q)

            statusItem?.menu = menu
            sender.performClick(nil)
            statusItem?.menu = nil
        } else {
            togglePanel()
        }
    }

    @objc private func menuToggle() { togglePanel() }
    @objc private func menuSize()   { cycleSize(); if !panel.isVisible { showPanel() } }
    @objc private func menuAX()     { openAccessibilitySettings() }
    @objc private func menuQuit()   { NSApp.terminate(nil) }
}
