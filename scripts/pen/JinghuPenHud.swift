// SPDX-License-Identifier: BSD-2-Clause-Patent
// HyperOS / iPadOS-style native floating top-center HUD banner for Xiaomi Focus Pen on macOS 27.3 (jinghu).
// Watches kernel Hall dock status (kern.jinghu_dock_status) & BLE stylus battery (kern.jinghu_stylus_status)
// via zero-fork sysctlbyname() (<0.1% CPU):
//   - Snap ON  -> "小米焦点触控笔 · 已吸回" + live battery % & charging pill
//   - Take OFF -> "小米焦点触控笔 · 已取下" + battery % (or low-battery warning if < 20%)
//   - < 20%    -> "触控笔电量低 (xx%)" + "请吸附至平板顶部笔座充电"
import AppKit
import CoreGraphics
import Darwin
import Foundation
import IOKit
import QuartzCore

private let kLogPath     = "/tmp/jinghu-pen-hud.log"
private let kTriggerPath = "/tmp/jinghu-pen-hud-trigger"
private let kLastSocPath = "/tmp/jinghu-pen-last-soc"

private func penHudLog(_ msg: String) {
    let ts = String(format: "%.3f", Date().timeIntervalSince1970)
    let line = "[\(ts)] \(msg)\n"
    if let data = line.data(using: .utf8) {
        if let fh = FileHandle(forWritingAtPath: kLogPath) {
            let size = fh.seekToEndOfFile()
            if size > 65536 { fh.truncateFile(atOffset: 0) }
            fh.write(data)
            try? fh.close()
        } else {
            FileManager.default.createFile(atPath: kLogPath, contents: data, attributes: nil)
        }
    }
}

private func isScreenLocked() -> Bool {
    if let dict = CGSessionCopyCurrentDictionary() as? [String: Any],
       let locked = dict["CGSSessionScreenIsLocked"] as? Bool, locked {
        return true
    }
    let root = IORegistryGetRootEntry(kIOMainPortDefault)
    guard root != 0 else { return false }
    defer { IOObjectRelease(root) }
    guard let prop = IORegistryEntryCreateCFProperty(
        root, "IOConsoleLocked" as CFString, kCFAllocatorDefault, 0
    )?.takeRetainedValue() else {
        return false
    }
    return (prop as? Bool) == true
}

private func readSysctlString(_ name: String) -> String {
    var buf = [CChar](repeating: 0, count: 1536)
    var len = buf.count
    guard sysctlbyname(name, &buf, &len, nil, 0) == 0 else { return "" }
    return String(cString: buf)
}

private func extractInt(from text: String, pattern: String) -> Int? {
    guard let regex = try? NSRegularExpression(pattern: pattern, options: []) else { return nil }
    let range = NSRange(text.startIndex..<text.endIndex, in: text)
    guard let match = regex.firstMatch(in: text, options: [], range: range),
          match.numberOfRanges >= 2,
          let r = Range(match.range(at: 1), in: text) else {
        return nil
    }
    return Int(text[r])
}

private struct PenSnapshot {
    var dockPresent: Bool = false
    var dockAligned: Bool = false
    var dockCharging: Bool = false
    var dockFull: Bool = false
    var dockSoc: Int? = nil
    var bleConnected: Bool = false
    var bleSoc: Int? = nil

