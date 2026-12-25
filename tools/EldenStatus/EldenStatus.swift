// SPDX-License-Identifier: BSD-2-Clause-Patent
// EldenStatus.app v3.0 — Compact native macOS Control-Center popover for Legion Y700 Gen 4.
// - Zero subprocess forks on hot path: reads IOKit & sysctl directly.
// - Direct selection of adaptive or fixed display refresh rates.
// - Safe Aqua-session EldenUnlock integration (never calls SACSwitchToLoginWindow mid-sleep fade).

import AppKit
import Darwin
import Foundation
import IOKit
import QuartzCore
import SystemConfiguration
import notify

// MARK: - Direct IOKit Reader (zero fork overhead)

enum IOKitReader {
    static func properties(ofClass className: String) -> [String: Any]? {
        if let matching = IOServiceMatching(className) {
            let service = IOServiceGetMatchingService(kIOMainPortDefault, matching)
            if service != IO_OBJECT_NULL {
                defer { IOObjectRelease(service) }
                var propsRef: Unmanaged<CFMutableDictionary>?
                if IORegistryEntryCreateCFProperties(service, &propsRef, kCFAllocatorDefault, 0) == KERN_SUCCESS,
                   let dict = propsRef?.takeRetainedValue() as? [String: Any] {
                    return dict
                }
            }
        }
        return nil
    }

    static func int64(_ dict: [String: Any]?, _ key: String) -> Int64? {
        guard let val = dict?[key] else { return nil }
        if let n = val as? NSNumber { return n.int64Value }
        return nil
    }

    static func bool(_ dict: [String: Any]?, _ key: String) -> Bool? {
        guard let val = dict?[key] else { return nil }
        if let b = val as? Bool { return b }
        if let n = val as? NSNumber { return n.int64Value != 0 }
        return nil
    }

    static func string(_ dict: [String: Any]?, _ key: String) -> String? {
        dict?[key] as? String
    }

    @discardableResult
    static func setProperty(ofClass className: String, key: String, value: Any) -> Bool {
        guard let matching = IOServiceMatching(className) else { return false }
        let service = IOServiceGetMatchingService(kIOMainPortDefault, matching)
        guard service != IO_OBJECT_NULL else { return false }
        defer { IOObjectRelease(service) }
        let dict: NSDictionary = [key: value]
        return IORegistryEntrySetCFProperties(service, dict) == KERN_SUCCESS
    }

    static func usbHostDeviceNames() -> [String] {
        guard let matching = IOServiceMatching("IOUSBHostDevice") else { return [] }
        var iter: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) == KERN_SUCCESS else {
            return []
        }
        defer { IOObjectRelease(iter) }
        var names: [String] = []
        while true {
            let obj = IOIteratorNext(iter)
            if obj == IO_OBJECT_NULL { break }
            defer { IOObjectRelease(obj) }
            var propsRef: Unmanaged<CFMutableDictionary>?
            if IORegistryEntryCreateCFProperties(obj, &propsRef, kCFAllocatorDefault, 0) == KERN_SUCCESS,
               let dict = propsRef?.takeRetainedValue() as? [String: Any] {
                let prod = (dict["USB Product Name"] as? String) ?? (dict["kUSBProductString"] as? String)
                if let p = prod?.trimmingCharacters(in: .whitespacesAndNewlines), !p.isEmpty {
                    names.append(p)
                }
            }
        }
        return names
    }
}

// MARK: - Telemetry Snapshot Model

struct EldenSnapshot {
    var uptimeStr: String = "--"

    // Battery & Power
    var percent: Int = 0
    var isCharging: Bool = false
    var externalConnected: Bool = false
    var packVoltageV: Double = 0
    var packCurrentA: Double = 0
    var packPowerW: Double = 0
    var systemInW: Double = 0
    var systemLoadW: Double = 0
    var batteryTempC: Double = 0
    var fullCapacityMah: Int = 0
    var designCapacityMah: Int = 7600
    var chargeCtrlEnabled: Bool = false
    var chargeModeCode: Int = 0
    var chargeHeld: Bool = false
    var chargeLimitPct: Int = 0
    var torchAvailable: Bool = false
    var torchLit: Bool = false
    var torchMa: Int = 0

    // USB-C Ports
    var longOnline: Bool = false
    var longPowerW: Double = 0
    var shortOnline: Bool = false
    var shortPowerW: Double = 0
    var usbHostRole: String = "device"
    var usbDevices: [String] = []

    // Core Hardware (condensed)
    var cpuTempC: Double = 0
    var skinTempC: Double = 0
    var brightnessNits: Double = 0

    // Refresh Rate
    var refreshHz: Int = 165
    var refreshReason: String = ""

    var activeDisplayPowerW: Double {
        if isCharging {
            let inW = max(systemInW, max(shortPowerW, longPowerW))
            return max(inW, max(0, packPowerW))
        } else if externalConnected && systemInW >= 0.5 {
            return systemInW
        } else {
            return systemLoadW >= 0.3 ? systemLoadW : abs(packPowerW)
        }
    }

    var batteryHealthPct: Int {
        guard designCapacityMah > 0, fullCapacityMah > 0 else { return 0 }
        return min(100, Int(round(Double(fullCapacityMah) * 100.0 / Double(designCapacityMah))))
    }

    var powerState: String {
        if chargeHeld && externalConnected {
            if chargeModeCode == 1 { return "旁路供电" }
            if chargeLimitPct > 0 { return "限充 \(chargeLimitPct)%" }
            return "暂停充电"
        }
        if isCharging { return "充电中" }
        if externalConnected { return percent >= 99 ? "已充满" : "外接供电" }
        return "电池供电"
    }

    var portStatus: String {
        if shortOnline { return "短边 USB-C" }
        if usbHostRole == "host" { return usbDevices.first ?? "长边外设" }
        if longOnline { return "长边 USB-C" }
        return ""
    }

