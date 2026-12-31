// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native-styled macOS Liquid-Glass Lock Screen Touch ID HUD for Xiaomi Pad 7 Ultra (jinghu).
// Uses SkyLight absolute-level system space (level 400 > ScreenLock shield 300) so the HUD
// renders reliably ON TOP of the macOS 27.3 Lock Screen and hides instantly (0ms) on unlock.
import AppKit
import CoreGraphics
import IOKit
import QuartzCore

private let kStatePath = "/var/run/jinghu-fp-hud-state"
private let kLogPath   = "/tmp/jinghu-fp-hud.log"
private let kLockSpaceLevel: Int32 = 400 // Above macOS ScreenLock shield (300)

private func hudLog(_ msg: String) {
    let ts = String(format: "%.3f", Date().timeIntervalSince1970)
    let line = "[\(ts)] \(msg)\n"
    if let data = line.data(using: .utf8) {
        if let fh = FileHandle(forWritingAtPath: kLogPath) {
            let size = fh.seekToEndOfFile()
            if size > 65536 {
                fh.truncateFile(atOffset: 0)
            }
            fh.write(data)
            try? fh.close()
        } else {
            FileManager.default.createFile(atPath: kLogPath, contents: data, attributes: nil)
        }
    }
}

private final class SkyLightLockSpace {
    private typealias MainCidFn = @convention(c) () -> Int32
    private typealias SpaceCreateFn = @convention(c) (Int32, Int32, CFDictionary?) -> UInt64
    private typealias SpaceSetLevelFn = @convention(c) (Int32, UInt64, Int32) -> Int32
    private typealias ShowSpacesFn = @convention(c) (Int32, CFArray) -> Void
    private typealias HideSpacesFn = @convention(c) (Int32, CFArray) -> Void
    private typealias AddRemWinFn = @convention(c) (Int32, UInt64, CFArray, Int32) -> Void
    private typealias SpaceDestroyFn = @convention(c) (Int32, UInt64) -> Int32

    private var handle: UnsafeMutableRawPointer?
    private var mainCid: MainCidFn?
    private var spaceCreate: SpaceCreateFn?
    private var spaceSetLevel: SpaceSetLevelFn?
    private var showSpaces: ShowSpacesFn?
    private var hideSpaces: HideSpacesFn?
    private var addRemWin: AddRemWinFn?
    private var spaceDestroy: SpaceDestroyFn?

    private var cid: Int32 = 0
    private var spaceId: UInt64 = 0
    private var shown = false

    init() {
        guard let h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_NOW) else {
            hudLog("SkyLight dlopen failed")
            return
        }
        handle = h
        if let p = dlsym(h, "SLSMainConnectionID") { mainCid = unsafeBitCast(p, to: MainCidFn.self) }
        if let p = dlsym(h, "SLSSpaceCreate") { spaceCreate = unsafeBitCast(p, to: SpaceCreateFn.self) }
        if let p = dlsym(h, "SLSSpaceSetAbsoluteLevel") { spaceSetLevel = unsafeBitCast(p, to: SpaceSetLevelFn.self) }
        if let p = dlsym(h, "SLSShowSpaces") { showSpaces = unsafeBitCast(p, to: ShowSpacesFn.self) }
        if let p = dlsym(h, "SLSHideSpaces") { hideSpaces = unsafeBitCast(p, to: HideSpacesFn.self) }
        if let p = dlsym(h, "SLSSpaceAddWindowsAndRemoveFromSpaces") { addRemWin = unsafeBitCast(p, to: AddRemWinFn.self) }
        if let p = dlsym(h, "SLSSpaceDestroy") { spaceDestroy = unsafeBitCast(p, to: SpaceDestroyFn.self) }
    }

    func attachAndShow(windowNumber: Int) {
        guard windowNumber > 0, let mainCid, let spaceCreate, let spaceSetLevel, let showSpaces, let addRemWin else {
            return
        }
        cid = mainCid()
        if spaceId == 0 {
            spaceId = spaceCreate(cid, 1, nil)
            let rc = spaceSetLevel(cid, spaceId, kLockSpaceLevel)
            hudLog("created lockspace id=\(spaceId) cid=\(cid) setLevel(\(kLockSpaceLevel))=\(rc)")
        } else {
            _ = spaceSetLevel(cid, spaceId, kLockSpaceLevel)
        }
        let spArr = [NSNumber(value: spaceId)] as CFArray
        let wArr = [NSNumber(value: windowNumber)] as CFArray
        addRemWin(cid, spaceId, wArr, 7)
        if !shown {
            showSpaces(cid, spArr)
            shown = true
        }
    }

    func hide() {
        guard spaceId != 0, shown, let hideSpaces else { return }
        let spArr = [NSNumber(value: spaceId)] as CFArray
        hideSpaces(cid, spArr)
        shown = false
    }

    deinit {
        hide()
        if spaceId != 0, let spaceDestroy {
            _ = spaceDestroy(cid, spaceId)
        }
    }
}