    static func poll() -> PenSnapshot {
        var s = PenSnapshot()
        let dock = readSysctlString("kern.jinghu_dock_status")
        if !dock.isEmpty {
            s.dockPresent = true
            s.dockAligned = (extractInt(from: dock, pattern: #"aligned=([0-9]+)"#) ?? 0) != 0
            let txEn = (extractInt(from: dock, pattern: #"tx_en=([0-9]+)"#) ?? 0) != 0
            let mode = extractInt(from: dock, pattern: #"mode=([0-9]+)"#) ?? 0
            s.dockCharging = s.dockAligned && (txEn || mode == 2)
            s.dockFull = (extractInt(from: dock, pattern: #"full=([0-9]+)"#) ?? 0) != 0
            if let soc = extractInt(from: dock, pattern: #"soc=([0-9]+)"#), soc <= 100 {
                s.dockSoc = soc
            }
        }
        let sty = readSysctlString("kern.jinghu_stylus_status")
        if !sty.isEmpty {
            s.bleConnected = (extractInt(from: sty, pattern: #"ble\s*:\s*conn=([0-9]+)"#) ?? 0) != 0
            if let bat = extractInt(from: sty, pattern: #"bat=([0-9]+)%"#), bat <= 100 {
                s.bleSoc = bat
            }
        }
        return s
    }
}

private enum BannerKind {
    case attached
    case detached
    case lowBattery
}

// Custom HyperOS-style battery capsule (percentage text + sleek battery outline + live fill bar + lightning bolt)
private final class BatteryPillView: NSView {
    var percent: Int? = nil { didSet { needsDisplay = true } }
    var isCharging: Bool = false { didSet { needsDisplay = true } }
    var isLowAlert: Bool = false { didSet { needsDisplay = true } }

    override var isFlipped: Bool { false }

    override func draw(_ dirtyRect: NSRect) {
        super.draw(dirtyRect)
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        ctx.saveGState()

        let pctText: String
        let fillRatio: CGFloat
        let accent: NSColor

        if let p = percent {
            pctText = "\(p)%"
            fillRatio = CGFloat(max(0, min(100, p))) / 100.0
            if p <= 10 || isLowAlert {
                accent = NSColor(srgbRed: 1.0, green: 0.27, blue: 0.23, alpha: 1.0) // vivid red
            } else if p < 20 {
                accent = NSColor(srgbRed: 1.0, green: 0.62, blue: 0.04, alpha: 1.0) // warm amber
            } else if isCharging {
                accent = NSColor(srgbRed: 0.20, green: 0.84, blue: 0.44, alpha: 1.0) // charging green
            } else {
                accent = NSColor(srgbRed: 0.25, green: 0.82, blue: 0.46, alpha: 1.0) // healthy green
            }
        } else {
            pctText = "--%"
            fillRatio = 0.0
            accent = NSColor(white: 0.85, alpha: 0.75)
        }

        // Background capsule
        let pillRect = bounds.insetBy(dx: 0.5, dy: 4.5)
        let pillPath = NSBezierPath(roundedRect: pillRect, xRadius: pillRect.height / 2, yRadius: pillRect.height / 2)
        if isLowAlert {
            NSColor(srgbRed: 1.0, green: 0.23, blue: 0.19, alpha: 0.22).setFill()
        } else if isCharging {
            NSColor(srgbRed: 0.19, green: 0.82, blue: 0.35, alpha: 0.18).setFill()
        } else {
            NSColor(white: 1.0, alpha: 0.11).setFill()
        }
        pillPath.fill()

        NSColor(white: 1.0, alpha: 0.18).setStroke()
        pillPath.lineWidth = 0.8
        pillPath.stroke()

        // Battery outline icon on left inside capsule
        let bx = pillRect.minX + 10
        let bw: CGFloat = 24
        let bh: CGFloat = 12.5
        let by = pillRect.midY - bh / 2
        let bodyRect = NSRect(x: bx, y: by, width: bw, height: bh)
        let bodyPath = NSBezierPath(roundedRect: bodyRect, xRadius: 3.0, yRadius: 3.0)
        NSColor(white: 1.0, alpha: 0.55).setStroke()
        bodyPath.lineWidth = 1.15
        bodyPath.stroke()

        // Battery tip nub
        let nubRect = NSRect(x: bodyRect.maxX + 1.2, y: pillRect.midY - 2.3, width: 2.0, height: 4.6)
        let nubPath = NSBezierPath(roundedRect: nubRect, xRadius: 1.0, yRadius: 1.0)
        NSColor(white: 1.0, alpha: 0.55).setFill()
        nubPath.fill()

        // Battery fill bar
        if fillRatio > 0.01 {
            let maxFillW = bw - 3.6
            let fillW = max(2.2, maxFillW * fillRatio)
            let fillRect = NSRect(x: bx + 1.8, y: by + 1.8, width: fillW, height: bh - 3.6)
            let fillPath = NSBezierPath(roundedRect: fillRect, xRadius: 1.5, yRadius: 1.5)
            accent.setFill()
            fillPath.fill()
        }

        // Percentage text on right
        let prefix = isCharging ? "⚡" : ""
        let str = (prefix + pctText) as NSString
        let font = NSFont.monospacedDigitSystemFont(ofSize: 12.5, weight: .semibold)
        let textColor = isLowAlert
            ? NSColor(srgbRed: 1.0, green: 0.45, blue: 0.42, alpha: 1.0)
            : NSColor(white: 0.97, alpha: 0.96)
        let attrs: [NSAttributedString.Key: Any] = [
            .font: font,
            .foregroundColor: textColor
        ]
        let sz = str.size(withAttributes: attrs)
        let tx = pillRect.maxX - sz.width - 10
        let ty = pillRect.midY - sz.height / 2 - 0.5
        str.draw(at: NSPoint(x: tx, y: ty), withAttributes: attrs)

        ctx.restoreGState()
    }
}

final class FocusPenHudApp: NSObject, NSApplicationDelegate {
    private var panel: NSPanel!
    private var glassView: NSVisualEffectView!
    private var iconBg: NSView!
    private var iconView: NSImageView!
    private var titleLabel: NSTextField!
    private var subtitleLabel: NSTextField!
    private var batteryPill: BatteryPillView!

    private var pollTimer: Timer?
    private var hideWorkItem: DispatchWorkItem?
    private var isVisible = false
    private var currentKind: BannerKind? = nil

    private var initializedState = false
    private var lastAligned = false
    private var lastKnownSoc: Int? = nil
    private var lowWarned20 = false
    private var lowWarned10 = false
    private var lowWarned5 = false
    private var lastTriggerMtime: Date? = nil
    private var cliTestMode = false

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.prohibited)
        loadCachedSoc()
        setupPanel()

        let args = CommandLine.arguments
        if args.count >= 2, args[1].hasPrefix("--test-") {
            cliTestMode = true
            let pct = (args.count >= 3) ? Int(args[2]) : nil
            switch args[1] {
            case "--test-attach":
                showBanner(kind: .attached, soc: pct ?? 88, charging: true, bleConnected: true, duration: 3.0)
            case "--test-detach":
                showBanner(kind: .detached, soc: pct ?? 88, charging: false, bleConnected: true, duration: 3.0)
            case "--test-low":
                showBanner(kind: .lowBattery, soc: pct ?? 15, charging: false, bleConnected: true, duration: 3.5)
            default:
                NSApp.terminate(nil)
            }
            DispatchQueue.main.asyncAfter(deadline: .now() + 3.8) {
                NSApp.terminate(nil)
            }
            return
        }

        let dnc = DistributedNotificationCenter.default()
        dnc.addObserver(self, selector: #selector(onScreenLocked),
                        name: Notification.Name("com.apple.screenIsLocked"), object: nil)
        dnc.addObserver(self, selector: #selector(onScreenUnlocked),
                        name: Notification.Name("com.apple.screenIsUnlocked"), object: nil)

        penHudLog("JinghuPenHud started (pid=\(getpid()), cachedSoc=\(lastKnownSoc.map(String.init) ?? "nil"))")
        schedulePoll(interval: 0.35)
        tick()
    }

    private func loadCachedSoc() {
        if let txt = try? String(contentsOfFile: kLastSocPath, encoding: .utf8),
           let v = Int(txt.trimmingCharacters(in: .whitespacesAndNewlines)),
           v >= 0 && v <= 100 {
            lastKnownSoc = v
        }
    }

    private func saveCachedSoc(_ soc: Int) {
        if lastKnownSoc != soc {
            lastKnownSoc = soc
            try? "\(soc)\n".write(toFile: kLastSocPath, atomically: true, encoding: .utf8)
        }
    }

    @objc private func onScreenLocked() {
        hideBanner(animated: false)
        schedulePoll(interval: 2.0)
    }

    @objc private func onScreenUnlocked() {
        schedulePoll(interval: 0.35)
        tick()
    }

    private func schedulePoll(interval: TimeInterval) {
        pollTimer?.invalidate()
        pollTimer = Timer.scheduledTimer(withTimeInterval: interval, repeats: true) { [weak self] _ in
            self?.tick()
        }
        pollTimer?.tolerance = interval * 0.25
    }

    private func makePillMask(size: NSSize, radius: CGFloat) -> NSImage {
        let img = NSImage(size: size, flipped: false) { rect in
            NSColor.black.setFill()
            NSBezierPath(roundedRect: rect, xRadius: radius, yRadius: radius).fill()
            return true
        }
        img.capInsets = NSEdgeInsets(top: radius, left: radius, bottom: radius, right: radius)
        img.resizingMode = .stretch
        return img
    }

    private func setupPanel() {
        let width: CGFloat = 384
        let height: CGFloat = 60
        let frame = NSRect(x: 0, y: 0, width: width, height: height)

        panel = NSPanel(
            contentRect: frame,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        panel.isOpaque = false
        panel.backgroundColor = .clear
        panel.hasShadow = true
        panel.ignoresMouseEvents = true
        panel.hidesOnDeactivate = false
        panel.isFloatingPanel = true
        panel.level = .statusBar
        panel.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]

        let rootView = NSView(frame: frame)
        rootView.wantsLayer = true
        rootView.layer?.backgroundColor = NSColor.clear.cgColor

        glassView = NSVisualEffectView(frame: frame)
        glassView.material = .hudWindow
        glassView.blendingMode = .behindWindow
        glassView.state = .active
        glassView.appearance = NSAppearance(named: .darkAqua)
        glassView.maskImage = makePillMask(size: frame.size, radius: height / 2)
        glassView.wantsLayer = true
        glassView.layer?.cornerRadius = height / 2
        glassView.layer?.masksToBounds = true
        glassView.layer?.borderWidth = 1.0
        glassView.layer?.borderColor = NSColor(white: 1.0, alpha: 0.22).cgColor
        glassView.layer?.backgroundColor = NSColor(white: 0.08, alpha: 0.56).cgColor
        rootView.addSubview(glassView)

        // Left circular icon badge
        let badgeSize: CGFloat = 38
        iconBg = NSView(frame: NSRect(x: 11, y: (height - badgeSize) / 2, width: badgeSize, height: badgeSize))
        iconBg.wantsLayer = true
        iconBg.layer?.cornerRadius = badgeSize / 2
        iconBg.layer?.backgroundColor = NSColor(srgbRed: 0.22, green: 0.56, blue: 1.0, alpha: 0.24).cgColor
        glassView.addSubview(iconBg)

        iconView = NSImageView(frame: NSRect(x: 7, y: 7, width: 24, height: 24))
        iconView.imageScaling = .scaleProportionallyUpOrDown
        iconBg.addSubview(iconView)

        // Title + Subtitle
        titleLabel = NSTextField(labelWithString: "小米焦点触控笔 · 已吸回")
        titleLabel.frame = NSRect(x: 58, y: 31, width: 210, height: 20)
        titleLabel.font = NSFont.systemFont(ofSize: 13.5, weight: .semibold)
        titleLabel.textColor = NSColor(white: 0.98, alpha: 0.97)
        titleLabel.lineBreakMode = .byTruncatingTail
        glassView.addSubview(titleLabel)

        subtitleLabel = NSTextField(labelWithString: "磁吸充电中")
        subtitleLabel.frame = NSRect(x: 58, y: 12, width: 210, height: 17)
        subtitleLabel.font = NSFont.systemFont(ofSize: 11.5, weight: .regular)
        subtitleLabel.textColor = NSColor(white: 0.80, alpha: 0.88)
        subtitleLabel.lineBreakMode = .byTruncatingTail
        glassView.addSubview(subtitleLabel)

        // Right HyperOS battery pill
        batteryPill = BatteryPillView(frame: NSRect(x: width - 110, y: 12, width: 98, height: 36))
        glassView.addSubview(batteryPill)

        panel.contentView = rootView
        panel.alphaValue = 0.0
        panel.invalidateShadow()
    }

    private func targetOrigin(offsetY: CGFloat = 0) -> NSPoint {
        guard let screen = NSScreen.main ?? NSScreen.screens.first else {
            return NSPoint(x: 400, y: 700 + offsetY)
        }
        let vf = screen.visibleFrame
        let x = vf.origin.x + (vf.width - panel.frame.width) / 2.0
        let y = vf.maxY - panel.frame.height - 14.0 + offsetY
        return NSPoint(x: round(x), y: round(y))
    }

    private func setSymbol(_ candidates: [String], tint: NSColor, badgeColor: NSColor) {
        iconBg.layer?.backgroundColor = badgeColor.cgColor
        let cfg = NSImage.SymbolConfiguration(pointSize: 18, weight: .medium)
        for name in candidates {
            if let img = NSImage(systemSymbolName: name, accessibilityDescription: nil)?
                .withSymbolConfiguration(cfg) {
                iconView.image = img
                iconView.contentTintColor = tint
                return
            }
        }
    }

    private func applyContent(kind: BannerKind, soc: Int?, charging: Bool, bleConnected: Bool) {
        currentKind = kind
        let isLow = (soc != nil && soc! < 20)

        switch kind {
        case .attached:
            titleLabel.stringValue = "小米焦点触控笔 · 已吸回"
            if let s = soc {
                if s >= 100 {
                    subtitleLabel.stringValue = "电量已满 · 磁吸保护待机"
                } else if charging {
                    subtitleLabel.stringValue = "正在磁吸无线充电…"
                } else {
                    subtitleLabel.stringValue = "已吸附至顶部磁吸笔座"
                }
            } else {
                subtitleLabel.stringValue = charging ? "正在磁吸充电 · 读取电量中…" : "已吸附至顶部磁吸笔座"
            }
            glassView.layer?.borderColor = NSColor(srgbRed: 0.25, green: 0.85, blue: 0.48, alpha: 0.38).cgColor
            setSymbol(["applepencil.gen2", "pencil.and.outline", "pencil.tip", "pencil"],
                      tint: NSColor(srgbRed: 0.30, green: 0.90, blue: 0.52, alpha: 1.0),
                      badgeColor: NSColor(srgbRed: 0.19, green: 0.82, blue: 0.35, alpha: 0.22))
            batteryPill.isHidden = false
            batteryPill.percent = soc
            batteryPill.isCharging = charging || (soc != nil && soc! < 100)
            batteryPill.isLowAlert = false

        case .detached:
            if isLow, let s = soc {
                titleLabel.stringValue = "小米焦点触控笔 · 已取下 (电量低)"
                subtitleLabel.stringValue = "剩余 \(s)%，请尽快吸附至平板顶部充电"
                glassView.layer?.borderColor = NSColor(srgbRed: 1.0, green: 0.35, blue: 0.28, alpha: 0.50).cgColor
                setSymbol(["battery.25", "exclamationmark.triangle.fill", "pencil"],
                          tint: NSColor(srgbRed: 1.0, green: 0.42, blue: 0.36, alpha: 1.0),
                          badgeColor: NSColor(srgbRed: 1.0, green: 0.23, blue: 0.19, alpha: 0.24))
                batteryPill.isHidden = false
                batteryPill.percent = s
                batteryPill.isCharging = false
                batteryPill.isLowAlert = true
            } else {
                titleLabel.stringValue = "小米焦点触控笔 · 已取下"
                subtitleLabel.stringValue = bleConnected ? "蓝牙已连接 · 可随时书写" : "正在连接蓝牙 · 准备就绪"
                glassView.layer?.borderColor = NSColor(srgbRed: 0.35, green: 0.68, blue: 1.0, alpha: 0.34).cgColor
                setSymbol(["applepencil.gen2", "pencil.tip", "pencil"],
                          tint: NSColor(srgbRed: 0.42, green: 0.74, blue: 1.0, alpha: 1.0),
                          badgeColor: NSColor(srgbRed: 0.22, green: 0.56, blue: 1.0, alpha: 0.24))
                batteryPill.isHidden = (soc == nil)
                batteryPill.percent = soc
                batteryPill.isCharging = false
                batteryPill.isLowAlert = false
            }

        case .lowBattery:
            let pctStr = soc.map { "\($0)%" } ?? "<20%"
            titleLabel.stringValue = "触控笔电量低 · \(pctStr)"
            subtitleLabel.stringValue = "请吸附至平板顶部磁吸笔座充电"
            glassView.layer?.borderColor = NSColor(srgbRed: 1.0, green: 0.30, blue: 0.24, alpha: 0.58).cgColor
            setSymbol(["battery.25", "exclamationmark.triangle.fill", "bolt.slash.fill"],
                      tint: NSColor(srgbRed: 1.0, green: 0.40, blue: 0.34, alpha: 1.0),
                      badgeColor: NSColor(srgbRed: 1.0, green: 0.23, blue: 0.19, alpha: 0.26))
            batteryPill.isHidden = false
            batteryPill.percent = soc
            batteryPill.isCharging = false
            batteryPill.isLowAlert = true
        }
    }

    private func showBanner(kind: BannerKind, soc: Int?, charging: Bool, bleConnected: Bool, duration: TimeInterval) {
        if isScreenLocked() && !cliTestMode { return }
        applyContent(kind: kind, soc: soc, charging: charging, bleConnected: bleConnected)

        hideWorkItem?.cancel()
        let endOrigin = targetOrigin(offsetY: 0)
        if !isVisible {
            isVisible = true
            panel.setFrameOrigin(targetOrigin(offsetY: 22))
            panel.alphaValue = 0.0
            panel.orderFrontRegardless()
            panel.invalidateShadow()
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.28
                ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                panel.animator().setFrameOrigin(endOrigin)
                panel.animator().alphaValue = 1.0
            }
        } else {
            panel.setFrameOrigin(endOrigin)
            panel.alphaValue = 1.0
            panel.orderFrontRegardless()
            panel.invalidateShadow()
        }

        let item = DispatchWorkItem { [weak self] in
            self?.hideBanner(animated: true)
        }
        hideWorkItem = item
        DispatchQueue.main.asyncAfter(deadline: .now() + duration, execute: item)
    }

    private func hideBanner(animated: Bool) {
        hideWorkItem?.cancel()
        hideWorkItem = nil
        guard isVisible else { return }
        isVisible = false
        currentKind = nil
        if !animated {
            panel.alphaValue = 0.0
            panel.orderOut(nil)
            return
        }
        let upOrigin = targetOrigin(offsetY: 18)
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.22
            ctx.timingFunction = CAMediaTimingFunction(name: .easeIn)
            panel.animator().setFrameOrigin(upOrigin)
            panel.animator().alphaValue = 0.0
        }, completionHandler: { [weak self] in
            guard let self = self, !self.isVisible else { return }
            self.panel.orderOut(nil)
        })
    }

    private func checkManualTrigger() {
        let fm = FileManager.default
        guard fm.fileExists(atPath: kTriggerPath),
              let attrs = try? fm.attributesOfItem(atPath: kTriggerPath),
              let mtime = attrs[.modificationDate] as? Date else {
            return
        }
        if let last = lastTriggerMtime, mtime <= last { return }
        lastTriggerMtime = mtime
        guard let raw = try? String(contentsOfFile: kTriggerPath, encoding: .utf8) else { return }
        let parts = raw.trimmingCharacters(in: .whitespacesAndNewlines).split(separator: " ")
        guard let cmd = parts.first?.lowercased() else { return }
        let pct = (parts.count >= 2) ? Int(parts[1]) : lastKnownSoc
        penHudLog("manual trigger: \(raw.trimmingCharacters(in: .whitespacesAndNewlines))")
        switch cmd {
        case "attach":
            showBanner(kind: .attached, soc: pct, charging: true, bleConnected: true, duration: 3.4)
        case "detach":
            showBanner(kind: .detached, soc: pct, charging: false, bleConnected: true, duration: 3.2)
        case "low":
            showBanner(kind: .lowBattery, soc: pct ?? 15, charging: false, bleConnected: true, duration: 4.5)
        default:
            break
        }
    }

    private func tick() {
        checkManualTrigger()
        if isScreenLocked() { return }

        let snap = PenSnapshot.poll()
        let liveSoc: Int?
        if snap.dockAligned, let ds = snap.dockSoc {
            liveSoc = ds
        } else if let bs = snap.bleSoc {
            liveSoc = bs
        } else {
            liveSoc = snap.dockSoc
        }
        if let s = liveSoc {
            saveCachedSoc(s)
        }
        let bestSoc = liveSoc ?? lastKnownSoc

        if !initializedState {
            initializedState = true
            lastAligned = snap.dockAligned
            penHudLog("init state: aligned=\(snap.dockAligned) ble=\(snap.bleConnected) soc=\(bestSoc.map(String.init) ?? "nil")")
            // If booting already detached with < 20% live battery, show one gentle low-battery heads-up
            if !snap.dockAligned, let s = liveSoc, s < 20 {
                lowWarned20 = true
                if s <= 10 { lowWarned10 = true }
                if s <= 5 { lowWarned5 = true }
                showBanner(kind: .lowBattery, soc: s, charging: false, bleConnected: snap.bleConnected, duration: 4.5)
            }
            return
        }

        // 1. Magnetic dock attach / detach transitions
        if snap.dockAligned != lastAligned {
            lastAligned = snap.dockAligned
            if snap.dockAligned {
                penHudLog("EVENT: DOCK_ATTACHED soc=\(bestSoc.map(String.init) ?? "nil") chg=\(snap.dockCharging)")
                // Reset low-battery reminder thresholds once docked for charging
                lowWarned20 = false
                lowWarned10 = false
                lowWarned5 = false
                showBanner(kind: .attached, soc: bestSoc, charging: snap.dockCharging,
                           bleConnected: snap.bleConnected, duration: 3.6)
            } else {
                penHudLog("EVENT: DOCK_DETACHED soc=\(bestSoc.map(String.init) ?? "nil") ble=\(snap.bleConnected)")
                if let s = bestSoc, s < 20 {
                    lowWarned20 = true
                    if s <= 10 { lowWarned10 = true }
                    if s <= 5 { lowWarned5 = true }
                }
                showBanner(kind: .detached, soc: bestSoc, charging: false,
                           bleConnected: snap.bleConnected, duration: (bestSoc ?? 100) < 20 ? 4.2 : 3.0)
            }
            return
        }

        // 2. While "attached" banner is still visible, live-refresh SOC/charging status if fresh Qi/BLE SOC arrives
        if isVisible && currentKind == .attached {
            applyContent(kind: .attached, soc: bestSoc, charging: snap.dockCharging, bleConnected: snap.bleConnected)
        }

        // 3. Proactive low-battery alerts when detached and live SOC drops below 20% / 10% / 5%
        if !snap.dockAligned, let s = liveSoc {
            if s >= 22 {
                lowWarned20 = false
                lowWarned10 = false
                lowWarned5 = false
            } else if s <= 5 && !lowWarned5 {
                lowWarned5 = true; lowWarned10 = true; lowWarned20 = true
                penHudLog("EVENT: LOW_BATTERY_5 (\(s)%)")
                showBanner(kind: .lowBattery, soc: s, charging: false, bleConnected: snap.bleConnected, duration: 4.8)
            } else if s <= 10 && !lowWarned10 {
                lowWarned10 = true; lowWarned20 = true
                penHudLog("EVENT: LOW_BATTERY_10 (\(s)%)")
                showBanner(kind: .lowBattery, soc: s, charging: false, bleConnected: snap.bleConnected, duration: 4.5)
            } else if s < 20 && !lowWarned20 {
                lowWarned20 = true
                penHudLog("EVENT: LOW_BATTERY_20 (\(s)%)")
                showBanner(kind: .lowBattery, soc: s, charging: false, bleConnected: snap.bleConnected, duration: 4.2)
            }
        }
    }
}

let app = NSApplication.shared
let delegate = FocusPenHudApp()
app.delegate = delegate
app.run()