    static func collect() -> EldenSnapshot {
        var s = EldenSnapshot()

        var tv = timeval()
        var sz = MemoryLayout<timeval>.size
        var mib: [Int32] = [CTL_KERN, KERN_BOOTTIME]
        if sysctl(&mib, 2, &tv, &sz, nil, 0) == 0 {
            let secs = max(0, Int(Date().timeIntervalSince1970) - tv.tv_sec)
            let h = secs / 3600
            let m = (secs % 3600) / 60
            s.uptimeStr = h > 0 ? "\(h)h \(m)m" : "\(m)m"
        }

        if let sb = IOKitReader.properties(ofClass: "AppleSmartBattery") {
            s.percent = Int(IOKitReader.int64(sb, "CurrentCapacity") ?? 0)
            s.isCharging = IOKitReader.bool(sb, "IsCharging") ?? false
            s.externalConnected = IOKitReader.bool(sb, "ExternalConnected") ?? false
            s.packVoltageV = Double(IOKitReader.int64(sb, "Voltage") ?? 0) / 1000.0
            let rawAmp = IOKitReader.int64(sb, "InstantAmperage") ?? 0
            s.packCurrentA = Double(rawAmp) / 1000.0
            s.packPowerW = s.packVoltageV * s.packCurrentA
            s.batteryTempC = Double(IOKitReader.int64(sb, "Temperature") ?? 0) / 100.0
            s.designCapacityMah = Int(IOKitReader.int64(sb, "DesignCapacity") ?? 7600)
            s.fullCapacityMah = Int(IOKitReader.int64(sb, "AppleRawMaxCapacity") ?? 0)
            if let td = sb["PowerTelemetryData"] as? [String: Any] {
                s.systemInW = Double(IOKitReader.int64(td, "SystemPowerIn") ?? 0) / 1000.0
                s.systemLoadW = Double(IOKitReader.int64(td, "SystemLoad") ?? 0) / 1000.0
            }
        }

        if let ep = IOKitReader.properties(ofClass: "ErhaiPower") {
            if let pv = IOKitReader.int64(ep, "PackVoltageUV"), pv > 0 {
                s.packVoltageV = Double(pv) / 1_000_000.0
            }
            if let nc = IOKitReader.int64(ep, "NetChargeCurrentUA") {
                s.packCurrentA = Double(nc) / 1_000_000.0
                s.packPowerW = s.packVoltageV * s.packCurrentA
            }
            s.longOnline = (IOKitReader.int64(ep, "ExternalOnline") ?? 0) != 0
            let lvRaw = IOKitReader.int64(ep, "VBUSMicrovolts") ?? 0
            let laRaw = max(0, IOKitReader.int64(ep, "IBUSMicroamps") ?? 0)
            let lv = Double(lvRaw) / 1_000_000.0
            let la = Double(laRaw) / 1_000_000.0
            // PD PPS can leave the input current sensor at 9-12 mA (and one connector can read
            // ~1 V).  Such a sample is not a real input measurement; report no input power for
            // it and let the battery's net power (packPowerW) be the reading, as miaoyu's
            // ChargeReading.h does for the menu bar.
            let lvSuspect = lvRaw < 3_000_000 || laRaw <= 15_000
            s.longPowerW = lvSuspect ? 0 : lv * la
            if let shortOn = IOKitReader.int64(ep, "ShortPortOnline") {
                s.shortOnline = shortOn != 0
                let svRaw = IOKitReader.int64(ep, "ShortPortVoltageUV") ?? 0
                let saRaw = max(0, IOKitReader.int64(ep, "ShortPortCurrentUA") ?? 0)
                let sv = Double(svRaw) / 1_000_000.0
                let sa = Double(saRaw) / 1_000_000.0
                s.shortPowerW = (svRaw < 3_000_000 || saRaw <= 15_000) ? 0 : sv * sa
            }
            s.chargeCtrlEnabled = IOKitReader.bool(ep, "EldenChargeCtrlEnabled") ?? false
            s.chargeModeCode = Int(IOKitReader.int64(ep, "EldenChargeModeCode") ?? 0)
            s.chargeHeld = IOKitReader.bool(ep, "EldenChargeHeld") ?? false
            s.chargeLimitPct = Int(IOKitReader.int64(ep, "EldenChargeLimitPercent") ?? 0)
        }

        if let uh = IOKitReader.properties(ofClass: "Sm8750UsbHost") {
            s.usbHostRole = IOKitReader.string(uh, "sm8750-usbhost-role") ?? "device"
        }
        if let tr = IOKitReader.properties(ofClass: "Sm8750Torch") {
            let level = Int(IOKitReader.int64(tr, "sm8750-torch") ?? 0)
            s.torchAvailable = (level >= 2)
            s.torchLit = IOKitReader.bool(tr, "sm8750-torch-lit") ?? false
            s.torchMa = Int(IOKitReader.int64(tr, "sm8750-torch-ma") ?? 0)
        }
        if s.usbHostRole == "host" {
            s.usbDevices = IOKitReader.usbHostDeviceNames()
        }

        if let th = IOKitReader.properties(ofClass: "Sm8750Thermal") {
            s.cpuTempC = Double(IOKitReader.int64(th, "hottest-cpu-deci-c") ?? 0) / 10.0
            s.skinTempC = Double(IOKitReader.int64(th, "skin-mC") ?? 0) / 1000.0
        }

        if let bl = IOKitReader.properties(ofClass: "ErhaiBacklight") {
            if let params = bl["IODisplayParameters"] as? [String: Any],
               let bn = params["BrightnessMilliNits"] as? [String: Any],
               let val = IOKitReader.int64(bn, "value") {
                s.brightnessNits = Double(val) / 1000.0
            }
        }
        if let gop = IOKitReader.properties(ofClass: "NativeGopDisplay"), s.brightnessNits == 0 {
            if let nitsFix = IOKitReader.int64(gop, "erhai-swap-brightness-nits-16.16") {
                s.brightnessNits = Double(nitsFix) / 65536.0
            }
        }

        if let dpu = IOKitReader.properties(ofClass: "Sm8750Dpu"),
           let hz = IOKitReader.int64(dpu, "sm8750-dpu-mode-hz"), hz > 0 {
            s.refreshHz = Int(hz)
        }
        if let stData = try? Data(contentsOf: URL(fileURLWithPath: "/Users/Shared/elden-refresh-state.json")),
           let obj = try? JSONSerialization.jsonObject(with: stData) as? [String: Any] {
            if let r = obj["reason"] as? String { s.refreshReason = r }
            if let ah = obj["active_hz"] as? Int, ah > 0 { s.refreshHz = ah }
        }
        return s
    }
}

// MARK: - Panel components

@MainActor
private enum Theme {
    static func isDark(_ view: NSView) -> Bool {
        view.effectiveAppearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
    }

    static func symbol(_ name: String, size: CGFloat = 12, weight: NSFont.Weight = .medium) -> NSImage? {
        let cfg = NSImage.SymbolConfiguration(pointSize: size, weight: weight)
        let img = NSImage(systemSymbolName: name, accessibilityDescription: nil)?.withSymbolConfiguration(cfg)
        img?.isTemplate = true
        return img
    }

    static func label(_ text: String, size: CGFloat = 13, weight: NSFont.Weight = .medium,
                      color: NSColor = .labelColor) -> NSTextField {
        let label = NSTextField(labelWithString: text)
        label.font = .systemFont(ofSize: size, weight: weight)
        label.textColor = color
        label.maximumNumberOfLines = 1
        label.lineBreakMode = .byTruncatingTail
        return label
    }

    static func number(_ size: CGFloat, weight: NSFont.Weight = .semibold) -> NSTextField {
        let field = label("—")
        field.font = .monospacedDigitSystemFont(ofSize: size, weight: weight)
        return field
    }

    static func icon(_ name: String, size: CGFloat = 13) -> NSImageView {
        let view = NSImageView()
        view.image = symbol(name, size: size)
        view.contentTintColor = .secondaryLabelColor
        return view
    }

    static func row(_ items: [NSView], spacing: CGFloat = 6) -> NSStackView {
        let row = NSStackView(views: items)
        row.orientation = .horizontal
        row.alignment = .centerY
        row.spacing = spacing
        return row
    }

    static func spacer() -> NSView {
        let space = NSView()
        space.setContentHuggingPriority(.init(1), for: .horizontal)
        return space
    }
}

@MainActor
private final class PanelStack: NSStackView {
    override func draw(_ dirtyRect: NSRect) {
        let color = Theme.isDark(self)
            ? NSColor(srgbRed: 0.06, green: 0.08, blue: 0.11, alpha: 0.78)
            : NSColor(srgbRed: 0.95, green: 0.97, blue: 1.0, alpha: 0.75)
        color.setFill()
        bounds.fill()
    }

    override func viewDidChangeEffectiveAppearance() {
        super.viewDidChangeEffectiveAppearance()
        needsDisplay = true
    }
}

@MainActor
private final class PanelSection: NSStackView {
    var tint: NSColor? { didSet { needsDisplay = true } }

    init(rows: [NSView], spacing: CGFloat = 10) {
        super.init(frame: .zero)
        orientation = .vertical
        alignment = .leading
        self.spacing = spacing
        edgeInsets = NSEdgeInsets(top: 13, left: 15, bottom: 13, right: 15)
        for item in rows {
            addArrangedSubview(item)
            item.widthAnchor.constraint(equalTo: widthAnchor, constant: -30).isActive = true
        }
    }
    required init?(coder: NSCoder) { fatalError() }

    override func viewDidChangeEffectiveAppearance() {
        super.viewDidChangeEffectiveAppearance()
        needsDisplay = true
    }

    override func draw(_ dirtyRect: NSRect) {
        let dark = Theme.isDark(self)
        let path = NSBezierPath(roundedRect: bounds, xRadius: 18, yRadius: 18)
        let surface = dark ? NSColor(white: 1, alpha: 0.075) : NSColor.white.withAlphaComponent(0.87)
        surface.setFill()
        path.fill()
        if let tint {
            let glow = NSGradient(starting: tint.withAlphaComponent(dark ? 0.26 : 0.18),
                                  ending: tint.withAlphaComponent(0))
            glow?.draw(in: path, relativeCenterPosition: NSPoint(x: -0.95, y: isFlipped ? -1 : 1))
        }
    }
}