private func isConsoleLocked() -> Bool {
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

private struct HudState: Equatable {
    var state: String
    var detail: String
    var attempt: Int
    var ts: UInt64
}

private func readHudState() -> HudState? {
    guard let data = try? Data(contentsOf: URL(fileURLWithPath: kStatePath)),
          let dict = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
          let state = dict["state"] as? String else {
        return nil
    }
    let detail = dict["detail"] as? String ?? ""
    let attempt = dict["attempt"] as? Int ?? 0
    let ts = (dict["ts"] as? NSNumber)?.uint64Value ?? 0
    return HudState(state: state, detail: detail, attempt: attempt, ts: ts)
}

final class LockScreenFpHud: NSObject, NSApplicationDelegate {
    private var panel: NSPanel!
    private var glassView: NSVisualEffectView!
    private var iconView: NSImageView!
    private var label: NSTextField!
    private var timer: Timer?
    private var lastApplied: HudState?
    private var lastFailureShownTs: UInt64 = 0
    private var visible = false
    private var fastPoll = false
    private var notifLocked = false
    private let lockSpace = SkyLightLockSpace()

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.prohibited)
        setupPanel()
        registerNotifications()
        hudLog("JinghuFpHud started (pid=\(getpid()))")
        scheduleTimer(interval: 0.30)
        tick()
    }

    private func registerNotifications() {
        let dnc = DistributedNotificationCenter.default()
        dnc.addObserver(self, selector: #selector(onScreenLocked),
                        name: Notification.Name("com.apple.screenIsLocked"), object: nil)
        dnc.addObserver(self, selector: #selector(onScreenUnlocked),
                        name: Notification.Name("com.apple.screenIsUnlocked"), object: nil)
        let wsnc = NSWorkspace.shared.notificationCenter
        wsnc.addObserver(self, selector: #selector(onScreenUnlocked),
                         name: NSWorkspace.sessionDidBecomeActiveNotification, object: nil)
        wsnc.addObserver(self, selector: #selector(onDisplayWake),
                         name: NSWorkspace.screensDidWakeNotification, object: nil)
    }

    @objc private func onScreenLocked() {
        notifLocked = true
        hudLog("notif: screenIsLocked")
        scheduleTimer(interval: 0.25)
        fastPoll = true
        tick()
    }

    @objc private func onScreenUnlocked() {
        notifLocked = false
        hudLog("notif: screenIsUnlocked -> instant hide")
        lastApplied = nil
        hidePanelImmediate()
        fastPoll = false
        scheduleTimer(interval: 2.0)
    }

    @objc private func onDisplayWake() {
        if isConsoleLocked() || notifLocked {
            if visible {
                // Re-pin level-400 space above ScreenLock shield after display wake
                lockSpace.attachAndShow(windowNumber: panel.windowNumber)
            }
            tick()
        }
    }

    private func setupPanel() {
        let width: CGFloat = 348
        let height: CGFloat = 54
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
        panel.canBecomeVisibleWithoutLogin = true
        panel.level = NSWindow.Level(rawValue: Int(CGShieldingWindowLevel()) + 2)
        panel.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]

        glassView = NSVisualEffectView(frame: frame)
        glassView.material = .hudWindow
        glassView.blendingMode = .behindWindow
        glassView.state = .active
        glassView.appearance = NSAppearance(named: .darkAqua)
        glassView.wantsLayer = true
        glassView.layer?.cornerRadius = height / 2
        glassView.layer?.masksToBounds = true
        glassView.layer?.borderWidth = 1.0
        glassView.layer?.borderColor = NSColor(white: 1.0, alpha: 0.24).cgColor
        glassView.layer?.backgroundColor = NSColor(white: 0.08, alpha: 0.42).cgColor

        iconView = NSImageView(frame: NSRect(x: 18, y: (height - 26) / 2, width: 26, height: 26))
        iconView.imageScaling = .scaleProportionallyUpOrDown
        iconView.wantsLayer = true
        glassView.addSubview(iconView)

        label = NSTextField(labelWithString: "指纹已就绪 · 轻触电源键解锁")
        label.frame = NSRect(x: 54, y: (height - 20) / 2 - 1, width: width - 70, height: 22)
        label.font = NSFont.systemFont(ofSize: 13.5, weight: .medium)
        label.textColor = NSColor(white: 0.96, alpha: 0.95)
        label.alignment = .left
        label.lineBreakMode = .byTruncatingTail
        glassView.addSubview(label)

        panel.contentView = glassView
        positionPanel()
        setSymbol("touchid", tint: NSColor(white: 0.95, alpha: 0.92))
    }

    private func positionPanel() {
        guard let screen = NSScreen.main ?? NSScreen.screens.first else { return }
        let sf = screen.frame
        let x = sf.origin.x + (sf.width - panel.frame.width) / 2.0
        let y = sf.origin.y + max(204.0, sf.height * 0.22)
        panel.setFrameOrigin(NSPoint(x: round(x), y: round(y)))
    }

    private func setSymbol(_ name: String, tint: NSColor) {
        let cfg = NSImage.SymbolConfiguration(pointSize: 20, weight: .medium)
        if let img = NSImage(systemSymbolName: name, accessibilityDescription: nil)?
            .withSymbolConfiguration(cfg) {
            iconView.image = img
            iconView.contentTintColor = tint
        }
    }

    private func setPulse(_ active: Bool) {
        iconView.layer?.removeAnimation(forKey: "pulse")
        guard active else { return }
        let anim = CABasicAnimation(keyPath: "opacity")
        anim.fromValue = 1.0
        anim.toValue = 0.35
        anim.duration = 0.42
        anim.autoreverses = true
        anim.repeatCount = .infinity
        iconView.layer?.add(anim, forKey: "pulse")
    }

    private func shakePanel() {
        let baseX = panel.frame.origin.x
        let offsets: [CGFloat] = [-10, 10, -7, 7, -4, 4, 0]
        var delay: TimeInterval = 0
        for dx in offsets {
            DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
                guard let self = self, self.visible else { return }
                var origin = self.panel.frame.origin
                origin.x = baseX + dx
                self.panel.setFrameOrigin(origin)
            }
            delay += 0.045
        }
    }

    private func showPanel() {
        positionPanel()
        if !visible {
            visible = true
            panel.alphaValue = 1.0
            panel.orderFrontRegardless()
            lockSpace.attachAndShow(windowNumber: panel.windowNumber)
            hudLog("showPanel winNum=\(panel.windowNumber)")
        } else {
            panel.alphaValue = 1.0
        }
    }

    private func hidePanelImmediate() {
        visible = false
        setPulse(false)
        panel.alphaValue = 0.0
        panel.orderOut(nil)
        lockSpace.hide()
    }

    private func scheduleTimer(interval: TimeInterval) {
        timer?.invalidate()
        timer = Timer.scheduledTimer(withTimeInterval: interval, repeats: true) { [weak self] _ in
            self?.tick()
        }
        timer?.tolerance = interval * 0.25
    }

    private func applyState(_ st: HudState) {
        hudLog("applyState state=\(st.state) attempt=\(st.attempt)")
        switch st.state {
        case "scanning":
            setSymbol("touchid", tint: NSColor(red: 0.04, green: 0.52, blue: 1.0, alpha: 1.0))
            setPulse(true)
            glassView.layer?.borderColor = NSColor(red: 0.04, green: 0.52, blue: 1.0, alpha: 0.72).cgColor
            label.stringValue = st.detail.isEmpty ? "正在验证指纹…" : st.detail
            label.textColor = NSColor.white
            showPanel()

        case "matched":
            setPulse(false)
            setSymbol("checkmark.circle.fill", tint: NSColor(red: 0.19, green: 0.82, blue: 0.35, alpha: 1.0))
            glassView.layer?.borderColor = NSColor(red: 0.19, green: 0.82, blue: 0.35, alpha: 0.78).cgColor
            label.stringValue = st.detail.isEmpty ? "指纹已验证 · 正在解锁" : st.detail
            label.textColor = NSColor.white
            showPanel()

        case "failed":
            setPulse(false)
            setSymbol("touchid", tint: NSColor(red: 1.0, green: 0.27, blue: 0.23, alpha: 1.0))
            glassView.layer?.borderColor = NSColor(red: 1.0, green: 0.27, blue: 0.23, alpha: 0.78).cgColor
            label.stringValue = st.detail.isEmpty ? "未能识别指纹，请再试一次" : st.detail
            label.textColor = NSColor(red: 1.0, green: 0.84, blue: 0.82, alpha: 1.0)
            showPanel()
            if st.ts != lastFailureShownTs {
                lastFailureShownTs = st.ts
                shakePanel()
            }

        case "lockout":
            setPulse(false)
            setSymbol("lock.fill", tint: NSColor(red: 1.0, green: 0.62, blue: 0.04, alpha: 1.0))
            glassView.layer?.borderColor = NSColor(red: 1.0, green: 0.62, blue: 0.04, alpha: 0.75).cgColor
            label.stringValue = st.detail.isEmpty ? "指纹尝试过多，请输入密码" : st.detail
            label.textColor = NSColor(red: 1.0, green: 0.90, blue: 0.75, alpha: 1.0)
            showPanel()
            if st.ts != lastFailureShownTs {
                lastFailureShownTs = st.ts
                shakePanel()
            }

        case "bfu":
            setPulse(false)
            setSymbol("lock.shield.fill", tint: NSColor(red: 1.0, green: 0.72, blue: 0.18, alpha: 1.0))
            glassView.layer?.borderColor = NSColor(red: 1.0, green: 0.72, blue: 0.18, alpha: 0.65).cgColor
            label.stringValue = st.detail.isEmpty ? "重启后请先输入密码以启用指纹" : st.detail
            label.textColor = NSColor(red: 1.0, green: 0.93, blue: 0.78, alpha: 1.0)
            showPanel()

        case "ready":
            setPulse(false)
            setSymbol("touchid", tint: NSColor(white: 0.95, alpha: 0.92))
            glassView.layer?.borderColor = NSColor(white: 1.0, alpha: 0.28).cgColor
            label.stringValue = st.detail.isEmpty ? "指纹已就绪 · 轻触电源键解锁" : st.detail
            label.textColor = NSColor(white: 0.95, alpha: 0.92)
            showPanel()

        default:
            hidePanelImmediate()
        }
    }

    private func tick() {
        let locked = isConsoleLocked()
        if !locked {
            notifLocked = false
        }
        if locked != fastPoll {
            fastPoll = locked
            scheduleTimer(interval: locked ? 0.25 : 2.0)
        }
        guard locked else {
            if visible || lastApplied != nil {
                lastApplied = nil
                hidePanelImmediate()
            }
            return
        }
        guard let st = readHudState(), st.state != "hidden" else {
            if visible {
                hidePanelImmediate()
            }
            return
        }
        let visualChanged = (lastApplied == nil ||
                             lastApplied!.state != st.state ||
                             lastApplied!.detail != st.detail ||
                             lastApplied!.attempt != st.attempt)
        let repeatFailure = ((st.state == "failed" || st.state == "lockout") &&
                             lastApplied?.ts != st.ts)
        if visualChanged || repeatFailure {
            lastApplied = st
            applyState(st)
        }
    }
}

let app = NSApplication.shared
let delegate = LockScreenFpHud()
app.delegate = delegate
app.run()