@MainActor
private final class BatteryLevel: NSView {
    var percent = 0 { didSet { needsDisplay = true } }
    var tint = NSColor.systemTeal { didSet { needsDisplay = true } }

    override var intrinsicContentSize: NSSize { NSSize(width: NSView.noIntrinsicMetric, height: 8) }

    override func draw(_ dirtyRect: NSRect) {
        let track = NSBezierPath(roundedRect: bounds, xRadius: 4, yRadius: 4)
        NSColor.labelColor.withAlphaComponent(0.09).setFill()
        track.fill()
        let width = bounds.width * CGFloat(min(100, max(0, percent))) / 100
        guard width > 0 else { return }
        let fill = NSRect(x: 0, y: 0, width: width, height: bounds.height)
        let path = NSBezierPath(roundedRect: fill, xRadius: 4, yRadius: 4)
        let end = tint.blended(withFraction: 0.35, of: .white) ?? tint
        NSGradient(starting: tint, ending: end)?.draw(in: path, angle: 0)
    }
}

@MainActor
private final class Reading: NSStackView {
    private let value = Theme.number(19, weight: .medium)
    private let icon: NSImageView

    init(_ title: String, symbol: String) {
        icon = Theme.icon(symbol, size: 12)
        super.init(frame: .zero)
        orientation = .vertical
        alignment = .centerX
        spacing = 3
        addArrangedSubview(Theme.row([icon, Theme.label(title, size: 12, color: .secondaryLabelColor)], spacing: 4))
        addArrangedSubview(value)
    }
    required init?(coder: NSCoder) { fatalError() }

    func update(_ text: String, warning: NSColor? = nil) {
        value.stringValue = text
        value.textColor = warning ?? .labelColor
        icon.contentTintColor = warning ?? .secondaryLabelColor
    }
}

@MainActor
private final class RefreshSelector: NSSegmentedControl {
    static let modes = ["auto", "60", "90", "120", "144", "165"]
    private var scroll: CGFloat = 0

    init() {
        super.init(frame: .zero)
        segmentCount = Self.modes.count
        trackingMode = .selectOne
        for (index, mode) in Self.modes.enumerated() {
            setLabel(mode == "auto" ? "自动" : mode, forSegment: index)
        }
        segmentStyle = .rounded
        segmentDistribution = .fillEqually
        controlSize = .large
        selectedSegmentBezelColor = .controlAccentColor
        setAccessibilityLabel("刷新率，单位赫兹")
    }
    required init?(coder: NSCoder) { fatalError() }

    override func scrollWheel(with event: NSEvent) {
        let delta = abs(event.scrollingDeltaX) > abs(event.scrollingDeltaY)
            ? event.scrollingDeltaX : event.scrollingDeltaY
        if event.phase == .began { scroll = 0 }
        scroll -= delta
        guard abs(scroll) >= (event.hasPreciseScrollingDeltas ? 28 : 1) else { return }
        let next = selectedSegment + (scroll > 0 ? 1 : -1)
        scroll = 0
        guard Self.modes.indices.contains(next) else { return }
        selectedSegment = next
        sendAction(action, to: target)
    }
}

@MainActor
private final class ShortcutButton: NSButton {
    private let icon = NSImageView()
    private let caption: NSTextField
    var isToggled: Bool {
        get { state == .on }
        set {
            state = newValue ? .on : .off
            updateStyle()
        }
    }

    init(_ title: String, symbol: String, toggle: Bool = false) {
        caption = Theme.label(title, size: 11.5)
        super.init(frame: .zero)
        setButtonType(toggle ? .toggle : .momentaryChange)
        isBordered = false
        self.title = ""
        icon.image = Theme.symbol(symbol, size: 17)
        let content = NSStackView(views: [icon, caption])
        content.orientation = .vertical
        content.alignment = .centerX
        content.spacing = 4
        content.translatesAutoresizingMaskIntoConstraints = false
        addSubview(content)
        NSLayoutConstraint.activate([
            heightAnchor.constraint(equalToConstant: 62),
            icon.heightAnchor.constraint(equalToConstant: 21),
            content.centerXAnchor.constraint(equalTo: centerXAnchor),
            content.centerYAnchor.constraint(equalTo: centerYAnchor),
        ])
        wantsLayer = true
        layer?.cornerRadius = 15
        layer?.cornerCurve = .continuous
        setAccessibilityLabel(title)
        updateStyle()
    }
    required init?(coder: NSCoder) { fatalError() }

    override func hitTest(_ point: NSPoint) -> NSView? {
        super.hitTest(point) == nil ? nil : self
    }

    override func viewDidChangeEffectiveAppearance() {
        super.viewDidChangeEffectiveAppearance()
        updateStyle()
    }

    override func highlight(_ flag: Bool) {
        super.highlight(flag)
        alphaValue = flag ? 0.65 : 1
    }

    private func updateStyle() {
        let fill = NSColor.white.withAlphaComponent(Theme.isDark(self) ? 0.09 : 0.85)
        layer?.backgroundColor = isToggled ? NSColor.controlAccentColor.cgColor : fill.cgColor
        icon.contentTintColor = isToggled ? .white : .labelColor
        caption.textColor = isToggled ? .white : .labelColor
    }
}

// MARK: - Status popover

@MainActor
final class StatusPopoverController: NSViewController {
    private let stack = PanelStack()
    private let uptime = Theme.label("", size: 12, color: .secondaryLabelColor)
    private let percent = Theme.number(34, weight: .bold)
    private let powerState = Theme.label("", weight: .semibold)
    private let power = Theme.number(22)
    private let batteryLevel = BatteryLevel()
    private let source = Theme.label("", size: 12, color: .secondaryLabelColor)
    private let batteryTemp = Theme.label("", size: 12, color: .secondaryLabelColor)
    private let health = Theme.label("", size: 12, color: .secondaryLabelColor)
    private let cpu = Reading("处理器", symbol: "cpu")
    private let body = Reading("机身", symbol: "thermometer.medium")
    private let brightness = Reading("亮度", symbol: "sun.max")
    private lazy var overview = makeOverview()

    private let refreshRate = Theme.number(17)
    private let refreshSelector = RefreshSelector()
    private let dailySeg = NSSegmentedControl(labels: ["90 Hz", "120 Hz"], trackingMode: .selectOne, target: nil, action: nil)
    private let idleDrop = NSSwitch()
    private lazy var autoSubRow = makeAutoOptions()
    private let refreshConfigPath = "/Users/Shared/elden-refresh.json"

    private let chargeSeg = NSSegmentedControl(labels: ["标准", "80%", "40–60%", "旁路"], trackingMode: .selectOne, target: nil, action: nil)
    private let torchSeg = NSSegmentedControl(labels: ["关", "低", "中", "高"], trackingMode: .selectOne, target: nil, action: nil)
    private lazy var chargeRow = controlRow("充电保护", symbol: "battery.75percent", control: chargeSeg,
                                            action: #selector(chargeModeChanged(_:)))
    private lazy var torchRow = controlRow("手电筒", symbol: "flashlight.on.fill", control: torchSeg,
                                           action: #selector(torchLevelChanged(_:)))
    private lazy var controls = PanelSection(rows: [chargeRow, torchRow])

    private let lockOnSleepTile = ShortcutButton("熄屏上锁", symbol: "moon.fill", toggle: true)
    private let rotLockTile = ShortcutButton("方向锁定", symbol: "lock.rotation", toggle: true)
    private let caffeinateTile = ShortcutButton("保持常亮", symbol: "sun.max", toggle: true)
    private var caffeinateProc: Process?

    override func loadView() {
        let root = NSVisualEffectView()
        root.material = .popover
        root.blendingMode = .behindWindow
        root.state = .active
        stack.orientation = .vertical
        stack.alignment = .leading
        stack.spacing = 10
        stack.edgeInsets = NSEdgeInsets(top: 10, left: 14, bottom: 14, right: 14)
        stack.translatesAutoresizingMaskIntoConstraints = false
        root.addSubview(stack)
        NSLayoutConstraint.activate([
            stack.topAnchor.constraint(equalTo: root.topAnchor),
            stack.leadingAnchor.constraint(equalTo: root.leadingAnchor),
            stack.trailingAnchor.constraint(equalTo: root.trailingAnchor),
            stack.widthAnchor.constraint(equalToConstant: 390),
        ])
        for section in [makeHeader(), overview, makeRefreshSection(), controls, makeShortcuts()] {
            stack.addArrangedSubview(section)
            section.widthAnchor.constraint(equalTo: root.widthAnchor, constant: -28).isActive = true
        }
        view = root
        resizePanel()
    }

    private func makeHeader() -> NSStackView {
        let title = Theme.label("Legion Y700", size: 16, weight: .semibold)
        let time = Theme.row([Theme.label("已运行", size: 12, color: .secondaryLabelColor), uptime], spacing: 4)
        let more = NSButton(title: "", target: self, action: #selector(showMenu(_:)))
        more.image = Theme.symbol("ellipsis.circle", size: 18)
        more.isBordered = false
        more.setAccessibilityLabel("更多")
        more.widthAnchor.constraint(equalToConstant: 32).isActive = true
        more.heightAnchor.constraint(equalToConstant: 32).isActive = true
        let row = Theme.row([Theme.icon("ipad.landscape", size: 18), title, Theme.spacer(), time, more], spacing: 9)
        row.edgeInsets = NSEdgeInsets(top: 0, left: 5, bottom: 0, right: 0)
        return row
    }

    @objc private func showMenu(_ sender: NSButton) {
        let menu = NSMenu()
        menu.addItem(withTitle: "系统设置…", action: #selector(openSettings), keyEquivalent: "").target = self
        menu.addItem(.separator())
        menu.addItem(withTitle: "退出 EldenStatus", action: #selector(quitApp), keyEquivalent: "").target = self
        menu.popUp(positioning: nil, at: NSPoint(x: sender.bounds.maxX - menu.size.width, y: sender.bounds.maxY), in: sender)
    }

    private func makeOverview() -> PanelSection {
        let headline = Theme.row([percent, powerState, Theme.spacer(), power], spacing: 10)
        source.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        let detail = Theme.row([source, Theme.spacer(), batteryTemp, health], spacing: 10)
        let readings = Theme.row([cpu, body, brightness])
        readings.distribution = .fillEqually
        let divider = NSBox()
        divider.boxType = .separator
        return PanelSection(rows: [headline, batteryLevel, detail, divider, readings])
    }

    private func makeRefreshSection() -> PanelSection {
        let title = Theme.label("刷新率", size: 14, weight: .semibold)
        refreshRate.alignment = .right
        refreshRate.stringValue = "165 Hz"
        let rateWidth = refreshRate.intrinsicContentSize.width
        refreshRate.widthAnchor.constraint(equalToConstant: rateWidth).isActive = true
        let header = Theme.row([Theme.icon("display"), title, Theme.spacer(), refreshRate])
        refreshSelector.target = self
        refreshSelector.action = #selector(changeRefreshMode(_:))
        return PanelSection(rows: [header, refreshSelector, autoSubRow])
    }

    private func makeAutoOptions() -> NSStackView {
        dailySeg.segmentStyle = .rounded
        dailySeg.controlSize = .regular
        dailySeg.target = self
        dailySeg.action = #selector(refreshAutoOptionChanged(_:))
        dailySeg.setAccessibilityLabel("日常刷新率")
        idleDrop.target = self
        idleDrop.action = #selector(refreshAutoOptionChanged(_:))
        idleDrop.setAccessibilityLabel("静置时降至 60 Hz")
        let daily = Theme.label("日常", size: 12, color: .secondaryLabelColor)
        let idle = Theme.label("静置降至 60 Hz", size: 12, color: .secondaryLabelColor)
        return Theme.row([daily, dailySeg, Theme.spacer(), idle, idleDrop], spacing: 7)
    }

    private func controlRow(_ title: String, symbol: String, control: NSSegmentedControl, action: Selector) -> NSStackView {
        let icon = Theme.icon(symbol)
        icon.widthAnchor.constraint(equalToConstant: 21).isActive = true
        control.controlSize = .large
        control.font = .systemFont(ofSize: 12, weight: .medium)
        control.segmentStyle = .rounded
        control.segmentDistribution = .fillEqually
        control.widthAnchor.constraint(equalToConstant: 238).isActive = true
        control.setAccessibilityLabel(title)
        control.target = self
        control.action = action
        return Theme.row([icon, Theme.label(title), Theme.spacer(), control])
    }

    private func makeShortcuts() -> NSStackView {
        let keyboard = ShortcutButton("触控键盘", symbol: "keyboard")
        let lock = ShortcutButton("立即锁屏", symbol: "lock.fill")
        keyboard.action = #selector(toggleKeyboard)
        rotLockTile.action = #selector(toggleRotationLock)
        caffeinateTile.action = #selector(toggleCaffeinate)
        lockOnSleepTile.action = #selector(toggleLockOnSleep)
        lock.action = #selector(lockScreenNow)
        let buttons = [keyboard, rotLockTile, caffeinateTile, lockOnSleepTile, lock]
        for button in buttons { button.target = self }
        let row = Theme.row(buttons, spacing: 7)
        row.alignment = .top
        row.distribution = .fillEqually
        return row
    }

    private func resizePanel() {
        stack.layoutSubtreeIfNeeded()
        let size = stack.fittingSize
        if preferredContentSize != size {
            preferredContentSize = size
            if view.window == nil { view.setFrameSize(size) }
        }
    }

    // MARK: - Refresh Config Persistence (non-atomic write for sticky /Users/Shared)

    private func loadRefreshConfigDict() -> [String: Any] {
        if let data = try? Data(contentsOf: URL(fileURLWithPath: refreshConfigPath)),
           let dict = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
            return dict
        }
        return [
            "mode": "auto",
            "daily_hz": 120,
            "idle_drop": true,
            "idle_sec": 4.0,
            "game_hz": 165,
            "low_power_hz": 60,
            "game_apps": [
                "steam", "moonlight", "dolphin", "ppsspp", "retroarch", "pcsx2",
                "crossover", "whisky", "minecraft", "genshin", "starrail", "wuthering",
                "ryujinx", "citra", "openemu", "geforcenow", "parsec", "chiaki", "rpcs3",
                "xcode", "blender", "unity"
            ]
        ]
    }

    private func saveRefreshConfigDict(_ dict: [String: Any]) {
        if let data = try? JSONSerialization.data(withJSONObject: dict, options: [.prettyPrinted, .sortedKeys]) {
            // Non-atomic direct write avoids sticky /Users/Shared rename EPERM (Pitfall #29)
            try? data.write(to: URL(fileURLWithPath: refreshConfigPath))
            chmod(refreshConfigPath, 0o666)
        }
    }

    private func syncRefreshControlsFromDisk() {
        let dict = loadRefreshConfigDict()
        let mode = (dict["mode"] as? String) ?? "auto"
        refreshSelector.selectedSegment = RefreshSelector.modes.firstIndex(of: mode) ?? 0
        let daily = (dict["daily_hz"] as? Int) ?? 120
        dailySeg.selectedSegment = (daily == 90) ? 0 : 1
        let dropWhenIdle = (dict["idle_drop"] as? Bool) ?? true
        idleDrop.state = dropWhenIdle ? .on : .off
        autoSubRow.isHidden = refreshSelector.selectedSegment != 0
    }

    @objc private func changeRefreshMode(_ sender: RefreshSelector) {
        guard RefreshSelector.modes.indices.contains(sender.selectedSegment) else { return }
        let mode = RefreshSelector.modes[sender.selectedSegment]
        NSHapticFeedbackManager.defaultPerformer.perform(.alignment, performanceTime: .now)
        var dict = loadRefreshConfigDict()
        dict["mode"] = mode
        saveRefreshConfigDict(dict)
        autoSubRow.isHidden = (mode != "auto")
        resizePanel()
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { [weak self] in
            self?.update(with: EldenSnapshot.collect())
        }
    }

    @objc private func refreshAutoOptionChanged(_ sender: Any?) {
        var dict = loadRefreshConfigDict()
        dict["daily_hz"] = (dailySeg.selectedSegment == 0) ? 90 : 120
        dict["idle_drop"] = (idleDrop.state == .on)
        saveRefreshConfigDict(dict)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { [weak self] in
            self?.update(with: EldenSnapshot.collect())
        }
    }

    // MARK: - Snapshot UI Update

    func update(with s: EldenSnapshot) {
        loadViewIfNeeded()

        uptime.stringValue = s.uptimeStr
        percent.stringValue = "\(s.percent)%"
        powerState.stringValue = s.powerState
        power.stringValue = String(format: "%.1f W", s.activeDisplayPowerW)
        let tint: NSColor = s.isCharging
            ? NSColor(srgbRed: 0, green: 0.72, blue: 0.5, alpha: 1)
            : (s.percent <= 20 ? .systemOrange : .systemTeal)
        overview.tint = tint
        batteryLevel.tint = tint
        batteryLevel.percent = s.percent
        source.stringValue = s.portStatus
        source.toolTip = s.usbDevices.isEmpty ? nil : s.usbDevices.joined(separator: "\n")
        batteryTemp.stringValue = s.batteryTempC > 1 ? String(format: "电池 %.0f°C", s.batteryTempC) : ""
        health.stringValue = s.batteryHealthPct > 0 ? "健康度 \(s.batteryHealthPct)%" : ""

        let cpuWarning: NSColor? = s.cpuTempC >= 80 ? .systemRed : (s.cpuTempC >= 65 ? .systemOrange : nil)
        let bodyWarning: NSColor? = s.skinTempC >= 44 ? .systemRed : (s.skinTempC >= 39 ? .systemOrange : nil)
        cpu.update(s.cpuTempC > 0 ? String(format: "%.0f°C", s.cpuTempC) : "—", warning: cpuWarning)
        body.update(s.skinTempC > 0 ? String(format: "%.1f°C", s.skinTempC) : "—", warning: bodyWarning)
        brightness.update(String(format: "%.0f nit", s.brightnessNits))

        refreshRate.stringValue = "\(s.refreshHz) Hz"
        refreshRate.toolTip = s.refreshReason.isEmpty ? nil : s.refreshReason
        syncRefreshControlsFromDisk()

        controls.isHidden = !s.chargeCtrlEnabled && !s.torchAvailable
        chargeRow.isHidden = !s.chargeCtrlEnabled
        if s.chargeCtrlEnabled {
            // Segment order: 0=Stock(0), 1=Limit80(2), 2=Window4060(3), 3=Bypass(1)
            let segIdx: Int = (s.chargeModeCode == 2) ? 1 : (s.chargeModeCode == 3 ? 2 : (s.chargeModeCode == 1 ? 3 : 0))
            chargeSeg.selectedSegment = segIdx
        }
        torchRow.isHidden = !s.torchAvailable
        if s.torchAvailable {
            let tIdx: Int = (!s.torchLit || s.torchMa <= 0) ? 0 : (s.torchMa <= 140 ? 1 : (s.torchMa <= 320 ? 2 : 3))
            torchSeg.selectedSegment = tIdx
        }
        lockOnSleepTile.isToggled = EldenLockManager.shared.isLockOnSleepEnabled()
        rotLockTile.isToggled = isRotationLocked()
        caffeinateTile.isToggled = (caffeinateProc?.isRunning == true)
        resizePanel()
    }

    // MARK: - Actions

    @objc private func chargeModeChanged(_ sender: NSSegmentedControl) {
        // Segment order: 0=Stock(0), 1=Limit80(2), 2=Window4060(3), 3=Bypass(1)
        let modeMap = [0, 2, 3, 1]
        let idx = max(0, min(modeMap.count - 1, sender.selectedSegment))
        let modeCode = modeMap[idx]
        IOKitReader.setProperty(ofClass: "ErhaiPower", key: "elden-charge-mode", value: NSNumber(value: modeCode))
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { [weak self] in
            self?.update(with: EldenSnapshot.collect())
        }
    }

    @objc private func torchLevelChanged(_ sender: NSSegmentedControl) {
        // TB322FC 2-channel 0x09 safe cap is 500 mA total: Off(0), Low(80 mA), Med(220 mA), High(450 mA)
        let maMap = [0, 80, 220, 450]
        let idx = max(0, min(maMap.count - 1, sender.selectedSegment))
        IOKitReader.setProperty(ofClass: "Sm8750Torch", key: "sm8750-torch-set", value: NSNumber(value: maMap[idx]))
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { [weak self] in
            self?.update(with: EldenSnapshot.collect())
        }
    }

    @objc private func toggleLockOnSleep() {
        let next = !EldenLockManager.shared.isLockOnSleepEnabled()
        EldenLockManager.shared.setLockOnSleepEnabled(next)
        EldenLockManager.shared.primeCacheAsync()
        update(with: EldenSnapshot.collect())
    }

    @objc private func lockScreenNow() {
        view.window?.performClose(nil)
        EldenLockManager.shared.lockScreenNow()
    }

    @objc private func toggleKeyboard() {
        let running = NSRunningApplication.runningApplications(withBundleIdentifier: "org.elden.EldenKeyboard")
        if running.isEmpty {
            let url = URL(fileURLWithPath: "/Applications/EldenKeyboard.app")
            NSWorkspace.shared.openApplication(at: url, configuration: NSWorkspace.OpenConfiguration())
        } else {
            DistributedNotificationCenter.default().postNotificationName(
                NSNotification.Name("org.elden.EldenKeyboard.toggle"), object: nil)
        }
    }

    private func isRotationLocked() -> Bool {
        CFPreferencesAppSynchronize("org.erhai.sm8750-rotated" as CFString)
        return CFPreferencesGetAppBooleanValue("Locked" as CFString, "org.erhai.sm8750-rotated" as CFString, nil)
    }

    @objc private func toggleRotationLock() {
        let next = !isRotationLocked()
        CFPreferencesSetAppValue("Locked" as CFString, next as CFBoolean, "org.erhai.sm8750-rotated" as CFString)
        CFPreferencesAppSynchronize("org.erhai.sm8750-rotated" as CFString)
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/notifyutil")
        p.arguments = ["-p", "org.erhai.sm8750-rotated.prefs"]
        try? p.run()
        update(with: EldenSnapshot.collect())
    }

    @objc private func toggleCaffeinate() {
        if let proc = caffeinateProc, proc.isRunning {
            proc.terminate()
            caffeinateProc = nil
        } else {
            let p = Process()
            p.executableURL = URL(fileURLWithPath: "/usr/bin/caffeinate")
            p.arguments = ["-dimsu"]
            try? p.run()
            caffeinateProc = p
        }
        update(with: EldenSnapshot.collect())
    }

    @objc private func openSettings() {
        view.window?.performClose(nil)
        NSWorkspace.shared.open(URL(fileURLWithPath: "/System/Applications/System Settings.app"))
    }

    @objc private func quitApp() {
        caffeinateProc?.terminate()
        NSApp.terminate(nil)
    }
}

// MARK: - EldenUnlock Safe Lock Manager (Plan A: Lock-First -> Smooth Sleep + Bug-Fixed Fallback)
//
// Invariants (TB322FC / macOS 27.3):
// 1. NEVER invoke SACSwitchToLoginWindow() while WindowServer is mid display-sleep fade
//    (screensDidSleep / willSleep / macOS T+6.15 s LWScreenLock preheat). Doing so either
//    traps WindowServer's layer=2147483646 black sleep shield on the desktop or freezes
//    FUSServer mid-switch into s2idle (waking to desktop for ~9 s before jumping to lockscreen).
// 2. Power-key press (Plan A): elden-powerkey-sleep holds Sm8750Policy kIOPMSleepNow via a
//    5 s kernel watchdog and posts Darwin "org.elden.powerkey.prelock". We immediately invoke
//    SACSwitchToLoginWindow() while awake so macOS smoothly transitions to the Liquid Glass
//    EldenUnlock lockscreen, then write "OFFCONSOLE <seq>" inside sessionDidResignActiveNotification
//    (exact FUSServer sessionWentOffConsole completion) so kernel proceeds cleanly into s2idle state=3.
// 3. Fallback (non-power-key idle sleep): tracks both screensDidSleep & willSleep and NEVER lets
//    macOS's com.apple.screenIsUnlocked preheat teardown wipe pendingLockAfterSleep.

@MainActor
final class EldenLockManager: NSObject {
    static let shared = EldenLockManager()

    private static let flagPath = "/Users/Shared/elden-lock-on-sleep"
    private static let reqPath = "/Users/Shared/elden-powerkey-req"
    private static let ackPath = "/Users/Shared/elden-powerkey-ack"
    private nonisolated static let sockPath = "/var/run/org.elden.unlock.sock"
    private static let notifyPrelock = "org.elden.powerkey.prelock"
    private static let notifyCancel = "org.elden.powerkey.cancel"

    private typealias SACVoidFn = @convention(c) () -> Void
    private static let loginHandle: UnsafeMutableRawPointer? =
        dlopen("/System/Library/PrivateFrameworks/login.framework/Versions/A/login", RTLD_LAZY)
    private static let sacSwitchToLoginWindowFn: SACVoidFn? = {
        guard let h = loginHandle, let ptr = dlsym(h, "SACSwitchToLoginWindow") else { return nil }
        return unsafeBitCast(ptr, to: SACVoidFn.self)
    }()
    private static let sacLockScreenImmediateFn: SACVoidFn? = {
        guard let h = loginHandle, let ptr = dlsym(h, "SACLockScreenImmediate") else { return nil }
        return unsafeBitCast(ptr, to: SACVoidFn.self)
    }()

    private var cachedAuthDBEnabled: Bool?
    private var switchedForCurrentLock = false
    private var pendingLockAfterSleep = false
    private var isDisplaySleeping = false
    private var prelockInFlight = false
    private var activePrelockSeq: UInt64 = 0

    // Lightweight translucent Liquid Glass HUD pill ("🔒 正在锁屏…") for instant tactile feedback
    private var hudWindow: NSWindow?
    private var hudTimeoutWork: DispatchWorkItem?

    private var prelockNotifyToken: Int32 = NOTIFY_TOKEN_INVALID
    private var cancelNotifyToken: Int32 = NOTIFY_TOKEN_INVALID
    private var lockKeyMonitor: Any?
    private var workspaceObservers: [NSObjectProtocol] = []

    func start() {
        primeCacheAsync()

        let wsnc = NSWorkspace.shared.notificationCenter
        workspaceObservers.append(
            wsnc.addObserver(forName: NSWorkspace.screensDidSleepNotification, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor in self?.handleSleepBegan() }
            }
        )
        workspaceObservers.append(
            wsnc.addObserver(forName: NSWorkspace.willSleepNotification, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor in self?.handleSleepBegan() }
            }
        )
        workspaceObservers.append(
            wsnc.addObserver(forName: NSWorkspace.screensDidWakeNotification, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor in self?.handleWakeCompleted() }
            }
        )
        workspaceObservers.append(
            wsnc.addObserver(forName: NSWorkspace.didWakeNotification, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor in self?.handleWakeCompleted() }
            }
        )
        workspaceObservers.append(
            wsnc.addObserver(forName: NSWorkspace.sessionDidResignActiveNotification, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor in
                    guard let self else { return }
                    // Desktop has cleanly moved off-console to UID 0 lockscreen (FUSServer sessionWentOffConsole):
                    // immediately signal elden-powerkey-sleep to proceed with kIOPMSleepNow, and dismiss the
                    // full-screen blur overlay 250 ms later in the background so UID 501 never flickers sharp
                    // on the final compositing frame yet is 100% crisp upon next unlock.
                    if self.activePrelockSeq != 0 {
                        Self.writeSharedState(Self.ackPath, "OFFCONSOLE \(self.activePrelockSeq)\n")
                        self.activePrelockSeq = 0
                    }
                    self.prelockInFlight = false
                    self.pendingLockAfterSleep = false
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { [weak self] in
                        self?.dismissLockingHud(animated: false)
                    }
                }
            }
        )
        workspaceObservers.append(
            wsnc.addObserver(forName: NSWorkspace.sessionDidBecomeActiveNotification, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor in
                    self?.dismissLockingHud(animated: false)
                    self?.resetAllStateOnSessionReturn()
                    self?.primeCacheAsync()
                }
            }
        )

        var tok1: Int32 = NOTIFY_TOKEN_INVALID
        if notify_register_dispatch(Self.notifyPrelock, &tok1, DispatchQueue.main, { [weak self] _ in
            Task { @MainActor in self?.handlePowerKeyPrelock() }
        }) == NOTIFY_STATUS_OK {
            prelockNotifyToken = tok1
        }

        var tok2: Int32 = NOTIFY_TOKEN_INVALID
        if notify_register_dispatch(Self.notifyCancel, &tok2, DispatchQueue.main, { [weak self] _ in
            Task { @MainActor in self?.handlePowerKeyCancel() }
        }) == NOTIFY_STATUS_OK {
            cancelNotifyToken = tok2
        }

        let dnc = DistributedNotificationCenter.default()
        dnc.addObserver(
            self,
            selector: #selector(handleScreenIsLocked(_:)),
            name: Notification.Name("com.apple.screenIsLocked"),
            object: nil,
            suspensionBehavior: .deliverImmediately
        )
        dnc.addObserver(
            self,
            selector: #selector(handleScreenIsUnlocked(_:)),
            name: Notification.Name("com.apple.screenIsUnlocked"),
            object: nil,
            suspensionBehavior: .deliverImmediately
        )

        lockKeyMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.keyDown]) { [weak self] ev in
            let flags = ev.modifierFlags.intersection(.deviceIndependentFlagsMask)
            if ev.keyCode == 12 && flags == [.control, .command] {
                Task { @MainActor in
                    _ = self?.switchToLockScreen(allowNativeFallback: false)
                }
            }
        }
    }

    func stop() {
        dismissLockingHud(animated: false)
        if prelockNotifyToken != NOTIFY_TOKEN_INVALID {
            notify_cancel(prelockNotifyToken)
            prelockNotifyToken = NOTIFY_TOKEN_INVALID
        }
        if cancelNotifyToken != NOTIFY_TOKEN_INVALID {
            notify_cancel(cancelNotifyToken)
            cancelNotifyToken = NOTIFY_TOKEN_INVALID
        }
        DistributedNotificationCenter.default().removeObserver(self)
        let wsnc = NSWorkspace.shared.notificationCenter
        for obs in workspaceObservers { wsnc.removeObserver(obs) }
        workspaceObservers.removeAll()
        if let mon = lockKeyMonitor {
            NSEvent.removeMonitor(mon)
            lockKeyMonitor = nil
        }
    }

    func isLockOnSleepEnabled() -> Bool {
        guard let str = try? String(contentsOfFile: Self.flagPath, encoding: .utf8) else {
            return false
        }
        return str.trimmingCharacters(in: .whitespacesAndNewlines) == "1"
    }

    func setLockOnSleepEnabled(_ on: Bool) {
        let payload = on ? "1\n" : "0\n"
        // Non-atomic POSIX write avoids root-owned sticky /Users/Shared rename EPERM (Pitfall #29)
        let fd = open(Self.flagPath, O_WRONLY | O_CREAT | O_TRUNC, 0o666)
        if fd >= 0 {
            _ = payload.withCString { ptr in write(fd, ptr, strlen(ptr)) }
            close(fd)
            chmod(Self.flagPath, 0o666)
        }
    }

    func primeCacheAsync() {
        _ = Self.sacSwitchToLoginWindowFn
        DispatchQueue.global(qos: .utility).async {
            let enabled = Self.queryAuthDBEnabledSync()
            Task { @MainActor in
                if let enabled {
                    self.cachedAuthDBEnabled = enabled
                }
            }
        }
    }

    func lockScreenNow() {
        _ = switchToLockScreen(allowNativeFallback: true)
    }

    private static func isSessionOnConsole() -> Bool {
        guard let dict = CGSessionCopyCurrentDictionary() as? [String: Any],
              let onConsole = dict[kCGSessionOnConsoleKey as String] as? Bool else {
            return true
        }
        return onConsole
    }

    private nonisolated static func queryAuthDBEnabledSync() -> Bool? {
        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        if fd < 0 { return nil }
        defer { Darwin.close(fd) }

        var one: Int32 = 1
        Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: 1, tv_usec: 0)
        Darwin.setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        Darwin.setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = sockPath.utf8CString
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        guard pathBytes.count <= maxLen else { return nil }
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: maxLen) { dst in
                for i in 0..<pathBytes.count { dst[i] = pathBytes[i] }
            }
        }
        let rc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if rc != 0 { return nil }

        let req = Array("{\"cmd\":\"status\"}\n".utf8)
        let written = req.withUnsafeBytes { raw in
            Darwin.write(fd, raw.baseAddress!, req.count)
        }
        if written != req.count { return nil }

        var data = Data()
        var buf = [UInt8](repeating: 0, count: 2048)
        while true {
            let n = Darwin.read(fd, &buf, buf.count)
            if n <= 0 { break }
            data.append(buf, count: n)
            if buf[0..<n].contains(UInt8(ascii: "\n")) || data.count > 8192 { break }
        }
        guard !data.isEmpty,
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              let enabled = obj["authdbEnabled"] as? Bool else {
            return nil
        }
        return enabled
    }

    private func resetAllStateOnSessionReturn() {
        switchedForCurrentLock = false
        pendingLockAfterSleep = false
        isDisplaySleeping = false
        prelockInFlight = false
        activePrelockSeq = 0
    }

    private func resolveAuthDBEnabled() -> Bool {
        if let cached = cachedAuthDBEnabled {
            return cached
        }
        let probed = Self.queryAuthDBEnabledSync() ?? false
        cachedAuthDBEnabled = probed
        return probed
    }

    @discardableResult
    private func switchToLockScreen(allowNativeFallback: Bool) -> Bool {
        guard Self.isSessionOnConsole() else { return false }
        let authdbEnabled = resolveAuthDBEnabled()
        if authdbEnabled {
            guard !switchedForCurrentLock else { return false }
            switchedForCurrentLock = true
            pendingLockAfterSleep = false
            Self.sacSwitchToLoginWindowFn?()
            return true
        }
        if allowNativeFallback {
            Self.sacLockScreenImmediateFn?()
            return true
        }
        return false
    }

    private static func writeSharedState(_ path: String, _ text: String) {
        // Non-atomic POSIX write avoids sticky /Users/Shared rename EPERM (Pitfall #29).
        let fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0o666)
        if fd >= 0 {
            _ = text.withCString { ptr in write(fd, ptr, strlen(ptr)) }
            close(fd)
            chmod(path, 0o666)
        }
    }

    private func showLockingHud() {
        hudTimeoutWork?.cancel()
        hudTimeoutWork = nil
        dismissLockingHud(animated: false)

        let frame: NSRect
        if let union = NSScreen.screens.map(\.frame).reduce(nil as NSRect?, { acc, r in
            acc.map { $0.union(r) } ?? r
        }), union.width > 1, union.height > 1 {
            frame = union
        } else {
            frame = NSScreen.main?.frame ?? NSRect(x: 0, y: 0, width: 1520, height: 952)
        }

        let panel = NSWindow(contentRect: frame, styleMask: [.borderless], backing: .buffered, defer: false)
        panel.backgroundColor = .clear
        panel.isOpaque = false
        panel.hasShadow = false
        panel.isReleasedWhenClosed = false
        panel.ignoresMouseEvents = true
        panel.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.statusWindow)) + 50)
        panel.collectionBehavior = [.canJoinAllSpaces, .stationary, .fullScreenAuxiliary, .ignoresCycle]

        // Full-screen progressive frosted-glass blur (blends seamlessly into Liquid Glass lockscreen)
        let blur = NSVisualEffectView(frame: NSRect(origin: .zero, size: frame.size))
        blur.material = .fullScreenUI
        blur.blendingMode = .behindWindow
        blur.state = .active
        blur.autoresizingMask = [.width, .height]

        // Soft progressive dim veil that deepens smoothly toward lockscreen & sleep black
        let dimView = NSView(frame: NSRect(origin: .zero, size: frame.size))
        dimView.wantsLayer = true
        dimView.layer?.backgroundColor = NSColor.black.cgColor
        dimView.alphaValue = 0.0
        dimView.autoresizingMask = [.width, .height]
        blur.addSubview(dimView)

        // Centered floating Liquid Glass capsule ("🔒 正在锁屏…")
        let pillW: CGFloat = 176
        let pillH: CGFloat = 46
        let pill = NSVisualEffectView(frame: NSRect(x: 0, y: 0, width: pillW, height: pillH))
        pill.material = .hudWindow
        pill.blendingMode = .withinWindow
        pill.state = .active
        pill.wantsLayer = true
        pill.layer?.cornerRadius = pillH / 2
        pill.layer?.cornerCurve = .continuous
        pill.layer?.masksToBounds = true
        pill.layer?.borderWidth = 0.75
        pill.layer?.borderColor = NSColor.white.withAlphaComponent(0.24).cgColor
        pill.translatesAutoresizingMaskIntoConstraints = false

        let iv = NSImageView()
        iv.image = Theme.symbol("lock.fill", size: 14, weight: .semibold)
        iv.contentTintColor = .white
        iv.translatesAutoresizingMaskIntoConstraints = false

        let lbl = NSTextField(labelWithString: "正在锁屏…")
        lbl.font = .systemFont(ofSize: 13.5, weight: .semibold)
        lbl.textColor = .white
        lbl.translatesAutoresizingMaskIntoConstraints = false

        let row = NSStackView(views: [iv, lbl])
        row.orientation = .horizontal
        row.alignment = .centerY
        row.spacing = 8
        row.translatesAutoresizingMaskIntoConstraints = false
        pill.addSubview(row)
        blur.addSubview(pill)

        NSLayoutConstraint.activate([
            pill.centerXAnchor.constraint(equalTo: blur.centerXAnchor),
            pill.centerYAnchor.constraint(equalTo: blur.centerYAnchor),
            pill.widthAnchor.constraint(equalToConstant: pillW),
            pill.heightAnchor.constraint(equalToConstant: pillH),
            row.centerXAnchor.constraint(equalTo: pill.centerXAnchor),
            row.centerYAnchor.constraint(equalTo: pill.centerYAnchor),
        ])

        panel.contentView = blur
        hudWindow = panel

        // Stage 1 (0 -> 0.42 s): smooth ease-out full-screen frosted blur bloom
        panel.alphaValue = 0.0
        panel.orderFrontRegardless()
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.42
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            panel.animator().alphaValue = 1.0
        }
        // Stage 2 (0.25 -> 1.85 s): gradual velvet dim deepening smoothly toward lockscreen & sleep black
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { [weak panel, weak dimView] in
            guard panel != nil, let dimView else { return }
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 1.6
                ctx.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                dimView.animator().alphaValue = 0.55
            }
        }
        CATransaction.flush()

        let timeout = DispatchWorkItem { [weak self] in
            Task { @MainActor in
                self?.dismissLockingHud(animated: true)
                self?.prelockInFlight = false
                self?.activePrelockSeq = 0
            }
        }
        hudTimeoutWork = timeout
        DispatchQueue.main.asyncAfter(deadline: .now() + 5.2, execute: timeout)
    }

    private func dismissLockingHud(animated: Bool = false) {
        hudTimeoutWork?.cancel()
        hudTimeoutWork = nil
        guard let w = hudWindow else { return }
        hudWindow = nil
        if animated {
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = 0.18
                ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                w.animator().alphaValue = 0.0
            }, completionHandler: {
                Task { @MainActor in
                    w.orderOut(nil)
                    w.close()
                }
            })
        } else {
            w.orderOut(nil)
            w.close()
        }
    }

    private func handlePowerKeyPrelock() {
        let seqStr = (try? String(contentsOfFile: Self.reqPath, encoding: .utf8))?
            .trimmingCharacters(in: .whitespacesAndNewlines) ?? "0"
        let seq = UInt64(seqStr) ?? 0

        guard isLockOnSleepEnabled(), Self.isSessionOnConsole(), !switchedForCurrentLock else { return }
        guard resolveAuthDBEnabled() else { return }

        // Acknowledge immediately so elden-powerkey-sleep does NOT spawn a duplicate elden-unlock-ctl.
        if seq != 0 {
            activePrelockSeq = seq
            Self.writeSharedState(Self.ackPath, "PRELOCK \(seq)\n")
        }

        prelockInFlight = true
        pendingLockAfterSleep = false
        showLockingHud()
        _ = switchToLockScreen(allowNativeFallback: false)
    }

    private func handlePowerKeyCancel() {
        dismissLockingHud(animated: true)
        prelockInFlight = false
        activePrelockSeq = 0
    }

    private func handleSleepBegan() {
        isDisplaySleeping = true
        // Only arm wake-fallback for non-power-key sleeps (e.g. idle display sleep) when still on desktop.
        guard isLockOnSleepEnabled(), Self.isSessionOnConsole(), !switchedForCurrentLock, !prelockInFlight else { return }
        pendingLockAfterSleep = true
        primeCacheAsync()
    }

    private func handleWakeCompleted() {
        dismissLockingHud(animated: false)
        isDisplaySleeping = false
        prelockInFlight = false
        guard pendingLockAfterSleep else { return }
        pendingLockAfterSleep = false
        guard isLockOnSleepEnabled(), Self.isSessionOnConsole(), !switchedForCurrentLock else { return }
        // Brief 150 ms settle guarantees WindowServer has removed its layer=2147483646 sleep shield.
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) { [weak self] in
            guard let self, !self.isDisplaySleeping else { return }
            _ = self.switchToLockScreen(allowNativeFallback: false)
        }
    }

    @objc private func handleScreenIsLocked(_ note: Notification) {
        // CRITICAL (macOS 27.3 ARM): loginwindow always broadcasts com.apple.screenIsLocked ~6.15 s
        // into display-sleep even when sysadminctl -screenLock is off. NEVER invoke SACSwitchToLoginWindow()
        // during sleep transition (causes mid-s2idle frozen FUS switch or stuck black shield).
        guard !isDisplaySleeping, !prelockInFlight, Self.isSessionOnConsole() else { return }
        _ = switchToLockScreen(allowNativeFallback: false)
    }

    @objc private func handleScreenIsUnlocked(_ note: Notification) {
        // NEVER clear pendingLockAfterSleep here! On wake from s2idle, macOS tears down its preheated
        // screen-lock shield and emits com.apple.screenIsUnlocked right before/during screensDidWake.
        if !isDisplaySleeping && !prelockInFlight && Self.isSessionOnConsole() {
            switchedForCurrentLock = false
        }
    }
}

// MARK: - Application Delegate

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    private var statusItem: NSStatusItem!
    private let popover = NSPopover()
    private let panelVC = StatusPopoverController()
    private var timer: Timer?
    private var eventMonitor: Any?

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.accessory)
        EldenLockManager.shared.start()

        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        if let btn = statusItem.button {
            btn.imagePosition = .imageLeading
            btn.font = .monospacedDigitSystemFont(ofSize: 12, weight: .medium)
            // The popover follows the status button, so size it once for the widest reading.
            btn.image = Theme.symbol("battery.100percent", size: 12, weight: .medium)
            btn.title = " 100% · +100.0W · 165Hz"
            statusItem.length = ceil(btn.intrinsicContentSize.width)
            btn.target = self
            btn.action = #selector(togglePopover(_:))
        }

        popover.contentViewController = panelVC
        popover.behavior = .transient
        popover.animates = true

        DistributedNotificationCenter.default().addObserver(
            self, selector: #selector(togglePopover(_:)),
            name: NSNotification.Name("org.elden.EldenStatus.toggle"), object: nil
        )
        NSWorkspace.shared.notificationCenter.addObserver(
            self, selector: #selector(frontAppChanged(_:)),
            name: NSWorkspace.didActivateApplicationNotification, object: nil
        )
        NotificationCenter.default.addObserver(
            self, selector: #selector(powerStateChanged(_:)),
            name: NSNotification.Name.NSProcessInfoPowerStateDidChange, object: nil
        )
        writeRefreshHint()

        refresh()
        scheduleTimer(interval: 3.0)
    }

    func applicationWillTerminate(_ notification: Notification) {
        EldenLockManager.shared.stop()
    }

    private func scheduleTimer(interval: TimeInterval) {
        timer?.invalidate()
        timer = Timer.scheduledTimer(withTimeInterval: interval, repeats: true) { [weak self] _ in
            Task { @MainActor in self?.refresh() }
        }
    }

    private func refresh() {
        let s = EldenSnapshot.collect()

        if let btn = statusItem.button {
            let symName: String
            if s.usbHostRole == "host" {
                symName = "cable.connector.horizontal"
            } else if s.isCharging {
                symName = "bolt.fill"
            } else {
                symName = "battery.100percent"
            }
            btn.image = Theme.symbol(symName, size: symName == "bolt.fill" ? 11 : 12, weight: .medium)
            let wStr = String(format: "%@%.1fW", s.isCharging ? "+" : "", s.activeDisplayPowerW)
            // A figure space occupies one monospaced digit, keeping the Hz suffix in place.
            let hz = s.refreshHz < 100 ? "\u{2007}\(s.refreshHz)" : "\(s.refreshHz)"
            btn.title = " \(s.percent)% · \(wStr) · \(hz)Hz"
            btn.toolTip = "Legion Y700 状态控制"
        }
        if popover.isShown {
            panelVC.update(with: s)
        }
    }

    @objc private func frontAppChanged(_ note: Notification) {
        writeRefreshHint()
    }

    @objc private func powerStateChanged(_ note: Notification) {
        writeRefreshHint()
    }

    private func writeRefreshHint() {
        let front = NSWorkspace.shared.frontmostApplication
        let hint: [String: Any] = [
            "front_bundle": front?.bundleIdentifier ?? "",
            "front_name": front?.localizedName ?? "",
            "fullscreen": false,
            "low_power": ProcessInfo.processInfo.isLowPowerModeEnabled,
            "updated_at": Date().timeIntervalSince1970,
        ]
        if let data = try? JSONSerialization.data(withJSONObject: hint) {
            let path = "/Users/Shared/elden-refresh-hint.json"
            // Non-atomic direct write avoids sticky /Users/Shared rename EPERM (Pitfall #29)
            try? data.write(to: URL(fileURLWithPath: path))
            chmod(path, 0o666)
        }
    }

    @objc private func togglePopover(_ sender: Any?) {
        guard let btn = statusItem.button else { return }
        if popover.isShown {
            popover.performClose(sender)
            scheduleTimer(interval: 3.0)
            if let mon = eventMonitor { NSEvent.removeMonitor(mon); eventMonitor = nil }
        } else {
            let s = EldenSnapshot.collect()
            panelVC.update(with: s)
            popover.show(relativeTo: btn.bounds, of: btn, preferredEdge: .minY)
            scheduleTimer(interval: 1.5)
            eventMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDown, .rightMouseDown]) { [weak self] _ in
                Task { @MainActor in
                    self?.popover.performClose(nil)
                    self?.scheduleTimer(interval: 3.0)
                }
            }
        }
    }
}

MainActor.assumeIsolated {
    let app = NSApplication.shared
    let delegate = AppDelegate()
    app.delegate = delegate
    app.run()
}
