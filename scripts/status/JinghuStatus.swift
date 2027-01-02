// SPDX-License-Identifier: BSD-2-Clause-Patent
// JinghuStatus.swift — Xiaomi Pad 7 Ultra (jinghu / O80 / XRING O1)
// Native macOS 27.3 Hardware Diagnostics, Live Telemetry & Control Center App
// Inspired by ErhaiStatus (onepluspad-2pro-macos) & UniXNU-sheng diagnostics.
import AppKit
import CoreAudio
import CoreBluetooth
import CoreGraphics
import CryptoKit
import Darwin
import Foundation
import IOKit
import IOKit.pwr_mgt
import Metal
import QuartzCore
import UniformTypeIdentifiers

private func isConsoleLocked() -> Bool {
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

// MARK: - Smart Floating Virtual Keyboard Auto-Hider (Pogo + USB/Bluetooth Keyboards)

private final class VirtualKeyboardController {
    private typealias UAGetFn = @convention(c) () -> Bool
    private typealias UASetFn = @convention(c) (Bool) -> Void

    private let uaHandle: UnsafeMutableRawPointer?
    private let uaIsEnabledFn: UAGetFn?
    private let uaSetEnabledFn: UASetFn?

    private let prefKey = "AutoHideVirtualKeyboard"
    private var initialized = false
    private var lastHasPhysical = false
    private var autoHiddenByUs = false

    private(set) var pogoAttached = false
    private(set) var externalKeyboardNames: [String] = []

    var autoHideEnabled: Bool {
        get {
            if UserDefaults.standard.object(forKey: prefKey) == nil { return true }
            return UserDefaults.standard.bool(forKey: prefKey)
        }
        set {
            UserDefaults.standard.set(newValue, forKey: prefKey)
            if !newValue {
                autoHiddenByUs = false
            } else {
                initialized = false
            }
        }
    }

    init() {
        let h = dlopen("/System/Library/PrivateFrameworks/UniversalAccess.framework/UniversalAccess", RTLD_LAZY)
        uaHandle = h
        if let h = h {
            uaIsEnabledFn = dlsym(h, "UAVirtualKeyboardIsEnabled").map { unsafeBitCast($0, to: UAGetFn.self) }
            uaSetEnabledFn = dlsym(h, "UAVirtualKeyboardSetEnabled").map { unsafeBitCast($0, to: UASetFn.self) }
        } else {
            uaIsEnabledFn = nil
            uaSetEnabledFn = nil
        }
    }

    func isVirtualKeyboardEnabled() -> Bool {
        return uaIsEnabledFn?() ?? false
    }

    func setVirtualKeyboardEnabled(_ enabled: Bool) {
        uaSetEnabledFn?(enabled)
    }

    func toggleManual() {
        let next = !isVirtualKeyboardEnabled()
        autoHiddenByUs = false
        setVirtualKeyboardEnabled(next)
    }

    func detectPhysicalKeyboards() -> (pogo: Bool, external: [String]) {
        // 1. Authoritative Pogo Magnetic Keyboard attach status from JinghuPogo.cpp sysctl (att=1)
        let pogoRaw = readSysctlString("kern.jinghu_pogo_status") ?? ""
        let pogo = pogoRaw.contains("att=1")

        // 2. Real external USB / Bluetooth HID keyboards (strictly exclude Virtual / Offline probe / WN8030 placeholder)
        var names: [String] = []
        var seen = Set<String>()
        if let matching = IOServiceMatching("IOHIDDevice") {
            var iter: io_iterator_t = 0
            if IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) == KERN_SUCCESS {
                defer { IOObjectRelease(iter) }
                while true {
                    let obj = IOIteratorNext(iter)
                    if obj == 0 { break }
                    defer { IOObjectRelease(obj) }
                    var propsRef: Unmanaged<CFMutableDictionary>?
                    guard IORegistryEntryCreateCFProperties(obj, &propsRef, kCFAllocatorDefault, 0) == KERN_SUCCESS,
                          let props = propsRef?.takeRetainedValue() as? [String: Any] else { continue }

                    let transport = (props["Transport"] as? String) ?? ""
                    let transportLow = transport.lowercased()
                    let isUsbOrBt = (transportLow == "usb") || transportLow.contains("bluetooth")
                    if !isUsbOrBt { continue }

                    if (props["Built-In"] as? Bool) == true { continue }

                    let product = (props["Product"] as? String) ?? "外接键盘"
                    let prodLow = product.lowercased()
                    if prodLow.contains("offline hid") || prodLow.contains("virtual") ||
                       prodLow.contains("focus pen") || prodLow.contains("wn8030") {
                        continue
                    }

                    let page = (props["PrimaryUsagePage"] as? Int) ?? 0
                    let usage = (props["PrimaryUsage"] as? Int) ?? 0
                    var isKeyboard = (page == 1 && usage == 6)
                    if !isKeyboard, let pairs = props["DeviceUsagePairs"] as? [[String: Any]] {
                        for pair in pairs {
                            if (pair["DeviceUsagePage"] as? Int) == 1 && (pair["DeviceUsage"] as? Int) == 6 {
                                isKeyboard = true
                                break
                            }
                        }
                    }
                    if isKeyboard && !seen.contains(product) {
                        seen.insert(product)
                        names.append(product)
                    }
                }
            }
        }
        return (pogo, names)
    }

    func sync() {
        let det = detectPhysicalKeyboards()
        pogoAttached = det.pogo
        externalKeyboardNames = det.external
        let hasPhysical = det.pogo || !det.external.isEmpty

        // Never interfere with lockscreen virtual keyboard while console is locked
        if isConsoleLocked() { return }

        guard autoHideEnabled else {
            lastHasPhysical = hasPhysical
            initialized = true
            return
        }

        if !initialized || hasPhysical != lastHasPhysical {
            if hasPhysical {
                if isVirtualKeyboardEnabled() {
                    autoHiddenByUs = true
                    setVirtualKeyboardEnabled(false)
                }
            } else if initialized && autoHiddenByUs {
                setVirtualKeyboardEnabled(true)
                autoHiddenByUs = false
            }
            initialized = true
            lastHasPhysical = hasPhysical
        }
    }

    var summaryText: String {
        if pogoAttached && !externalKeyboardNames.isEmpty {
            return "Pogo 磁吸键盘 + \(externalKeyboardNames.joined(separator: ", "))"
        } else if pogoAttached {
            return "小米 Pogo 磁吸键盘已连接"
        } else if !externalKeyboardNames.isEmpty {
            return "外接键盘：\(externalKeyboardNames.joined(separator: ", "))"
        } else {
            return "未连接物理键盘（平板触控模式）"
        }
    }
}

// MARK: - In-App APFS Storage Expansion (SHNGDATA v2 200G+ Support)

private struct StorageExpansionInfo {
    var mountPoint: String = "/System/Volumes/Data"
    var containerDisk: String = ""
    var physStore: String = ""
    var physWhole: String = ""
    var currentTotalBytes: UInt64 = 0
    var availBytes: UInt64 = 0
    var wholeDiskBytes: UInt64 = 0

    var expandableBytes: UInt64 {
        let tolerance: UInt64 = 536_870_912 // 512 MiB GPT/alignment slack
        guard wholeDiskBytes > currentTotalBytes + tolerance else { return 0 }
        return wholeDiskBytes - currentTotalBytes
    }

    var canExpand: Bool { expandableBytes > 0 && !containerDisk.isEmpty }
    var currentGiB: Double { Double(currentTotalBytes) / 1_073_741_824.0 }
    var availGiB: Double { Double(availBytes) / 1_073_741_824.0 }
    var wholeGiB: Double { Double(wholeDiskBytes) / 1_073_741_824.0 }
    var expandableGiB: Double { Double(expandableBytes) / 1_073_741_824.0 }
}

private final class StorageExpansionManager {
    private static func runCapture(_ path: String, args: [String]) -> (Int32, String) {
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
            return (p.terminationStatus, String(data: data, encoding: .utf8) ?? "")
        } catch {
            return (-1, "")
        }
    }

    private static func extractRegex(_ text: String, pattern: String) -> String? {
        guard let re = try? NSRegularExpression(pattern: pattern, options: [.anchorsMatchLines]),
              let m = re.firstMatch(in: text, range: NSRange(text.startIndex..., in: text)),
              m.numberOfRanges >= 2,
              let r = Range(m.range(at: 1), in: text) else { return nil }
        return String(text[r]).trimmingCharacters(in: .whitespacesAndNewlines)
    }

    static func probe() -> StorageExpansionInfo {
        var info = StorageExpansionInfo()
        let mount = FileManager.default.fileExists(atPath: "/System/Volumes/Data") ? "/System/Volumes/Data" : "/"
        info.mountPoint = mount

        // Live statfs capacity (never fooled by synthesized Disk Size!)
        var st = statfs()
        var dfBytes: UInt64 = 0
        if statfs(mount, &st) == 0 {
            dfBytes = UInt64(st.f_blocks) * UInt64(st.f_bsize)
            info.availBytes = UInt64(st.f_bavail) * UInt64(st.f_bsize)
        }

        let (_, infoData) = runCapture("/usr/sbin/diskutil", args: ["info", mount])
        let container = extractRegex(infoData, pattern: #"Part of Whole:\s*(\S+)"#) ?? ""
        info.containerDisk = container
        if container.isEmpty {
            info.currentTotalBytes = dfBytes
            return info
        }

        let (_, apfsList) = runCapture("/usr/sbin/diskutil", args: ["apfs", "list", container])
        let physStore = extractRegex(apfsList, pattern: #"APFS Physical Store Disk:\s*(\S+)"#)
            ?? extractRegex(infoData, pattern: #"APFS Physical Store:\s*(\S+)"#)
            ?? ""
        info.physStore = physStore

        var physWhole = ""
        if !physStore.isEmpty {
            let (_, psInfo) = runCapture("/usr/sbin/diskutil", args: ["info", physStore])
            physWhole = extractRegex(psInfo, pattern: #"Part of Whole:\s*(\S+)"#) ?? physStore
        }
        info.physWhole = physWhole

        let volContBytes = extractRegex(infoData, pattern: #"Container Total Space:.*?\((\d+)\s+Bytes\)"#).flatMap(UInt64.init) ?? 0
        let apfsCeilBytes = extractRegex(apfsList, pattern: #"Capacity Ceiling\):\s*(\d+)\s+B\b"#).flatMap(UInt64.init) ?? 0

        // Take minimum positive capacity among statfs, Container Total Space, and Capacity Ceiling
        var minCont: UInt64 = 0
        for cand in [dfBytes, volContBytes, apfsCeilBytes] where cand > 0 {
            if minCont == 0 || cand < minCont { minCont = cand }
        }
        info.currentTotalBytes = minCont

        if !physWhole.isEmpty {
            let (_, wholeInfo) = runCapture("/usr/sbin/diskutil", args: ["info", physWhole])
            info.wholeDiskBytes = extractRegex(wholeInfo, pattern: #"(?:Disk Size|Total Size):.*?\((\d+)\s+Bytes\)"#).flatMap(UInt64.init) ?? 0
        }
        return info
    }

    static func expandElevated(info: StorageExpansionInfo, completion: @escaping (Result<StorageExpansionInfo, Error>) -> Void) {
        let container = info.containerDisk
        let physStore = info.physStore
        let beforeBytes = info.currentTotalBytes
        let wholeBytes = info.wholeDiskBytes
        guard !container.isEmpty else {
            completion(.failure(NSError(domain: "JinghuStorage", code: 1, userInfo: [NSLocalizedDescriptionKey: "未识别到 APFS 容器盘符"])))
            return
        }

        // Mirrors verified expand_macos_storage.sh (v1.0.10 hotfix): resize container, fallback to Physical Store if df did not grow
        var shellLines: [String] = [
            "set -u",
            "RESIZE_OK=0",
            "/usr/sbin/diskutil apfs resizeContainer \(shellSingleQuote(container)) 0 && RESIZE_OK=1 || true",
            "AFTER_DF=$(df -k \(shellSingleQuote(info.mountPoint)) | awk 'NR==2{printf \"%.0f\", $2*1024.0}')",
        ]
        if !physStore.isEmpty && physStore != container {
            shellLines.append(
                "if [ \"$RESIZE_OK\" = \"0\" ] || [ \"${AFTER_DF:-0}\" -le \(beforeBytes) ] && [ $(( \(wholeBytes) - ${AFTER_DF:-0} )) -gt 536870912 ]; then /usr/sbin/diskutil apfs resizeContainer \(shellSingleQuote(physStore)) 0; fi"
            )
        } else {
            shellLines.append("if [ \"$RESIZE_OK\" = \"0\" ]; then exit 1; fi")
        }
        let shellCmd = shellLines.joined(separator: "; ")
        let appleScript = "do shell script \"\(appleScriptEscape(shellCmd))\" with administrator privileges with prompt \"Pad 7 Ultra 硬件助手需要管理员权限在线无损补全 APFS 储存空间（零丢数据、无需重启）。\""

        DispatchQueue.global(qos: .userInitiated).async {
            let p = Process()
            p.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
            p.arguments = ["-e", appleScript]
            let outPipe = Pipe(), errPipe = Pipe()
            p.standardOutput = outPipe; p.standardError = errPipe
            do {
                try p.run()
                let outStr = String(data: outPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
                let errStr = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
                p.waitUntilExit()
                let afterInfo = Self.probe()
                DispatchQueue.main.async {
                    if p.terminationStatus == 0 {
                        completion(.success(afterInfo))
                    } else {
                        let combined = (errStr + "\n" + outStr).trimmingCharacters(in: .whitespacesAndNewlines)
                        let canceled = combined.contains("-128") || combined.localizedCaseInsensitiveContains("User canceled")
                        let msg = canceled ? "已取消管理员授权，未对磁盘做任何修改。" : "扩容执行失败：\(combined)"
                        completion(.failure(NSError(domain: "JinghuStorage", code: Int(p.terminationStatus), userInfo: [NSLocalizedDescriptionKey: msg])))
                    }
                }
            } catch {
                DispatchQueue.main.async { completion(.failure(error)) }
            }
        }
    }
}

// MARK: - Embedded Xiaomi Focus Pen (M80P / P81C) BLE & Dock Controller

private func cbDynKey(_ sym: String) -> String? {
    guard let ptr = dlsym(UnsafeMutableRawPointer(bitPattern: -2), sym) else { return nil }
    return ptr.assumingMemoryBound(to: Unmanaged<NSString>?.self).pointee?.takeUnretainedValue() as String?
}

private final class FocusPenController: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    private var cm: CBCentralManager?
    private var activePeripheral: CBPeripheral?
    private var cachedPeripheral: CBPeripheral?
    private var autoConnectAttempted = false
    private let defaultKnownPenUUID = "998020E3-1358-4572-EFFD-FC9E2F537C9A"

    var statusText: String = "等待解锁后初始化蓝牙…"
    var connectedBattery: Int? = nil
    var logLines: [String] = []
    var onStateChanged: (() -> Void)?

    override init() {
        super.init()
        let dnc = DistributedNotificationCenter.default()
        dnc.addObserver(self, selector: #selector(onSessionReady),
                        name: Notification.Name("com.apple.screenIsUnlocked"), object: nil)
        NSWorkspace.shared.notificationCenter.addObserver(
            self, selector: #selector(onSessionReady),
            name: NSWorkspace.sessionDidBecomeActiveNotification, object: nil)
    }

    func startIfUnlocked() {
        if isConsoleLocked() {
            statusText = "锁屏中，解锁桌面后自动连接 Focus Pen…"
            appendLog("Console locked at launch; deferring CoreBluetooth init")
        } else {
            initCentralManager()
        }
    }

    @objc func onSessionReady() {
        if isConsoleLocked() { return }
        if cm == nil || cm?.state == .unauthorized {
            appendLog("Desktop active: initializing CoreBluetooth for Focus Pen")
            initCentralManager()
        }
    }

    private func appendLog(_ s: String) {
        let df = DateFormatter(); df.dateFormat = "HH:mm:ss"
        let line = "[\(df.string(from: Date()))] \(s)"
        logLines.append(line)
        if logLines.count > 80 { logLines.removeFirst(logLines.count - 80) }
        DispatchQueue.main.async { self.onStateChanged?() }
    }

    private func initCentralManager() {
        let mgr = CBCentralManager(delegate: self, queue: nil)
        cm = mgr
        let sel = NSSelectorFromString("sharedPairingAgent")
        if mgr.responds(to: sel), let pa = mgr.perform(sel)?.takeUnretainedValue() as? NSObject {
            let setDel = NSSelectorFromString("setDelegate:")
            if pa.responds(to: setDel) { _ = pa.perform(setDel, with: self) }
        }
    }

    private func buildConnectOpts() -> [String: Any] {
        var opts: [String: Any] = [
            CBConnectPeripheralOptionNotifyOnConnectionKey: true,
            CBConnectPeripheralOptionNotifyOnDisconnectionKey: true,
            CBConnectPeripheralOptionNotifyOnNotificationKey: true
        ]
        if let k = cbDynKey("CBConnectPeripheralOptionDoNotDisconnectOnEncryptionFailure") { opts[k] = true }
        if let k = cbDynKey("CBConnectPeripheralOptionResetDisconnectionHistory") { opts[k] = true }
        if let k = cbDynKey("CBConnectPeripheralOptionConnectionCompleteAfterPoll") { opts[k] = false }
        if let k = cbDynKey("CBConnectPeripheralOptionEnableTransportBridgingKey") { opts[k] = false }
        return opts
    }

    private func pairingAgent() -> NSObject? {
        guard let cm = cm else { return nil }
        let sel = NSSelectorFromString("sharedPairingAgent")
        guard cm.responds(to: sel) else { return nil }
        return cm.perform(sel)?.takeUnretainedValue() as? NSObject
    }

    private func pairJustWorks(_ p: CBPeripheral) {
        guard let agent = pairingAgent() else { return }
        let sOpt = NSSelectorFromString("pairPeer:options:")
        var opts: [String: Any] = [:]
        if let k = cbDynKey("CBPairingOptionsUseMITMAuthentication") { opts[k] = false }
        if let k = cbDynKey("CBPairingOptionsDistributeIRK") { opts[k] = true }
        if let k = cbDynKey("CBMsgArgPairingOptionsDisableCTKD") { opts[k] = true }
        if agent.responds(to: sOpt), !opts.isEmpty, let imp = agent.method(for: sOpt) {
            typealias Fn = @convention(c) (AnyObject, Selector, AnyObject, AnyObject) -> Void
            unsafeBitCast(imp, to: Fn.self)(agent, sOpt, p, opts as NSDictionary)
            appendLog("Just-Works pairPeer:options: triggered")
            return
        }
        let s = NSSelectorFromString("pairPeer:")
        if agent.responds(to: s) { _ = agent.perform(s, with: p) }
    }

    func connectKnownPen(auto: Bool = false) {
        guard let cm = cm, cm.state == .poweredOn else {
            statusText = "蓝牙未就绪或未授权（请检查系统设置 → 隐私与安全性 → 蓝牙）"
            onStateChanged?()
            return
        }
        let uStr = UserDefaults.standard.string(forKey: "KnownFocusPenUUID") ?? defaultKnownPenUUID
        guard let u = UUID(uuidString: uStr) else { return }
        let list = cm.retrievePeripherals(withIdentifiers: [u])
        if let p = list.first {
            cachedPeripheral = p
            if !auto || activePeripheral == nil {
                activePeripheral = p
                p.delegate = self
                statusText = "已挂起直连监听 \(p.name ?? "Focus Pen")（唤醒笔即秒连）…"
                appendLog("PENDING_CONNECT \(p.identifier.uuidString)")
                cm.connect(p, options: buildConnectOpts())
            }
        } else if !auto {
            rescan()
        }
        onStateChanged?()
    }

    func rescan() {
        guard let cm = cm, cm.state == .poweredOn else { return }
        autoConnectAttempted = false
        cm.stopScan()
        cm.scanForPeripherals(withServices: nil, options: [CBCentralManagerScanOptionAllowDuplicatesKey: false])
        statusText = "正在扫描 Xiaomi Focus Pen (20s)…"
        appendLog("Started 20s BLE scan")
        DispatchQueue.main.asyncAfter(deadline: .now() + 20.0) { [weak self] in
            guard let self = self, let cm = self.cm, cm.isScanning else { return }
            cm.stopScan()
            self.appendLog("Auto-stopped BLE scan after 20s (pending connect remains active)")
        }
    }

    func forcePair() {
        guard let p = activePeripheral ?? cachedPeripheral else {
            appendLog("无已连接或已缓存的 Focus Pen")
            return
        }
        if let agent = pairingAgent() {
            let unpair = NSSelectorFromString("unpairPeer:")
            if agent.responds(to: unpair) { _ = agent.perform(unpair, with: p) }
        }
        pairJustWorks(p)
        statusText = "正在发起 Just-Works 安全配对 (0x1812)…"
        onStateChanged?()
    }

    func disconnect() {
        if let p = activePeripheral {
            cm?.cancelPeripheralConnection(p)
            activePeripheral = nil
            autoConnectAttempted = false
            statusText = "已断开 Focus Pen"
            appendLog("Disconnected")
        }
    }

    func setDockTxMode(_ mode: Int32, desc: String) {
        var val = mode
        let rc = sysctlbyname("kern.jinghu_dock_tx", nil, nil, &val, MemoryLayout<Int32>.size)
        if rc == 0 {
            statusText = "磁吸笔座：\(desc) 已下发"
            appendLog("DOCK_TX mode=\(mode) (\(desc)) -> OK")
        } else {
            let err = errno
            let reason = (err == EACCES) ? "请先把笔磁吸贴合到平板顶部笔座" : "errno=\(err)"
            statusText = "磁吸笔座未启动：\(reason)"
            appendLog("DOCK_TX mode=\(mode) FAILED (\(reason))")
        }
        onStateChanged?()
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        appendLog("CBCentralManager state=\(central.state.rawValue)")
        switch central.state {
        case .poweredOn:
            statusText = "蓝牙已就绪 · 自动监听 Xiaomi Focus Pen"
            connectKnownPen(auto: true)
            rescan()
        case .unauthorized:
            statusText = "蓝牙权限未授予：请在「系统设置 → 隐私与安全性 → 蓝牙」中允许 JinghuStatus"
        case .poweredOff:
            statusText = "蓝牙未开启"
        default:
            statusText = "蓝牙状态 \(central.state.rawValue)"
        }
        onStateChanged?()
    }

    func centralManager(_ central: CBCentralManager, didDiscover p: CBPeripheral,
                        advertisementData adv: [String: Any], rssi RSSI: NSNumber) {
        let name = (p.name ?? (adv[CBAdvertisementDataLocalNameKey] as? String) ?? "").lowercased()
        let svcs = (adv[CBAdvertisementDataServiceUUIDsKey] as? [CBUUID])?.map { $0.uuidString.uppercased() } ?? []
        let exact = name.contains("focus pen") || name.contains("xiaomi stylus") || svcs.contains("FEF5")
        if exact && !autoConnectAttempted && activePeripheral?.state != .connected {
            autoConnectAttempted = true
            UserDefaults.standard.set(p.identifier.uuidString, forKey: "KnownFocusPenUUID")
            activePeripheral = p
            cachedPeripheral = p
            p.delegate = self
            central.stopScan()
            statusText = "发现 \(p.name ?? "Focus Pen")，正在连接…"
            appendLog("AUTO_CONNECT \(p.identifier.uuidString) rssi=\(RSSI)")
            central.connect(p, options: buildConnectOpts())
        }
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        central.stopScan()
        statusText = "已连接 \(peripheral.name ?? "Focus Pen") · 正在同步服务…"
        appendLog("CONNECTED \(peripheral.identifier.uuidString)")
        peripheral.delegate = self
        if let agent = pairingAgent() {
            let sel = NSSelectorFromString("isPeerPaired:")
            if agent.responds(to: sel), let imp = agent.method(for: sel) {
                typealias Fn = @convention(c) (AnyObject, Selector, AnyObject) -> ObjCBool
                if !unsafeBitCast(imp, to: Fn.self)(agent, sel, peripheral).boolValue {
                    pairJustWorks(peripheral)
                }
            }
        }
        peripheral.discoverServices(nil)
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        activePeripheral = nil
        autoConnectAttempted = false
        statusText = "Focus Pen 已断开，挂起等待重连…"
        appendLog("DISCONNECTED: \(error?.localizedDescription ?? "normal")")
        connectKnownPen(auto: true)
    }

    @objc(pairingAgent:didRequestPairingForPeer:type:passkey:)
    func pairingAgentDidRequestPairing(_ agent: AnyObject, peer: AnyObject, type: Int, passkey: NSNumber?) {
        let sel = NSSelectorFromString("respondToPairingRequest:type:accept:data:")
        guard let a = agent as? NSObject, a.responds(to: sel), let imp = a.method(for: sel) else { return }
        typealias Fn = @convention(c) (AnyObject, Selector, AnyObject, Int, ObjCBool, AnyObject?) -> Void
        unsafeBitCast(imp, to: Fn.self)(a, sel, peer, type, ObjCBool(true), nil)
        appendLog("PAIR_REQ accepted (type=\(type))")
    }

    @objc(pairingAgent:peerDidCompletePairing:)
    func pairingAgentPeerDidCompletePairing(_ agent: AnyObject, peer: AnyObject) {
        statusText = "安全配对完成 (enc=1) · Focus Pen 已就绪"
        appendLog("PAIR_COMPLETE OK")
        activePeripheral?.discoverServices(nil)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        for s in peripheral.services ?? [] { peripheral.discoverCharacteristics(nil, for: s) }
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        for c in service.characteristics ?? [] {
            let u = c.uuid.uuidString.uppercased()
            if c.properties.contains(.read) && ["2A19", "2A50"].contains(u) { peripheral.readValue(for: c) }
            if c.properties.contains(.notify) || c.properties.contains(.indicate) { peripheral.setNotifyValue(true, for: c) }
        }
        statusText = "Focus Pen 已连接就绪" + (connectedBattery.map { " · 电量 \($0)%" } ?? "")
        onStateChanged?()
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        if characteristic.uuid.uuidString.uppercased() == "2A19", let pct = characteristic.value?.first {
            connectedBattery = Int(pct)
            statusText = "已连接 \(peripheral.name ?? "Focus Pen") · 电量 \(pct)%"
            onStateChanged?()
        }
    }
}

// MARK: - Low-Level System / IOKit / Sysctl Readers (Zero sudo required)

private func readSysctlString(_ name: String) -> String? {
    var size: Int = 0
    guard sysctlbyname(name, nil, &size, nil, 0) == 0, size > 0 else { return nil }
    var buf = [CChar](repeating: 0, count: size + 1)
    guard sysctlbyname(name, &buf, &size, nil, 0) == 0 else { return nil }
    return String(cString: buf).trimmingCharacters(in: .whitespacesAndNewlines)
}

private func readSysctlInt32(_ name: String) -> Int32? {
    var val: Int32 = 0
    var size = MemoryLayout<Int32>.size
    guard sysctlbyname(name, &val, &size, nil, 0) == 0 else { return nil }
    return val
}

private func readSysctlUInt64(_ name: String) -> UInt64? {
    var val: UInt64 = 0
    var size = MemoryLayout<UInt64>.size
    guard sysctlbyname(name, &val, &size, nil, 0) == 0 else { return nil }
    return val
}

private func readIORegProperties(className: String) -> [String: Any] {
    guard let match = IOServiceMatching(className) else { return [:] }
    let svc = IOServiceGetMatchingService(kIOMainPortDefault, match)
    guard svc != 0 else { return [:] }
    defer { IOObjectRelease(svc) }
    var props: Unmanaged<CFMutableDictionary>?
    guard IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS,
          let dict = props?.takeRetainedValue() as? [String: Any] else {
        return [:]
    }
    return dict
}

private func readIORegNamedProperty(serviceName: String, key: String) -> Any? {
    guard let match = IOServiceNameMatching(serviceName) else { return nil }
    let svc = IOServiceGetMatchingService(kIOMainPortDefault, match)
    guard svc != 0 else { return nil }
    defer { IOObjectRelease(svc) }
    return IORegistryEntryCreateCFProperty(svc, key as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue()
}

private func readNetworkBytes() -> (rx: UInt64, tx: UInt64, en0Ip: String?) {
    var ifaddrPtr: UnsafeMutablePointer<ifaddrs>?
    guard getifaddrs(&ifaddrPtr) == 0, let first = ifaddrPtr else { return (0, 0, nil) }
    defer { freeifaddrs(ifaddrPtr) }
    var rx: UInt64 = 0
    var tx: UInt64 = 0
    var ip: String?
    var ptr: UnsafeMutablePointer<ifaddrs>? = first
    while let cur = ptr {
        let name = String(cString: cur.pointee.ifa_name)
        if name.hasPrefix("en") {
            if let sa = cur.pointee.ifa_addr {
                if sa.pointee.sa_family == UInt8(AF_LINK), let data = cur.pointee.ifa_data {
                    let ifd = data.assumingMemoryBound(to: if_data.self).pointee
                    rx &+= UInt64(ifd.ifi_ibytes)
                    tx &+= UInt64(ifd.ifi_obytes)
                } else if sa.pointee.sa_family == UInt8(AF_INET) && ip == nil {
                    var host = [CChar](repeating: 0, count: Int(NI_MAXHOST))
                    if getnameinfo(sa, socklen_t(sa.pointee.sa_len), &host, socklen_t(host.count), nil, 0, NI_NUMERICHOST) == 0 {
                        let s = String(cString: host)
                        if !s.hasPrefix("169.254.") && s != "127.0.0.1" { ip = s }
                    }
                }
            }
        }
        ptr = cur.pointee.ifa_next
    }
    return (rx, tx, ip)
}

private func readMemoryStats() -> (usedGB: Double, totalGB: Double, pct: Double) {
    let total = Double(ProcessInfo.processInfo.physicalMemory)
    var count = mach_msg_type_number_t(MemoryLayout<vm_statistics64_data_t>.stride / MemoryLayout<integer_t>.stride)
    var vmStat = vm_statistics64()
    let kr = withUnsafeMutablePointer(to: &vmStat) {
        $0.withMemoryRebound(to: integer_t.self, capacity: Int(count)) {
            host_statistics64(mach_host_self(), HOST_VM_INFO64, $0, &count)
        }
    }
    guard kr == KERN_SUCCESS else { return (0, total / 1_073_741_824.0, 0) }
    let page = Double(vm_kernel_page_size)
    let used = Double(vmStat.active_count + vmStat.wire_count + vmStat.compressor_page_count) * page
    let usedGB = used / 1_073_741_824.0
    let totalGB = total / 1_073_741_824.0
    return (usedGB, totalGB, min(100.0, max(0.0, (used / total) * 100.0)))
}

private func readCpuLoadAvg() -> (Double, Double, Double) {
    var loads = [Double](repeating: 0, count: 3)
    if getloadavg(&loads, 3) == 3 {
        return (loads[0], loads[1], loads[2])
    }
    return (0, 0, 0)
}

private func readUptimeString() -> String {
    var bt = timeval()
    var sz = MemoryLayout<timeval>.size
    var mib: [Int32] = [CTL_KERN, KERN_BOOTTIME]
    guard sysctl(&mib, 2, &bt, &sz, nil, 0) == 0 else { return "--" }
    let sec = max(0, Int(Date().timeIntervalSince1970) - bt.tv_sec)
    let h = sec / 3600
    let m = (sec % 3600) / 60
    let s = sec % 60
    if h > 0 { return String(format: "%dh %02dm", h, m) }
    return String(format: "%dm %02ds", m, s)
}

private func readAudioOutputName() -> String {
    var devId = AudioDeviceID(0)
    var propSize = UInt32(MemoryLayout<AudioDeviceID>.size)
    var addr = AudioObjectPropertyAddress(
        mSelector: kAudioHardwarePropertyDefaultOutputDevice,
        mScope: kAudioObjectPropertyScopeGlobal,
        mElement: kAudioObjectPropertyElementMain
    )
    guard AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &propSize, &devId) == noErr,
          devId != 0 else { return "未检测到音频设备" }
    var name: CFString = "" as CFString
    propSize = UInt32(MemoryLayout<CFString>.size)
    var nameAddr = AudioObjectPropertyAddress(
        mSelector: kAudioObjectPropertyName,
        mScope: kAudioObjectPropertyScopeGlobal,
        mElement: kAudioObjectPropertyElementMain
    )
    if AudioObjectGetPropertyData(devId, &nameAddr, 0, nil, &propSize, &name) == noErr {
        return name as String
    }
    return "音频输出已就绪"
}

private func readDisplayInfo() -> (w: Int, h: Int, lw: Int, lh: Int, hz: Double) {
    let did = CGMainDisplayID()
    guard let mode = CGDisplayCopyDisplayMode(did) else { return (3200, 2136, 1600, 1068, 120.0) }
    return (mode.pixelWidth, mode.pixelHeight, mode.width, mode.height, mode.refreshRate)
}

// MARK: - Live Telemetry Snapshot Model

private enum CheckLevel {
    case ok, warn, fail
    var color: NSColor {
        switch self {
        case .ok:   return NSColor(red: 0.19, green: 0.82, blue: 0.35, alpha: 1.0)
        case .warn: return NSColor(red: 1.00, green: 0.62, blue: 0.04, alpha: 1.0)
        case .fail: return NSColor(red: 1.00, green: 0.27, blue: 0.23, alpha: 1.0)
        }
    }
    var badge: String {
        switch self {
        case .ok:   return "正常"
        case .warn: return "待机"
        case .fail: return "异常"
        }
    }
}

private struct SubsystemItem {
    let icon: String
    let title: String
    let summary: String
    let detail: String
    let level: CheckLevel
}

private struct TelemetrySnapshot {
    var timestamp = Date()
    // Display
    var dispPxW = 3200
    var dispPxH = 2136
    var dispLogW = 1600
    var dispLogH = 1068
    var dispHz = 120.0
    var tbuFlips: UInt64 = 0
    var tbuSkips: UInt64 = 0
    var tbuFaults: Int = 0
    var brightnessPct: Int = 50
    // DVFS & CPU/GPU/DDR
    var dvfsTier: Int = 1
    var pmRegime: Int = 1
    var socTempC: Int = 0
    var cpuMhz: [Int] = [1411, 1536, 2083, 2592]
    var gpuMhz: Int = 806
    var ddrMbps: Int = 6400
    var schedName: String = "edge"
    var perfLevels: Int = 3
    var loadAvg: (Double, Double, Double) = (0, 0, 0)
    var uptimeStr: String = "--"
    // XNU Sched V3 + VmUnnest V2 + 120Hz VSYNC Deadline V3
    var xnuV3Raw: String = ""
    var schedUpMig: UInt64 = 0
    var schedEBlock: UInt64 = 0
    var schedPRot: UInt64 = 0
    var dlOk: UInt64 = 0
    var dlLate: UInt64 = 0
    var dlMiss: UInt64 = 0
    var dlHwUsed: UInt64 = 0
    var dlMinMarginUs: Int = 0
    var dlPeriodUs: Int = 0
    // Bluetooth v2.7g-heal
    var btStatusRaw: String = ""
    var btReady: Bool = false
    var btRecoveries: Int = 0
    var btBdAddr: String = ""
    // Mali GPU
    var metalName: String = "ARM Immortalis-G925 MC16"
    var maliTpc: Int = 1
    var maliJobIrqs: UInt64 = 0
    var maliStorms: Int = 0
    var maliDirtySync: UInt64 = 0
    var maliSeedSkips: UInt64 = 0
    var maliDrainUs: Int = 400
    var metalMaxWorkingSetMB: Int = 768
    // VDEC
    var vdecReady = false
    var vdecHwOn = false
    var vdecClkMhz = 0
    var vdecPoffCount = 0
    var vdecOkFrames = 0
    var vdecErrFrames = 0
    var vdecArenaStr = ""
    var vdecRaw = ""
    // Battery & Charging
    var battSoc = 0
    var battMv = 0
    var battMa = 0
    var battWatts = 0.0
    var battTempC = 0.0
    var battCharging = false
    var battExtConnected = false
    var cpDiag = ""
    // Memory & Network
    var memUsedGB = 0.0
    var memTotalGB = 12.0
    var memPct = 0.0
    var netRxBytes: UInt64 = 0
    var netTxBytes: UInt64 = 0
    var netRxKBps = 0.0
    var netTxKBps = 0.0
    var wifiIp: String?
    // Peripherals
    var touchClkKhz = 0
    var audioDevice = ""
    var stylusRaw = ""
    var dpRaw = ""
    var npuRaw = ""
    var fpHudState = ""
    var fpDaemonAlive = false
    var perfDiagRaw = ""
    // Storage & Physical Keyboard
    var storageInfo = StorageExpansionInfo()
    var pogoAttached = false
    var extKeyboards: [String] = []
    var virtualKbdEnabled = false
}

private final class TelemetryCollector {
    private var prevRx: UInt64 = 0
    private var prevTx: UInt64 = 0
    private var prevNetTime: Date?
    private let metalDev: MTLDevice? = MTLCreateSystemDefaultDevice()

    func collect() -> TelemetrySnapshot {
        var s = TelemetrySnapshot()
        s.timestamp = Date()

        let disp = readDisplayInfo()
        s.dispPxW = disp.w; s.dispPxH = disp.h
        s.dispLogW = disp.lw; s.dispLogH = disp.lh
        s.dispHz = disp.hz

        s.schedName = readSysctlString("kern.sched") ?? "edge"
        s.perfLevels = Int(readSysctlInt32("hw.nperflevels") ?? 3)
        s.loadAvg = readCpuLoadAvg()
        s.uptimeStr = readUptimeString()
        s.maliDrainUs = Int(readSysctlInt32("kern.jinghu_mali_drain_us") ?? 400)

        if let dev = metalDev {
            s.metalName = dev.name
            s.metalMaxWorkingSetMB = Int(dev.recommendedMaxWorkingSetSize / (1024 * 1024))
        }

        // Parse jinghu-perf-diag and jinghu-xnu-v3 from backlight IOService
        let blProps = readIORegProperties(className: "AppleARMBacklight")
        if let diag = blProps["jinghu-perf-diag"] as? String {
            s.perfDiagRaw = diag
            parsePerfDiag(diag, into: &s)
        }
        if let xv3 = blProps["jinghu-xnu-v3"] as? String {
            s.xnuV3Raw = xv3
            parseXnuV3(xv3, into: &s)
        }
        if let btRaw = readSysctlString("kern.jinghu_bt_status") {
            s.btStatusRaw = btRaw
            s.btReady = btRaw.contains("stage=READY")
            s.btRecoveries = extractInt(btRaw, pattern: #"rec=(\d+)"#) ?? 0
            if let r = btRaw.range(of: #"bd=([0-9A-Fa-f:]+)"#, options: .regularExpression) {
                s.btBdAddr = String(btRaw[r].dropFirst(3))
            }
        }
        if let dispParams = blProps["IODisplayParameters"] as? [String: Any],
           let br = dispParams["brightness"] as? [String: Any],
           let val = br["value"] as? Int, let mx = br["max"] as? Int, mx > 0 {
            s.brightnessPct = Int(round(Double(val) * 100.0 / Double(mx)))
        }

        // Battery / 120W Charge Pump from IOPMPowerSource
        let batt = readIORegProperties(className: "IOPMPowerSource")
        s.battSoc = batt["CurrentCapacity"] as? Int ?? 0
        s.battMv = batt["Voltage"] as? Int ?? 0
        s.battMa = batt["Amperage"] as? Int ?? 0
        s.battWatts = Double(s.battMv) * Double(s.battMa) / 1_000_000.0
        if let t = batt["Temperature"] as? Int {
            s.battTempC = Double(t) / 100.0
        }
        s.battCharging = (batt["IsCharging"] as? Bool) ?? false
        s.battExtConnected = (batt["ExternalConnected"] as? Bool) ?? false
        s.cpDiag = batt["CpDiag"] as? String ?? ""

        // VDEC
        if let vdec = readSysctlString("kern.jinghu_vdec_status") {
            s.vdecRaw = vdec
            s.vdecReady = vdec.contains("ready=1")
            s.vdecHwOn = vdec.contains("hw=1")
            s.vdecClkMhz = extractInt(vdec, pattern: #"clk=(\d+)MHz"#) ?? 0
            s.vdecPoffCount = extractInt(vdec, pattern: #"poff=(\d+)"#) ?? 0
            s.vdecOkFrames = extractInt(vdec, pattern: #"dec\(ok=(\d+)"#) ?? 0
            s.vdecErrFrames = extractInt(vdec, pattern: #"err=(\d+)"#) ?? 0
            if let r = vdec.range(of: #"arena=[^\s]+"#, options: .regularExpression) {
                s.vdecArenaStr = String(vdec[r])
            }
        }

        // Stylus, DP & NPU
        s.stylusRaw = readSysctlString("kern.jinghu_stylus_status") ?? ""
        s.dpRaw = readSysctlString("kern.jinghu_dp_status") ?? ""
        s.npuRaw = readSysctlString("kern.jinghu_npu_status") ?? ""

        // Fingerprint HUD & daemon
        if let data = try? Data(contentsOf: URL(fileURLWithPath: "/var/run/jinghu-fp-hud-state")),
           let dict = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
           let st = dict["state"] as? String {
            s.fpHudState = st
        }
        s.fpDaemonAlive = FileManager.default.fileExists(atPath: "/var/db/jinghu-fp/reefs.bin")

        // Memory
        let mem = readMemoryStats()
        s.memUsedGB = mem.usedGB; s.memTotalGB = mem.totalGB; s.memPct = mem.pct

        // Network
        let net = readNetworkBytes()
        s.netRxBytes = net.rx; s.netTxBytes = net.tx; s.wifiIp = net.en0Ip
        if let prevT = prevNetTime {
            let dt = max(0.2, s.timestamp.timeIntervalSince(prevT))
            if net.rx >= prevRx { s.netRxKBps = Double(net.rx - prevRx) / 1024.0 / dt }
            if net.tx >= prevTx { s.netTxKBps = Double(net.tx - prevTx) / 1024.0 / dt }
        }
        prevRx = net.rx; prevTx = net.tx; prevNetTime = s.timestamp

        // Audio
        s.audioDevice = readAudioOutputName()

        return s
    }

    private func parsePerfDiag(_ s: String, into snap: inout TelemetrySnapshot) {
        snap.maliJobIrqs = UInt64(extractInt(s, pattern: #"j=(\d+)"#) ?? 0)
        snap.maliStorms = extractInt(s, pattern: #"s=(\d+)"#) ?? 0
        snap.maliTpc = extractInt(s, pattern: #"tpc=(\d+)"#) ?? 1
        snap.maliDirtySync = UInt64(extractInt(s, pattern: #"ms=(\d+)/"#) ?? 0)
        snap.maliSeedSkips = UInt64(extractInt(s, pattern: #"ms=\d+/(\d+)/"#) ?? 0)
        snap.tbuFlips = UInt64(extractInt(s, pattern: #"tbu=(\d+)"#) ?? 0)
        snap.tbuSkips = UInt64(extractInt(s, pattern: #",sk(\d+),"#) ?? 0)
        snap.tbuFaults = extractInt(s, pattern: #",e(\d+)/"#) ?? 0
        snap.touchClkKhz = extractInt(s, pattern: #"tch=(\d+)/"#) ?? 0
        let tier = extractInt(s, pattern: #"t=(\d+)"#) ?? 1
        snap.dvfsTier = tier
        if let re = try? NSRegularExpression(pattern: #"pm=R(\d+)/c(\d+),(\d+),(\d+),(\d+)/g(\d+)/d(\d+)/u\d+,\d+/s(\d+)C"#),
           let m = re.firstMatch(in: s, range: NSRange(s.startIndex..., in: s)),
           m.numberOfRanges >= 9 {
            func g(_ idx: Int) -> Int? {
                guard let r = Range(m.range(at: idx), in: s) else { return nil }
                return Int(s[r])
            }
            if let reg = g(1), let c0 = g(2), let c1 = g(3), let c2 = g(4), let c3 = g(5),
               let gpu = g(6), let ddr = g(7), let soc = g(8) {
                snap.pmRegime = reg
                snap.cpuMhz = [c0, c1, c2, c3]
                snap.gpuMhz = gpu
                snap.ddrMbps = ddr
                snap.socTempC = soc
                return
            }
        }
        switch tier {
        case 0:
            snap.cpuMhz = [1037, 1200, 1344, 1891]
            snap.gpuMhz = 384
            snap.ddrMbps = 3200
        case 2:
            snap.cpuMhz = [1795, 1891, 3043, 3398]
            snap.gpuMhz = 1200
            snap.ddrMbps = 9600
        default:
            snap.cpuMhz = [1411, 1536, 2083, 2592]
            snap.gpuMhz = 806
            snap.ddrMbps = 6400
        }
    }

    private func parseXnuV3(_ s: String, into snap: inout TelemetrySnapshot) {
        snap.schedUpMig = UInt64(extractInt(s, pattern: #"up=(\d+)"#) ?? 0)
        snap.schedEBlock = UInt64(extractInt(s, pattern: #"eb=(\d+)"#) ?? 0)
        snap.schedPRot = UInt64(extractInt(s, pattern: #"rot=(\d+)"#) ?? 0)
        if let re = try? NSRegularExpression(pattern: #"dl=v3\((\d+)/(\d+)/(\d+),hw=(\d+),m=(\d+),p=(\d+)\)"#),
           let m = re.firstMatch(in: s, range: NSRange(s.startIndex..., in: s)),
           m.numberOfRanges >= 7 {
            func g(_ idx: Int) -> Int {
                guard let r = Range(m.range(at: idx), in: s) else { return 0 }
                return Int(s[r]) ?? 0
            }
            snap.dlOk = UInt64(g(1))
            snap.dlLate = UInt64(g(2))
            snap.dlMiss = UInt64(g(3))
            snap.dlHwUsed = UInt64(g(4))
            snap.dlMinMarginUs = g(5)
            snap.dlPeriodUs = g(6)
        }
    }

    private func extractInt(_ text: String, pattern: String) -> Int? {
        guard let re = try? NSRegularExpression(pattern: pattern),
              let m = re.firstMatch(in: text, range: NSRange(text.startIndex..., in: text)),
              m.numberOfRanges >= 2,
              let r = Range(m.range(at: 1), in: text) else { return nil }
        return Int(text[r])
    }

    func buildSubsystemChecks(_ s: TelemetrySnapshot) -> [SubsystemItem] {
        var items: [SubsystemItem] = []

        // 1. Display & OLED 120Hz
        items.append(SubsystemItem(
            icon: "display",
            title: "14\" OLED 屏幕与零拷贝显示",
            summary: "\(s.dispPxW)×\(s.dispPxH) @ \(Int(round(s.dispHz)))Hz · 亮度 \(s.brightnessPct)%",
            detail: "DPU V21 零拷贝 \(s.tbuFlips) 帧 · 同帧跳过 \(s.tbuSkips) · 故障 \(s.tbuFaults)",
            level: (s.dispHz >= 119.0 && s.tbuFaults == 0) ? .ok : .warn
        ))

        // 2. Mali GPU
        items.append(SubsystemItem(
            icon: "cpu.fill",
            title: "Immortalis-G925 MC16 GPU",
            summary: "Metal V2 · \(s.gpuMhz) MHz · TPC=\(s.maliTpc) · 显存配额 \(s.metalMaxWorkingSetMB)MB",
            detail: "硬件 IRQ \(s.maliJobIrqs) · 风暴 \(s.maliStorms) · 缓存跳过 \(s.maliSeedSkips)",
            level: (s.maliStorms == 0 && s.maliTpc == 1) ? .ok : .warn
        ))

        // 3. VC9000D VDEC
        let vdecState = s.vdecHwOn ? "运行中 (\(s.vdecClkMhz)MHz)" : "3s空闲自动下电 (0MHz · 已休眠\(s.vdecPoffCount)次)"
        let arenaDesc = s.vdecArenaStr.isEmpty ? "DPB 池就绪" : s.vdecArenaStr
        items.append(SubsystemItem(
            icon: "film.fill",
            title: "VC9000D 4K 10-bit 视频硬解",
            summary: s.vdecReady ? "VideoToolbox 原生硬解 · \(vdecState)" : "未就绪",
            detail: "累计硬解 \(s.vdecOkFrames) 帧 · 错误 \(s.vdecErrFrames) · \(arenaDesc)",
            level: (s.vdecReady && s.vdecErrFrames == 0) ? .ok : (s.vdecReady ? .warn : .fail)
        ))

        // 4. XRING O1 10-Core AMP
        let tierName = s.dvfsTier == 0 ? "Tier 0 冷静" : (s.dvfsTier == 2 ? "Tier 2 满血" : "Tier 1 均衡")
        items.append(SubsystemItem(
            icon: "bolt.horizontal.circle.fill",
            title: "玄戒 O1 10核 AMP 调度 & DDR",
            summary: "\(tierName) · X925 \(s.cpuMhz[3])MHz · LPDDR5T \(s.ddrMbps)",
            detail: "调度器 \(s.schedName) (\(s.perfLevels)集群) · 负载 \(String(format: "%.2f / %.2f", s.loadAvg.0, s.loadAvg.1))",
            level: s.perfLevels >= 3 ? .ok : .warn
        ))

        // 5. Battery & 120W Fast Charge
        let pwrSign = s.battWatts >= 0 ? "+" : ""
        let chgStr = s.battCharging ? "充电中" : (s.battExtConnected ? "已接电源" : "电池供电")
        items.append(SubsystemItem(
            icon: s.battCharging ? "battery.100.bolt" : "battery.75",
            title: "电源与 120W 电荷泵快充",
            summary: "\(s.battSoc)% (\(chgStr)) · \(pwrSign)\(String(format: "%.1fW", s.battWatts)) · \(String(format: "%.1f°C", s.battTempC))",
            detail: String(format: "%.2fV / %+d mA · 2S bq27z561 + SC8577", Double(s.battMv)/1000.0, s.battMa),
            level: (s.battTempC < 41.0 && s.battSoc > 0) ? .ok : .warn
        ))

        // 6. Touch
        items.append(SubsystemItem(
            icon: "hand.tap.fill",
            title: "Goodix 7997F 多点触控",
            summary: s.touchClkKhz > 0 ? "SPI \(s.touchClkKhz / 1000).\( (s.touchClkKhz % 1000)/100 ) MHz 全帧模式" : "触控通道在线",
            detail: "10 点电容触控 + 手势 · 触摸瞬时 DVFS 唤醒已接通",
            level: .ok
        ))

        // 7. Wi-Fi 7
        items.append(SubsystemItem(
            icon: "wifi",
            title: "Wi-Fi 7 (MT6639 PCIe)",
            summary: s.wifiIp != nil ? "已连接 · IP \(s.wifiIp!)" : "未连接局域网",
            detail: String(format: "实时 ↓ %.1f KB/s  ↑ %.1f KB/s", s.netRxKBps, s.netTxKBps),
            level: s.wifiIp != nil ? .ok : .warn
        ))

        // 8. 8-Speaker Audio
        items.append(SubsystemItem(
            icon: "hifispeaker.2.fill",
            title: "8 扬声器全景声系统",
            summary: s.audioDevice,
            detail: "4×CS35L43 + 4×CS35L45 + Halo DSP (v1.7-s4 硬件保护)",
            level: s.audioDevice.contains("未检测") ? .warn : .ok
        ))

        // 9. Side Fingerprint
        items.append(SubsystemItem(
            icon: "touchid",
            title: "侧边指纹 (Goodix + MiTEE)",
            summary: s.fpDaemonAlive ? "已录入指纹模板 · 锁屏级联 HUD 已启用" : "未录入模板",
            detail: "HUD 状态: \(s.fpHudState.isEmpty ? "就绪" : s.fpHudState) · SkyLight Level-400 置顶",
            level: s.fpDaemonAlive ? .ok : .warn
        ))

        // 10. Focus Pen & SC9625 Dock
        let dockAttached = s.stylusRaw.contains("dock=1") || s.stylusRaw.contains("attached=1")
        let bleConnected = s.stylusRaw.contains("enc=1") || s.stylusRaw.contains("ble=1")
        let penSummary = bleConnected ? "Focus Pen 蓝牙加密在线" : (dockAttached ? "笔已磁吸在顶部充电槽 (SC9625)" : "笔座待机 (SC9625 六重安全保护)")
        items.append(SubsystemItem(
            icon: "pencil.tip",
            title: "小米焦点触控笔 & SC9625 磁吸座",
            summary: penSummary,
            detail: s.stylusRaw.isEmpty ? "6 颗霍尔磁吸监测 + BLE 压感/按键通道在线" : String(s.stylusRaw.prefix(72)),
            level: (bleConnected || dockAttached) ? .ok : .warn
        ))

        // 11. USB-C / DisplayPort
        let dpActive = s.dpRaw.contains("active=1")
        let dpAtt = s.dpRaw.contains("att=1")
        items.append(SubsystemItem(
            icon: "cable.connector",
            title: "USB-C / DisplayPort Alt-Mode",
            summary: dpActive ? "外接显示器已输出" : (dpAtt ? "USB-C 外设/电源在线 (安全只读探针)" : "端口空闲 (DP 安全默认关闭)"),
            detail: "SC6601A TCPC + HL5281 + PS5169 硬件总线安全受控",
            level: .ok
        ))

        // 12. XRING O1 NPU (6-Core VIP9000 NanoQI MP6, 44 TOPS)
        let npuReady = s.npuRaw.contains("stg=6") || s.npuRaw.contains("stg=3")
        let npuPwr = s.npuRaw.contains("pwr=0x1")
        let npuMatch = s.npuRaw.contains("match=1")
        let npuSummary: String
        if npuPwr && npuMatch {
            npuSummary = "6 核 VIP9000 NanoQI MP6 已上电 · SMMUv3 校验通过"
        } else if npuReady {
            npuSummary = "6 核 VIP9000 NanoQI MP6 (44 TOPS) 就绪 · 低功耗待机"
        } else {
            npuSummary = "NPU 驱动初始化中"
        }
        items.append(SubsystemItem(
            icon: "brain.head.profile",
            title: "玄戒 O1 NPU (VIP9000 MP6 · 44 TOPS)",
            summary: npuSummary,
            detail: "5 档 OPP (177~1200 MHz) · 10 MB VIP-SRAM + 252 KB OCM · PRJ-060 隔离",
            level: npuReady ? .ok : .warn
        ))

        // 13. Memory & Uptime
        items.append(SubsystemItem(
            icon: "memorychip.fill",
            title: "统一内存与系统稳定性",
            summary: String(format: "已用 %.1f / %.2f GB (%.0f%%) · 已运行 %@", s.memUsedGB, s.memTotalGB, s.memPct, s.uptimeStr),
            detail: "macOS 27.3 (26C5035r) · Tri-WOMA 扩展内存 · UFS 持久化数据卷",
            level: s.memPct < 88.0 ? .ok : .warn
        ))

        // 14. Storage (SHNGDATA v2) & Physical Keyboard Auto-Hide
        let st = s.storageInfo
        let storageSummary: String
        let storageDetail: String
        if st.canExpand {
            storageSummary = String(format: "当前 %.1f GiB · 可一键无损扩容 +%.1f GiB", st.currentGiB, st.expandableGiB)
            storageDetail = String(format: "底层 SHNGDATA %.1f GiB · 剩余可用 %.1f GiB（前往「系统更新与存储」一键扩容）", st.wholeGiB, st.availGiB)
        } else if st.currentTotalBytes > 0 {
            storageSummary = String(format: "总容量 %.1f GiB · 可用 %.1f GiB (已用满)", st.currentGiB, st.availGiB)
            let kbdDesc = s.pogoAttached ? "Pogo 键盘已连接" : (s.extKeyboards.isEmpty ? "触控模式" : "外接键盘(\(s.extKeyboards.first ?? ""))")
            storageDetail = "SHNGDATA v2 空间已满载 · 键盘: \(kbdDesc) · 悬浮键盘\(s.virtualKbdEnabled ? "显示" : "隐藏")"
        } else {
            storageSummary = "正在读取 APFS 容器与物理键盘状态…"
            storageDetail = "支持应用内一键无损扩容与外接键盘自动隐藏悬浮键盘"
        }
        items.append(SubsystemItem(
            icon: "internaldrive.fill",
            title: "UFS 储存空间 & 物理键盘联动",
            summary: storageSummary,
            detail: storageDetail,
            level: st.canExpand ? .warn : .ok
        ))

        // 15. Bluetooth 5.4 (MT6639 v2.7g-heal)
        let btSummary: String
        let btDetail: String
        let btLevel: CheckLevel
        if s.btStatusRaw.isEmpty {
            btSummary = "内核蓝牙诊断接口待更新"
            btDetail = "升级至 v1.0.13+ 内核后启用休眠自愈与一键热恢复"
            btLevel = .warn
        } else if s.btReady {
            let healTag = s.btStatusRaw.contains("v2.7g-heal") ? "v2.7g 休眠自愈" : "UART3 4Mbps"
            btSummary = "MT6639 就绪 · \(healTag) · 已自愈 \(s.btRecoveries) 次"
            btDetail = "BD \(s.btBdAddr.isEmpty ? "已就绪" : s.btBdAddr) · 异常可从菜单栏/焦点笔页一键热恢复（不断 Wi-Fi）"
            btLevel = .ok
        } else {
            btSummary = "蓝牙恢复中或待唤醒"
            btDetail = String(s.btStatusRaw.prefix(74))
            btLevel = .warn
        }
        items.append(SubsystemItem(
            icon: "wave.3.right.circle.fill",
            title: "蓝牙 5.4 (MT6639 · 休眠自愈)",
            summary: btSummary,
            detail: btDetail,
            level: btLevel
        ))

        // 16. 120Hz VSYNC Frame Deadline V3 & XNU Sched V3
        let dlTotal = s.dlOk &+ s.dlLate &+ s.dlMiss
        let dlSummary: String
        let dlDetail: String
        if dlTotal > 0 {
            let onTimePct = Double(s.dlOk) * 100.0 / Double(dlTotal)
            let hzStr = s.dlPeriodUs > 0 ? String(format: "%.1fHz", 1_000_000.0 / Double(s.dlPeriodUs)) : "120Hz"
            dlSummary = String(format: "VSYNC 准时 %.1f%% (%llu/%llu/%llu) · 裕量 %dµs @ %@",
                               onTimePct, s.dlOk, s.dlLate, s.dlMiss, s.dlMinMarginUs, hzStr)
            dlDetail = "Sched V3 升迁 \(s.schedUpMig) · E核隔离 \(s.schedEBlock) · X925轮转 \(s.schedPRot) · SoC \(s.socTempC > 0 ? "\(s.socTempC)°C" : "--")"
        } else if !s.xnuV3Raw.isEmpty {
            dlSummary = "XNU Sched V3 & VmUnnest V2 运行中"
            dlDetail = "升迁 \(s.schedUpMig) · E核隔离 \(s.schedEBlock) · X925轮转 \(s.schedPRot) · 120Hz 时限就绪"
        } else {
            dlSummary = "等待 120Hz VSYNC 帧时限采样…"
            dlDetail = "DPU ONL0 硬件 VSYNC 闭环 + PM V10 帧时限加速"
        }
        items.append(SubsystemItem(
            icon: "gauge.with.dots.needle.67percent",
            title: "120Hz 帧时限 V3 & XNU Sched V3",
            summary: dlSummary,
            detail: dlDetail,
            level: (s.dlMiss == 0 || dlTotal == 0 || Double(s.dlMiss) / Double(max(1, dlTotal)) < 0.05) ? .ok : .warn
        ))

        return items
    }
}

// MARK: - Rolling Sparkline Chart View

private final class SparklineView: NSView {
    private var samples: [Double] = []
    private let maxSamples = 60
    var strokeColor: NSColor = .systemBlue
    var titleText: String = ""
    var valueText: String = "--"
    var fixedMin: Double?
    var fixedMax: Double?

    func push(_ value: Double, label: String) {
        samples.append(value)
        if samples.count > maxSamples { samples.removeFirst(samples.count - maxSamples) }
        valueText = label
        needsDisplay = true
    }

    override func draw(_ dirtyRect: NSRect) {
        super.draw(dirtyRect)
        let b = bounds
        let bg = NSBezierPath(roundedRect: b, xRadius: 12, yRadius: 12)
        NSColor.controlBackgroundColor.withAlphaComponent(0.65).setFill()
        bg.fill()
        NSColor.separatorColor.withAlphaComponent(0.35).setStroke()
        bg.lineWidth = 1
        bg.stroke()

        let titleAttr: [NSAttributedString.Key: Any] = [
            .font: NSFont.systemFont(ofSize: 11.5, weight: .semibold),
            .foregroundColor: NSColor.secondaryLabelColor
        ]
        let valAttr: [NSAttributedString.Key: Any] = [
            .font: NSFont.monospacedDigitSystemFont(ofSize: 15, weight: .bold),
            .foregroundColor: NSColor.labelColor
        ]
        titleText.draw(at: NSPoint(x: 12, y: b.height - 24), withAttributes: titleAttr)
        let vSz = valueText.size(withAttributes: valAttr)
        valueText.draw(at: NSPoint(x: b.width - vSz.width - 12, y: b.height - 26), withAttributes: valAttr)

        guard samples.count >= 2 else { return }
        let chartRect = NSRect(x: 10, y: 10, width: b.width - 20, height: b.height - 42)
        let lo = fixedMin ?? (samples.min() ?? 0)
        var hi = fixedMax ?? (samples.max() ?? 1)
        if hi - lo < 0.001 { hi = lo + 1.0 }

        let linePath = NSBezierPath()
        let fillPath = NSBezierPath()
        for (i, v) in samples.enumerated() {
            let x = chartRect.minX + chartRect.width * CGFloat(i) / CGFloat(max(1, samples.count - 1))
            let norm = max(0.0, min(1.0, (v - lo) / (hi - lo)))
            let y = chartRect.minY + chartRect.height * CGFloat(norm)
            let pt = NSPoint(x: x, y: y)
            if i == 0 {
                linePath.move(to: pt)
                fillPath.move(to: NSPoint(x: x, y: chartRect.minY))
                fillPath.line(to: pt)
            } else {
                linePath.line(to: pt)
                fillPath.line(to: pt)
            }
            if i == samples.count - 1 {
                fillPath.line(to: NSPoint(x: x, y: chartRect.minY))
                fillPath.close()
            }
        }
        strokeColor.withAlphaComponent(0.18).setFill()
        fillPath.fill()
        strokeColor.setStroke()
        linePath.lineWidth = 2.0
        linePath.lineJoinStyle = .round
        linePath.stroke()
    }
}

// MARK: - Live Metal 120Hz Stress & Benchmark View

private final class MetalBenchCanvasView: NSView {
    private let metalLayer = CAMetalLayer()
    private var device: MTLDevice?
    private var queue: MTLCommandQueue?
    private var pso: MTLRenderPipelineState?
    private var displayLink: CADisplayLink?
    private var running = false
    private var phase: Float = 0
    private var frameCount = 0
    private var lastReportT = CFAbsoluteTimeGetCurrent()
    private var lastFrameT = CFAbsoluteTimeGetCurrent()
    private var frameDts: [Double] = []
    var onFpsUpdate: ((Double, Double, Double) -> Void)?

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer = metalLayer
        setupMetal()
    }
    required init?(coder: NSCoder) { fatalError() }

    private func setupMetal() {
        guard let dev = MTLCreateSystemDefaultDevice() else { return }
        device = dev
        queue = dev.makeCommandQueue()
        metalLayer.device = dev
        metalLayer.pixelFormat = .bgra8Unorm
        metalLayer.framebufferOnly = true
        metalLayer.contentsScale = NSScreen.main?.backingScaleFactor ?? 2.0

        let src = """
        #include <metal_stdlib>
        using namespace metal;
        struct VOut { float4 pos [[position]]; float2 uv; };
        vertex VOut v_main(uint vid [[vertex_id]]) {
            float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };
            VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid]*0.5 + 0.5; return o;
        }
        fragment float4 f_main(VOut in [[stage_in]], constant float &t [[buffer(0)]]) {
            float2 p = in.uv * 2.0 - 1.0;
            float r = length(p);
            float a = atan2(p.y, p.x);
            float w1 = sin(r * 14.0 - t * 4.5 + sin(a * 5.0 + t));
            float w2 = cos(p.x * 7.0 + t * 2.2) * sin(p.y * 7.0 - t * 1.8);
            float3 col = float3(
                0.35 + 0.45 * sin(w1 + t * 0.7),
                0.42 + 0.40 * sin(w2 + 2.1 + t * 0.5),
                0.68 + 0.30 * cos(w1 - w2 + 4.0)
            );
            col *= smoothstep(1.35, 0.15, r) * 0.85 + 0.25;
            return float4(col, 1.0);
        }
        """
        if let lib = try? dev.makeLibrary(source: src, options: nil) {
            let pd = MTLRenderPipelineDescriptor()
            pd.vertexFunction = lib.makeFunction(name: "v_main")
            pd.fragmentFunction = lib.makeFunction(name: "f_main")
            pd.colorAttachments[0].pixelFormat = .bgra8Unorm
            pso = try? dev.makeRenderPipelineState(descriptor: pd)
        }
    }

    override func layout() {
        super.layout()
        let scale = window?.backingScaleFactor ?? 2.0
        metalLayer.contentsScale = scale
        metalLayer.drawableSize = CGSize(width: max(1, bounds.width * scale), height: max(1, bounds.height * scale))
    }

    func start() {
        guard !running, let win = window else { return }
        running = true
        frameCount = 0
        frameDts.removeAll()
        lastReportT = CFAbsoluteTimeGetCurrent()
        lastFrameT = lastReportT
        let dl = win.displayLink(target: self, selector: #selector(renderFrame(_:)))
        dl.add(to: .main, forMode: .common)
        displayLink = dl
    }

    func stop() {
        running = false
        displayLink?.invalidate()
        displayLink = nil
    }

    @objc private func renderFrame(_ dl: CADisplayLink) {
        guard running, let q = queue, let pso = pso, let drw = metalLayer.nextDrawable() else { return }
        let now = CFAbsoluteTimeGetCurrent()
        let dt = (now - lastFrameT) * 1000.0
        lastFrameT = now
        if dt > 0.5 && dt < 500.0 { frameDts.append(dt) }
        phase += 0.016

        let cb = q.makeCommandBuffer()!
        let rpd = MTLRenderPassDescriptor()
        rpd.colorAttachments[0].texture = drw.texture
        rpd.colorAttachments[0].loadAction = .dontCare
        rpd.colorAttachments[0].storeAction = .store
        let enc = cb.makeRenderCommandEncoder(descriptor: rpd)!
        enc.setRenderPipelineState(pso)
        var tVal = phase
        enc.setFragmentBytes(&tVal, length: MemoryLayout<Float>.size, index: 0)
        enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
        enc.endEncoding()
        cb.present(drw)
        cb.commit()

        frameCount += 1
        let elapsed = now - lastReportT
        if elapsed >= 0.5 {
            let fps = Double(frameCount) / elapsed
            let sorted = frameDts.sorted()
            let avg = sorted.isEmpty ? 0 : sorted.reduce(0, +) / Double(sorted.count)
            let p95 = sorted.isEmpty ? 0 : sorted[Int(Double(sorted.count - 1) * 0.95)]
            onFpsUpdate?(fps, avg, p95)
            frameCount = 0
            frameDts.removeAll()
            lastReportT = now
        }
    }
}

// MARK: - Embedded OTA Release Updater (o1_macospack_v1)

private struct OtaReleaseInfo {
    let tag: String
    let version: String
    let name: String
    let publishedAt: String
    let htmlURL: String
    let body: String
    let packAssetName: String
    let packDownloadURL: String
    let packSizeBytes: Int64
    let packOsBuild: String?
    let sumsDownloadURL: String?
}

private struct OtaPackVerifyResult {
    let packVersion: String
    let packOsBuild: String
    let runningOsBuild: String
    let sameOsBuild: Bool
    let verifiedFiles: Int
    let kernelSizeMB: Double
    let kernelSub0: String
    let kernelSub8k: String
    let overlayTargets: [String]
}

private struct OtaLocalStatus {
    let deviceOk: Bool
    let osVersion: String
    let osBuildShort: String
    let osBuild: String
    let kernelVersion: String
    let installedVersion: String?
    let installedAt: String?
    let installedSource: String?
}

private enum OtaMirrorMode: Int, CaseIterable {
    case direct = 0
    case ghProxy = 1
    case ghFast = 2

    var title: String {
        switch self {
        case .direct:  return "GitHub 官方直连 (github.com)"
        case .ghProxy: return "镜像加速 1 (gh-proxy.com)"
        case .ghFast:  return "镜像加速 2 (ghfast.top)"
        }
    }

    func rewriteDownloadURL(_ rawURL: String) -> String {
        switch self {
        case .direct:  return rawURL
        case .ghProxy: return "https://gh-proxy.com/\(rawURL)"
        case .ghFast:  return "https://ghfast.top/\(rawURL)"
        }
    }
}

private func compareSemVer(_ a: String, _ b: String) -> Int {
    let pa = a.trimmingCharacters(in: CharacterSet(charactersIn: "vV ")).split(separator: ".").map { Int($0.prefix { $0.isNumber }) ?? 0 }
    let pb = b.trimmingCharacters(in: CharacterSet(charactersIn: "vV ")).split(separator: ".").map { Int($0.prefix { $0.isNumber }) ?? 0 }
    let n = max(pa.count, pb.count)
    for i in 0..<n {
        let va = i < pa.count ? pa[i] : 0
        let vb = i < pb.count ? pb[i] : 0
        if va != vb { return va < vb ? -1 : 1 }
    }
    return 0
}

private func sha256OfFile(at path: String) -> String? {
    guard let fh = FileHandle(forReadingAtPath: path) else { return nil }
    defer { try? fh.close() }
    var hasher = SHA256()
    while true {
        let chunk = fh.readData(ofLength: 1024 * 1024)
        if chunk.isEmpty { break }
        hasher.update(data: chunk)
    }
    return hasher.finalize().map { String(format: "%02x", $0) }.joined()
}

private func shellSingleQuote(_ s: String) -> String {
    return "'" + s.replacingOccurrences(of: "'", with: "'\\''") + "'"
}

private func appleScriptEscape(_ s: String) -> String {
    return s
        .replacingOccurrences(of: "\\", with: "\\\\")
        .replacingOccurrences(of: "\"", with: "\\\"")
}

private final class OtaUpdateManager: NSObject, URLSessionDownloadDelegate {
    let repoSlug = "ayyy7128/UniXNU-jinghu"
    let releasesPageURL = "https://github.com/ayyy7128/UniXNU-jinghu/releases"

    private var downloadSession: URLSession?
    private var activeDownloadTask: URLSessionDownloadTask?
    private var downloadCompletion: ((Result<URL, Error>) -> Void)?
    private var downloadDestination: URL?

    var isBusy = false
    var mirrorMode: OtaMirrorMode = .direct
    var localStatus: OtaLocalStatus?
    var latestRelease: OtaReleaseInfo?

    var onLog: ((String) -> Void)?
    var onProgress: ((Double, String) -> Void)?
    var onStateChanged: (() -> Void)?

    private func emitLog(_ line: String) {
        DispatchQueue.main.async { self.onLog?(line) }
    }

    private func emitProgress(_ pct: Double, _ text: String) {
        DispatchQueue.main.async { self.onProgress?(pct, text) }
    }

    func updaterScriptPath() -> String? {
        if let res = Bundle.main.path(forResource: "jinghu_ota_updater", ofType: "pl"),
           FileManager.default.fileExists(atPath: res) {
            return res
        }
        let fallback = "/Applications/JinghuStatus.app/Contents/Resources/jinghu_ota_updater.pl"
        if FileManager.default.fileExists(atPath: fallback) { return fallback }
        return nil
    }

    func refreshLocalStatus(completion: ((OtaLocalStatus?) -> Void)? = nil) {
        guard let script = updaterScriptPath() else {
            emitLog("⚠ 未找到内置 OTA 引擎脚本 jinghu_ota_updater.pl")
            DispatchQueue.main.async { completion?(nil) }
            return
        }
        DispatchQueue.global(qos: .userInitiated).async {
            let (rc, stdout, _) = self.runProcess("/usr/bin/perl", args: [script, "--status"])
            var parsed: OtaLocalStatus? = nil
            if rc == 0, let data = stdout.data(using: .utf8),
               let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] {
                let inst = obj["installed"] as? [String: Any]
                parsed = OtaLocalStatus(
                    deviceOk: (obj["ok"] as? Bool) ?? false,
                    osVersion: (obj["os_version"] as? String) ?? "27.3",
                    osBuildShort: (obj["os_build_short"] as? String) ?? "26C5035r",
                    osBuild: (obj["os_build"] as? String) ?? "27.3_26C5035r",
                    kernelVersion: (obj["kernel_version"] as? String) ?? "",
                    installedVersion: inst?["version"] as? String,
                    installedAt: inst?["updated_at"] as? String,
                    installedSource: inst?["source_zip"] as? String
                )
            }
            DispatchQueue.main.async {
                self.localStatus = parsed
                self.onStateChanged?()
                completion?(parsed)
            }
        }
    }

    func checkLatestRelease(completion: @escaping (Result<OtaReleaseInfo, Error>) -> Void) {
        guard !isBusy else { return }
        isBusy = true
        onStateChanged?()
        emitProgress(0.15, "正在查询 GitHub 最新 Release (\(repoSlug))…")

        let urlStr = "https://api.github.com/repos/\(repoSlug)/releases/latest"
        guard let url = URL(string: urlStr) else {
            finishBusy()
            completion(.failure(NSError(domain: "JinghuOTA", code: 1, userInfo: [NSLocalizedDescriptionKey: "无效的 API 地址"])))
            return
        }
        var req = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 20)
        req.setValue("application/vnd.github+json", forHTTPHeaderField: "Accept")
        req.setValue("JinghuStatus-OTA/1.1", forHTTPHeaderField: "User-Agent")

        URLSession.shared.dataTask(with: req) { data, resp, err in
            if let err = err {
                DispatchQueue.main.async {
                    self.finishBusy()
                    self.emitProgress(0.0, "在线检查失败：\(err.localizedDescription)")
                    completion(.failure(err))
                }
                return
            }
            if let http = resp as? HTTPURLResponse, http.statusCode != 200 {
                let msg = "GitHub API 返回 HTTP \(http.statusCode)（国内网络可尝试稍后重试或使用本地 .zip 包更新）"
                DispatchQueue.main.async {
                    self.finishBusy()
                    self.emitProgress(0.0, msg)
                    completion(.failure(NSError(domain: "JinghuOTA", code: http.statusCode, userInfo: [NSLocalizedDescriptionKey: msg])))
                }
                return
            }
            guard let data = data,
                  let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
                  let tag = obj["tag_name"] as? String else {
                let msg = "无法解析 GitHub Release JSON"
                DispatchQueue.main.async {
                    self.finishBusy()
                    self.emitProgress(0.0, msg)
                    completion(.failure(NSError(domain: "JinghuOTA", code: 2, userInfo: [NSLocalizedDescriptionKey: msg])))
                }
                return
            }

            let assets = (obj["assets"] as? [[String: Any]]) ?? []
            var packAsset: [String: Any]?
            var sumsAsset: [String: Any]?
            for a in assets {
                let nm = (a["name"] as? String) ?? ""
                if nm.hasPrefix("O1-macOSPack-jinghu-") && nm.hasSuffix(".zip") {
                    packAsset = a
                } else if packAsset == nil && (nm.hasPrefix("O1-macOSPack-all-") || nm.hasPrefix("O1-macOSPack-O1-")) && nm.hasSuffix(".zip") {
                    packAsset = a
                } else if nm == "SHA256SUMS.txt" {
                    sumsAsset = a
                }
            }

            guard let pa = packAsset,
                  let pName = pa["name"] as? String,
                  let pURL = pa["browser_download_url"] as? String else {
                let msg = "Release \(tag) 中未找到 O1-macOSPack-jinghu-*.zip 资产"
                DispatchQueue.main.async {
                    self.finishBusy()
                    self.emitProgress(0.0, msg)
                    completion(.failure(NSError(domain: "JinghuOTA", code: 3, userInfo: [NSLocalizedDescriptionKey: msg])))
                }
                return
            }

            let pSize = (pa["size"] as? Int64) ?? Int64((pa["size"] as? Int) ?? 0)
            let sURL = sumsAsset?["browser_download_url"] as? String
            let cleanVer = tag.trimmingCharacters(in: CharacterSet(charactersIn: "vV "))
            let parsedBuild = Self.extractOsBuildFromPackName(pName)

            let info = OtaReleaseInfo(
                tag: tag,
                version: cleanVer,
                name: (obj["name"] as? String) ?? tag,
                publishedAt: (obj["published_at"] as? String) ?? "",
                htmlURL: (obj["html_url"] as? String) ?? self.releasesPageURL,
                body: (obj["body"] as? String) ?? "",
                packAssetName: pName,
                packDownloadURL: pURL,
                packSizeBytes: pSize,
                packOsBuild: parsedBuild,
                sumsDownloadURL: sURL
            )

            DispatchQueue.main.async {
                self.latestRelease = info
                self.finishBusy()
                self.emitProgress(1.0, "检查完成：最新 Release \(info.tag) (\(info.packAssetName))")
                completion(.success(info))
            }
        }.resume()
    }

    static func extractOsBuildFromPackName(_ name: String) -> String? {
        // e.g. O1-macOSPack-jinghu-27.3_26C5035r-v1.0.0.zip -> 27.3_26C5035r
        let pattern = #"^O1-macOSPack-[^-]+-([0-9A-Za-z._]+)-v[0-9A-Za-z._-]+\.zip$"#
        guard let re = try? NSRegularExpression(pattern: pattern),
              let m = re.firstMatch(in: name, range: NSRange(name.startIndex..., in: name)),
              m.numberOfRanges >= 2,
              let r = Range(m.range(at: 1), in: name) else { return nil }
        return String(name[r])
    }

    func verifyLocalPack(zipPath: String, completion: @escaping (Result<OtaPackVerifyResult, Error>) -> Void) {
        guard let script = updaterScriptPath() else {
            completion(.failure(NSError(domain: "JinghuOTA", code: 10, userInfo: [NSLocalizedDescriptionKey: "缺少内置 OTA 脚本 jinghu_ota_updater.pl"])))
            return
        }
        DispatchQueue.global(qos: .userInitiated).async {
            let (rc, stdout, stderr) = self.runProcess("/usr/bin/perl", args: [script, "--verify-pack", zipPath])
            guard let data = stdout.data(using: .utf8),
                  let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] else {
                let errText = stderr.isEmpty ? stdout : stderr
                DispatchQueue.main.async {
                    completion(.failure(NSError(domain: "JinghuOTA", code: Int(rc), userInfo: [NSLocalizedDescriptionKey: "包校验失败：\(errText.trimmingCharacters(in: .whitespacesAndNewlines))"])))
                }
                return
            }
            if (obj["ok"] as? Bool) != true {
                let msg = (obj["error"] as? String) ?? "未知校验错误"
                DispatchQueue.main.async {
                    completion(.failure(NSError(domain: "JinghuOTA", code: 11, userInfo: [NSLocalizedDescriptionKey: msg])))
                }
                return
            }
            let kg = (obj["kernel_gate"] as? [String: Any]) ?? [:]
            let ksz = (kg["size"] as? Double) ?? Double((kg["size"] as? Int) ?? 0)
            let res = OtaPackVerifyResult(
                packVersion: (obj["pack_version"] as? String) ?? "?",
                packOsBuild: (obj["pack_os_build"] as? String) ?? "?",
                runningOsBuild: (obj["running_os_build"] as? String) ?? "?",
                sameOsBuild: (obj["same_os_build"] as? Bool) ?? false,
                verifiedFiles: (obj["verified_files"] as? Int) ?? 0,
                kernelSizeMB: ksz / (1024.0 * 1024.0),
                kernelSub0: (kg["at_0x8"] as? String) ?? "?",
                kernelSub8k: (kg["at_0x8008"] as? String) ?? "?",
                overlayTargets: (obj["system_overlay"] as? [String]) ?? []
            )
            DispatchQueue.main.async { completion(.success(res)) }
        }
    }

    func downloadReleasePack(_ rel: OtaReleaseInfo, completion: @escaping (Result<String, Error>) -> Void) {
        guard !isBusy else { return }
        isBusy = true
        onStateChanged?()

        let cacheDir = URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("JinghuOTA_Downloads", isDirectory: true)
        try? FileManager.default.createDirectory(at: cacheDir, withIntermediateDirectories: true)
        let zipDest = cacheDir.appendingPathComponent(rel.packAssetName)

        emitLog("▶ 准备下载 \(rel.packAssetName) (\(String(format: "%.2f", Double(rel.packSizeBytes) / (1024 * 1024))) MiB)…")
        emitLog("  下载源：\(mirrorMode.title)")

        // Step 1: fetch Release SHA256SUMS.txt if present
        let fetchExpectedZipSha: (@escaping (String?) -> Void) -> Void = { done in
            guard let sumsRaw = rel.sumsDownloadURL else { done(nil); return }
            let sumsURLStr = self.mirrorMode.rewriteDownloadURL(sumsRaw)
            guard let u = URL(string: sumsURLStr) else { done(nil); return }
            var req = URLRequest(url: u, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 20)
            req.setValue("JinghuStatus-OTA/1.1", forHTTPHeaderField: "User-Agent")
            URLSession.shared.dataTask(with: req) { data, resp, _ in
                if let http = resp as? HTTPURLResponse, http.statusCode == 200,
                   let data = data, let text = String(data: data, encoding: .utf8) {
                    for line in text.split(separator: "\n") {
                        let s = line.trimmingCharacters(in: .whitespacesAndNewlines)
                        let parts = s.components(separatedBy: "  ")
                        if parts.count == 2 && parts[1] == rel.packAssetName && parts[0].count == 64 {
                            done(parts[0].lowercased())
                            return
                        }
                    }
                }
                done(nil)
            }.resume()
        }

        fetchExpectedZipSha { expectedSha in
            if let sha = expectedSha {
                self.emitLog("✓ 已获取 Release 官方 SHA256SUMS.txt：\(sha.prefix(16))…")
                // Reuse cached file if already downloaded and SHA-256 matches!
                if FileManager.default.fileExists(atPath: zipDest.path),
                   let localSha = sha256OfFile(at: zipDest.path), localSha == sha {
                    self.emitLog("✓ 本地缓存已存在且 SHA-256 100% 一致，跳过重复下载！")
                    DispatchQueue.main.async {
                        self.finishBusy()
                        self.emitProgress(0.55, "已复用已校验的本地下载缓存")
                        completion(.success(zipDest.path))
                    }
                    return
                }
            } else {
                self.emitLog("ℹ 未获取到外层 SHA256SUMS.txt，将在解压后执行包内全量 SHA256SUMS.txt 严格校验")
            }

            let dlStr = self.mirrorMode.rewriteDownloadURL(rel.packDownloadURL)
            guard let dlURL = URL(string: dlStr) else {
                DispatchQueue.main.async {
                    self.finishBusy()
                    completion(.failure(NSError(domain: "JinghuOTA", code: 20, userInfo: [NSLocalizedDescriptionKey: "下载地址无效"])))
                }
                return
            }

            self.downloadDestination = zipDest
            self.downloadCompletion = { result in
                switch result {
                case .failure(let err):
                    DispatchQueue.main.async {
                        self.finishBusy()
                        self.emitLog("❌ 下载失败：\(err.localizedDescription)")
                        self.emitProgress(0.0, "下载失败")
                        completion(.failure(err))
                    }
                case .success(let savedURL):
                    DispatchQueue.global(qos: .userInitiated).async {
                        self.emitProgress(0.52, "正在计算下载包 SHA-256 摘要…")
                        guard let gotSha = sha256OfFile(at: savedURL.path) else {
                            DispatchQueue.main.async {
                                self.finishBusy()
                                completion(.failure(NSError(domain: "JinghuOTA", code: 21, userInfo: [NSLocalizedDescriptionKey: "无法计算已下载文件的 SHA-256"])))
                            }
                            return
                        }
                        if let exp = expectedSha, gotSha != exp {
                            try? FileManager.default.removeItem(at: savedURL)
                            let msg = "下载文件 SHA-256 不一致（期望 \(exp.prefix(16))…，实际 \(gotSha.prefix(16))…），已自动删除损坏文件！"
                            DispatchQueue.main.async {
                                self.finishBusy()
                                self.emitLog("❌ \(msg)")
                                completion(.failure(NSError(domain: "JinghuOTA", code: 22, userInfo: [NSLocalizedDescriptionKey: msg])))
                            }
                            return
                        }
                        self.emitLog("✓ 下载完成且外层 SHA-256 校验通过 (\(gotSha.prefix(16))…)")
                        DispatchQueue.main.async {
                            self.finishBusy()
                            self.emitProgress(0.55, "下载并校验完成")
                            completion(.success(savedURL.path))
                        }
                    }
                }
            }

            let cfg = URLSessionConfiguration.ephemeral
            cfg.timeoutIntervalForRequest = 30
            cfg.timeoutIntervalForResource = 900
            let sess = URLSession(configuration: cfg, delegate: self, delegateQueue: nil)
            self.downloadSession = sess
            var req = URLRequest(url: dlURL)
            req.setValue("JinghuStatus-OTA/1.1", forHTTPHeaderField: "User-Agent")
            let task = sess.downloadTask(with: req)
            self.activeDownloadTask = task
            self.emitProgress(0.05, "正在连接下载服务器…")
            task.resume()
        }
    }

    func applyPackElevated(zipPath: String, completion: @escaping (Result<String, Error>) -> Void) {
        guard !isBusy else { return }
        guard let script = updaterScriptPath() else {
            completion(.failure(NSError(domain: "JinghuOTA", code: 30, userInfo: [NSLocalizedDescriptionKey: "缺少内置 OTA 脚本 jinghu_ota_updater.pl"])))
            return
        }
        isBusy = true
        onStateChanged?()

        let logFile = URL(fileURLWithPath: NSTemporaryDirectory())
            .appendingPathComponent("jinghu_ota_apply_\(Int(Date().timeIntervalSince1970)).log").path
        FileManager.default.createFile(atPath: logFile, contents: Data())
        emitProgress(0.58, "等待系统管理员授权（密码 / Touch ID）…")
        emitLog("▶ 即将请求管理员权限写入 ESP 并执行 100% SHA-256 回读核验…")

        let shellCmd = "/usr/bin/perl \(shellSingleQuote(script)) --apply \(shellSingleQuote(zipPath)) --log \(shellSingleQuote(logFile))"
        let appleScript = "do shell script \"\(appleScriptEscape(shellCmd))\" with administrator privileges with prompt \"Pad 7 Ultra 硬件助手需要管理员权限以安全更新 ESP 启动载荷（后段 macOS 用户数据分区严格零触碰）。\""

        DispatchQueue.global(qos: .userInitiated).async {
            var lastOffset: UInt64 = 0
            let stopTail = DispatchSemaphore(value: 0)
            let tailQueue = DispatchQueue(label: "org.unixnu.jinghu.ota.tail")

            let readNewLog = {
                guard let fh = FileHandle(forReadingAtPath: logFile) else { return }
                defer { try? fh.close() }
                let end = fh.seekToEndOfFile()
                if end > lastOffset {
                    fh.seek(toFileOffset: lastOffset)
                    let chunk = fh.readData(ofLength: Int(end - lastOffset))
                    lastOffset = end
                    if let txt = String(data: chunk, encoding: .utf8) {
                        for rawLine in txt.components(separatedBy: "\n") where !rawLine.isEmpty {
                            self.emitLog(rawLine)
                            if rawLine.contains("[1/5]") { self.emitProgress(0.62, "解压更新包…") }
                            else if rawLine.contains("[2/5]") { self.emitProgress(0.68, "校验包内 SHA256SUMS.txt…") }
                            else if rawLine.contains("[3/5]") { self.emitProgress(0.74, "校验内核 Mach-O 门禁…") }
                            else if rawLine.contains("[4/5]") { self.emitProgress(0.80, "探测 4096B FAT32 ESP 分区…") }
                            else if rawLine.contains("[5/5]") { self.emitProgress(0.86, "写入 ESP 并执行 100% SHA-256 回读核验…") }
                            else if rawLine.contains("OTA_APPLY_SUCCESS") { self.emitProgress(1.0, "OTA 更新完成（100% SHA-256 回读校验通过）") }
                        }
                    }
                }
            }

            tailQueue.async {
                while stopTail.wait(timeout: .now() + 0.25) == .timedOut {
                    readNewLog()
                }
                readNewLog()
            }

            let (rc, stdout, stderr) = self.runProcess("/usr/bin/osascript", args: ["-e", appleScript])
            stopTail.signal()
            Thread.sleep(forTimeInterval: 0.35)
            try? FileManager.default.removeItem(atPath: logFile)

            DispatchQueue.main.async {
                self.finishBusy()
                if rc == 0 {
                    self.refreshLocalStatus()
                    completion(.success(stdout))
                } else {
                    let combined = (stderr + "\n" + stdout).trimmingCharacters(in: .whitespacesAndNewlines)
                    let userCanceled = combined.contains("-128") || combined.localizedCaseInsensitiveContains("User canceled")
                    let msg = userCanceled ? "已取消管理员授权，未对 ESP 做任何修改。" : "OTA 更新未完成：\(combined)"
                    self.emitLog(userCanceled ? "ℹ \(msg)" : "❌ \(msg)")
                    self.emitProgress(0.0, userCanceled ? "已取消" : "更新失败")
                    completion(.failure(NSError(domain: "JinghuOTA", code: Int(rc), userInfo: [NSLocalizedDescriptionKey: msg])))
                }
            }
        }
    }

    func urlSession(_ session: URLSession, downloadTask: URLSessionDownloadTask,
                    didWriteData bytesWritten: Int64, totalBytesWritten: Int64,
                    totalBytesExpectedToWrite: Int64) {
        let tot = totalBytesExpectedToWrite > 0 ? totalBytesExpectedToWrite : (latestRelease?.packSizeBytes ?? 0)
        if tot > 0 {
            let frac = min(1.0, Double(totalBytesWritten) / Double(tot))
            let mbDone = Double(totalBytesWritten) / (1024.0 * 1024.0)
            let mbTot  = Double(tot) / (1024.0 * 1024.0)
            emitProgress(0.05 + frac * 0.45, String(format: "正在下载更新包：%.1f / %.1f MiB (%.0f%%)", mbDone, mbTot, frac * 100.0))
        } else {
            let mbDone = Double(totalBytesWritten) / (1024.0 * 1024.0)
            emitProgress(0.25, String(format: "正在下载更新包：%.1f MiB…", mbDone))
        }
    }

    func urlSession(_ session: URLSession, downloadTask: URLSessionDownloadTask,
                    didFinishDownloadingTo location: URL) {
        guard let dest = downloadDestination else { return }
        if let http = downloadTask.response as? HTTPURLResponse, http.statusCode != 200 {
            let err = NSError(domain: "JinghuOTA", code: http.statusCode,
                              userInfo: [NSLocalizedDescriptionKey: "下载服务器返回 HTTP \(http.statusCode)，请尝试切换下载镜像源或使用本地 .zip 更新"])
            downloadCompletion?(.failure(err))
            downloadCompletion = nil
            return
        }
        do {
            try? FileManager.default.removeItem(at: dest)
            try FileManager.default.moveItem(at: location, to: dest)
            downloadCompletion?(.success(dest))
        } catch {
            downloadCompletion?(.failure(error))
        }
        downloadCompletion = nil
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
        if let err = error, let cb = downloadCompletion {
            cb(.failure(err))
            downloadCompletion = nil
        }
        downloadSession?.finishTasksAndInvalidate()
        downloadSession = nil
        activeDownloadTask = nil
    }

    private func finishBusy() {
        isBusy = false
        onStateChanged?()
    }

    private func runProcess(_ launchPath: String, args: [String]) -> (Int32, String, String) {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: launchPath)
        p.arguments = args
        let outPipe = Pipe()
        let errPipe = Pipe()
        p.standardOutput = outPipe
        p.standardError = errPipe
        do {
            try p.run()
            let outData = outPipe.fileHandleForReading.readDataToEndOfFile()
            let errData = errPipe.fileHandleForReading.readDataToEndOfFile()
            p.waitUntilExit()
            return (p.terminationStatus,
                    String(data: outData, encoding: .utf8) ?? "",
                    String(data: errData, encoding: .utf8) ?? "")
        } catch {
            return (-1, "", error.localizedDescription)
        }
    }
}

// MARK: - Main Dashboard Window Controller

private final class DashboardWindowController: NSWindowController, NSWindowDelegate {
    private let tabView = NSTabView()
    // Tab 1: Overview cards
    private let bannerTitle = NSTextField(labelWithString: "Xiaomi Pad 7 Ultra · 玄戒 O1 (XRING O1)")
    private let bannerSub = NSTextField(labelWithString: "正在读取硬件遥测…")
    private let cardsContainer = NSView()
    private var cardViews: [(NSImageView, NSTextField, NSTextField, NSTextField, NSTextField, NSView)] = []
    // Tab 2: Live telemetry charts
    private let chartPower = SparklineView()
    private let chartTemp = SparklineView()
    private let chartGpu = SparklineView()
    private let chartMem = SparklineView()
    private let telemetryText = NSTextField(wrappingLabelWithString: "")
    // Tab 3: Benchmarks & Controls
    private let metalCanvas = MetalBenchCanvasView(frame: NSRect(x: 0, y: 0, width: 760, height: 220))
    private let benchFpsLabel = NSTextField(labelWithString: "点击「开始 120Hz Metal 实测」检验 GPU 实时帧率与稳态抖动")
    private let benchResultBox = NSTextField(wrappingLabelWithString: "就绪：可运行 3200×2136 全屏液态玻璃模糊跑分、X925 单核/多核跑分、或导出完整诊断报告。")
    private let metalToggleBtn = NSButton(title: "开始 120Hz Metal 实测", target: nil, action: nil)
    private var metalRunning = false
    // Tab 4: Embedded Focus Pen & Dock Controls
    private let penStatusLabel = NSTextField(labelWithString: "正在初始化焦点笔控制器…")
    private let penDockLabel = NSTextField(wrappingLabelWithString: "SC9625 磁吸笔座：读取中…")
    private let penGoodixLabel = NSTextField(wrappingLabelWithString: "Goodix 7997F & BLE：读取中…")
    private let penLogView = NSTextView()
    // Tab 5: System OTA Updater
    private let otaCurrentLabel = NSTextField(wrappingLabelWithString: "当前系统：读取中…")
    private let otaRemoteLabel = NSTextField(wrappingLabelWithString: "在线版本：点击「检查在线更新」查询 GitHub Releases (ayyy7128/UniXNU-jinghu)")
    private let otaCompatBadge = NSTextField(labelWithString: "待检查")
    private let otaMirrorPopup = NSPopUpButton(frame: .zero, pullsDown: false)
    private let otaCheckBtn = NSButton(title: "检查在线更新", target: nil, action: nil)
    private let otaInstallBtn = NSButton(title: "下载并安装 OTA 更新", target: nil, action: nil)
    private let otaLocalBtn = NSButton(title: "本地更新包 (.zip)", target: nil, action: nil)
    private let otaExpandBtn = NSButton(title: "一键补全储存空间", target: nil, action: nil)
    private let otaWebBtn = NSButton(title: "GitHub Releases", target: nil, action: nil)
    private let otaProgressBar = NSProgressIndicator()
    private let otaProgressLabel = NSTextField(labelWithString: "就绪 · 支持同版本 macOS 27.3 一键 OTA、本地 .zip 更新与 SHNGDATA v2 一键扩容")
    private let otaLogView = NSTextView()
    private let otaManager = OtaUpdateManager()
    private var latestSnap = TelemetrySnapshot()

    weak var penController: FocusPenController?
    var onExportReport: (() -> Void)?
    var onToggleKeepAwake: (() -> Void)?
    var onExpandStorage: (() -> Void)?
    var onHotRecoverBluetooth: (() -> Void)?
    var isKeepAwakeOn: (() -> Bool)?

    init() {
        let win = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 880, height: 660),
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false
        )
        win.title = "Pad 7 Ultra 硬件助手 (JinghuStatus)"
        win.minSize = NSSize(width: 820, height: 600)
        win.center()
        win.isReleasedWhenClosed = false
        super.init(window: win)
        win.delegate = self
        buildUI()
    }
    required init?(coder: NSCoder) { fatalError() }

    private func buildUI() {
        guard let root = window?.contentView else { return }
        root.wantsLayer = true

        // Top Header Banner
        let header = NSVisualEffectView(frame: NSRect(x: 16, y: 586, width: 848, height: 60))
        header.autoresizingMask = [.width, .minYMargin]
        header.material = .headerView
        header.blendingMode = .withinWindow
        header.wantsLayer = true
        header.layer?.cornerRadius = 14
        header.layer?.masksToBounds = true
        header.layer?.borderWidth = 1
        header.layer?.borderColor = NSColor.separatorColor.withAlphaComponent(0.35).cgColor

        let chipIcon = NSImageView(frame: NSRect(x: 16, y: 12, width: 36, height: 36))
        chipIcon.image = NSImage(systemSymbolName: "ipad.landscape", accessibilityDescription: nil)?
            .withSymbolConfiguration(.init(pointSize: 28, weight: .medium))
        chipIcon.contentTintColor = .controlAccentColor
        header.addSubview(chipIcon)

        bannerTitle.frame = NSRect(x: 62, y: 31, width: 580, height: 22)
        bannerTitle.font = NSFont.systemFont(ofSize: 16, weight: .bold)
        header.addSubview(bannerTitle)

        bannerSub.frame = NSRect(x: 62, y: 10, width: 620, height: 18)
        bannerSub.font = NSFont.monospacedDigitSystemFont(ofSize: 12, weight: .regular)
        bannerSub.textColor = .secondaryLabelColor
        header.addSubview(bannerSub)

        let exportBtn = NSButton(title: "导出诊断报告", target: self, action: #selector(handleExport))
        exportBtn.bezelStyle = .rounded
        exportBtn.frame = NSRect(x: 724, y: 14, width: 110, height: 32)
        exportBtn.autoresizingMask = [.minXMargin]
        header.addSubview(exportBtn)

        root.addSubview(header)

        // Tabs
        tabView.frame = NSRect(x: 16, y: 14, width: 848, height: 562)
        tabView.autoresizingMask = [.width, .height]

        let t1 = NSTabViewItem(identifier: "overview")
        t1.label = "硬件体检 (16项)"
        t1.view = buildOverviewTab()
        tabView.addTabViewItem(t1)

        let t2 = NSTabViewItem(identifier: "telemetry")
        t2.label = "实时性能与温控"
        t2.view = buildTelemetryTab()
        tabView.addTabViewItem(t2)

        let t3 = NSTabViewItem(identifier: "bench")
        t3.label = "GPU / CPU 一键实测"
        t3.view = buildBenchTab()
        tabView.addTabViewItem(t3)

        let t4 = NSTabViewItem(identifier: "pen")
        t4.label = "焦点笔 & 磁吸笔座"
        t4.view = buildPenTab()
        tabView.addTabViewItem(t4)

        let t5 = NSTabViewItem(identifier: "update")
        t5.label = "系统更新与存储"
        t5.view = buildUpdateTab()
        tabView.addTabViewItem(t5)

        root.addSubview(tabView)
    }

    private func buildUpdateTab() -> NSView {
        let v = NSView(frame: NSRect(x: 0, y: 0, width: 820, height: 510))

        let title = NSTextField(labelWithString: "UniXNU-jinghu 系统适配包在线 / 离线更新 (o1_macospack_v1)")
        title.font = .boldSystemFont(ofSize: 15)
        title.frame = NSRect(x: 16, y: 472, width: 788, height: 24)
        v.addSubview(title)

        let hint = NSTextField(labelWithString: "同版本驱动/内核/GPU 更新（如 v1.0.0 → v1.0.1）支持本机一键 OTA 直刷 ESP；跨 macOS 大版本（如 27.3 → 27.4/28.x）请使用 O1 一键部署工具保留数据升级。")
        hint.font = .systemFont(ofSize: 11.8)
        hint.textColor = .secondaryLabelColor
        hint.frame = NSRect(x: 16, y: 448, width: 788, height: 18)
        v.addSubview(hint)

        // Status Card
        let card = NSView(frame: NSRect(x: 16, y: 344, width: 788, height: 94))
        card.wantsLayer = true
        card.layer?.cornerRadius = 12
        card.layer?.backgroundColor = NSColor.controlBackgroundColor.withAlphaComponent(0.7).cgColor
        card.layer?.borderWidth = 1
        card.layer?.borderColor = NSColor.separatorColor.withAlphaComponent(0.35).cgColor

        otaCurrentLabel.frame = NSRect(x: 14, y: 50, width: 640, height: 36)
        otaCurrentLabel.font = .monospacedSystemFont(ofSize: 12, weight: .medium)
        card.addSubview(otaCurrentLabel)

        otaRemoteLabel.frame = NSRect(x: 14, y: 10, width: 640, height: 36)
        otaRemoteLabel.font = .monospacedSystemFont(ofSize: 12, weight: .regular)
        otaRemoteLabel.textColor = .secondaryLabelColor
        card.addSubview(otaRemoteLabel)

        otaCompatBadge.frame = NSRect(x: 662, y: 34, width: 112, height: 26)
        otaCompatBadge.alignment = .center
        otaCompatBadge.font = .systemFont(ofSize: 11.5, weight: .bold)
        otaCompatBadge.wantsLayer = true
        otaCompatBadge.layer?.cornerRadius = 8
        otaCompatBadge.layer?.masksToBounds = true
        otaCompatBadge.textColor = .secondaryLabelColor
        otaCompatBadge.layer?.backgroundColor = NSColor.secondaryLabelColor.withAlphaComponent(0.14).cgColor
        card.addSubview(otaCompatBadge)
        v.addSubview(card)

        // Mirror selector & Action buttons
        let mirrorLabel = NSTextField(labelWithString: "下载源：")
        mirrorLabel.font = .systemFont(ofSize: 12.5, weight: .medium)
        mirrorLabel.frame = NSRect(x: 16, y: 307, width: 56, height: 20)
        v.addSubview(mirrorLabel)

        otaMirrorPopup.removeAllItems()
        for m in OtaMirrorMode.allCases { otaMirrorPopup.addItem(withTitle: m.title) }
        otaMirrorPopup.frame = NSRect(x: 72, y: 302, width: 250, height: 28)
        otaMirrorPopup.target = self
        otaMirrorPopup.action = #selector(otaMirrorChanged)
        v.addSubview(otaMirrorPopup)

        otaCheckBtn.target = self
        otaCheckBtn.action = #selector(otaCheckOnline)
        otaCheckBtn.bezelStyle = .rounded
        otaCheckBtn.frame = NSRect(x: 16, y: 262, width: 120, height: 32)
        v.addSubview(otaCheckBtn)

        otaInstallBtn.target = self
        otaInstallBtn.action = #selector(otaDownloadAndInstall)
        otaInstallBtn.bezelStyle = .rounded
        otaInstallBtn.keyEquivalent = ""
        otaInstallBtn.isEnabled = false
        otaInstallBtn.frame = NSRect(x: 144, y: 262, width: 168, height: 32)
        v.addSubview(otaInstallBtn)

        otaLocalBtn.target = self
        otaLocalBtn.action = #selector(otaPickLocalZip)
        otaLocalBtn.bezelStyle = .rounded
        otaLocalBtn.frame = NSRect(x: 320, y: 262, width: 146, height: 32)
        v.addSubview(otaLocalBtn)

        otaExpandBtn.target = self
        otaExpandBtn.action = #selector(handleExpandStorage)
        otaExpandBtn.bezelStyle = .rounded
        otaExpandBtn.frame = NSRect(x: 474, y: 262, width: 168, height: 32)
        v.addSubview(otaExpandBtn)

        otaWebBtn.target = self
        otaWebBtn.action = #selector(otaOpenReleasesWeb)
        otaWebBtn.bezelStyle = .rounded
        otaWebBtn.frame = NSRect(x: 650, y: 262, width: 154, height: 32)
        v.addSubview(otaWebBtn)

        // Progress bar + status
        otaProgressBar.isIndeterminate = false
        otaProgressBar.minValue = 0
        otaProgressBar.maxValue = 1
        otaProgressBar.doubleValue = 0
        otaProgressBar.style = .bar
        otaProgressBar.frame = NSRect(x: 16, y: 236, width: 788, height: 14)
        v.addSubview(otaProgressBar)

        otaProgressLabel.font = .systemFont(ofSize: 11.8, weight: .medium)
        otaProgressLabel.textColor = .secondaryLabelColor
        otaProgressLabel.frame = NSRect(x: 16, y: 214, width: 788, height: 18)
        v.addSubview(otaProgressLabel)

        // Release notes & live OTA log view
        otaLogView.isEditable = false
        otaLogView.font = .monospacedSystemFont(ofSize: 11.5, weight: .regular)
        otaLogView.string = """
        [Pad 7 Ultra macOS OTA 更新说明]
        • 官方仓库：https://github.com/ayyy7128/UniXNU-jinghu/releases
        • 更新包格式：O1-macOSPack-jinghu-<os_build>-v<version>.zip (o1_macospack_v1)
        • 安全门禁：
          1. 校验设备硬件标识必须为 Xiaomi Pad 7 Ultra (o80-pad)，严禁跨机型刷写；
          2. 强制核验 Release 外层与包内 SHA256SUMS.txt 100% 完整一致；
          3. 强制校验 kernel.macho arm64e 封装魔数 (@0x8=0xc0000002, @0x8008=0xc0000002)；
          4. 仅外科手术更新 ESP Payloads 与 xnu boot-args，保留原盘 [storage] LBA，后段 APFS 用户数据零触碰；
          5. 写入后逐文件执行 100% SHA-256 磁盘回读核验。
        """
        let scroll = NSScrollView(frame: NSRect(x: 16, y: 14, width: 788, height: 192))
        scroll.documentView = otaLogView
        scroll.hasVerticalScroller = true
        scroll.borderType = .bezelBorder
        v.addSubview(scroll)

        // Wire OTA callbacks
        otaManager.onLog = { [weak self] line in
            guard let self = self else { return }
            let cur = self.otaLogView.string
            self.otaLogView.string = cur.isEmpty ? line : (cur + "\n" + line)
            self.otaLogView.scrollToEndOfDocument(nil)
        }
        otaManager.onProgress = { [weak self] pct, text in
            guard let self = self else { return }
            self.otaProgressBar.doubleValue = max(0.0, min(1.0, pct))
            self.otaProgressLabel.stringValue = text
        }
        otaManager.onStateChanged = { [weak self] in
            self?.refreshOtaUI()
        }
        otaManager.refreshLocalStatus()
        return v
    }

    func selectUpdateTab(autoCheck: Bool = false) {
        tabView.selectTabViewItem(withIdentifier: "update")
        otaManager.refreshLocalStatus()
        if autoCheck && !otaManager.isBusy {
            otaCheckOnline()
        }
    }

    private func refreshOtaUI() {
        let busy = otaManager.isBusy
        otaCheckBtn.isEnabled = !busy
        otaLocalBtn.isEnabled = !busy
        otaMirrorPopup.isEnabled = !busy

        if let st = otaManager.localStatus {
            let verStr = st.installedVersion.map { "v\($0)" } ?? "v1.0.0 基线（未通过 OTA 登记）"
            let timeStr = st.installedAt.map { " · 更新于 \($0)" } ?? ""
            otaCurrentLabel.stringValue = "当前系统：macOS \(st.osVersion) (\(st.osBuildShort)) · 机型 jinghu (o80-pad)\n已安装适配包：\(verStr)\(timeStr)"
        } else {
            otaCurrentLabel.stringValue = "当前系统：macOS 27.3 · 机型 Xiaomi Pad 7 Ultra (jinghu)"
        }

        if let rel = otaManager.latestRelease {
            let mb = String(format: "%.1f MiB", Double(rel.packSizeBytes) / (1024.0 * 1024.0))
            let pubDate = String(rel.publishedAt.prefix(10))
            otaRemoteLabel.stringValue = "最新 Release：\(rel.tag) (\(pubDate)) · \(rel.packAssetName) (\(mb))\n目标系统版本：\(rel.packOsBuild ?? "以包内 manifest 为准")"

            let runBuild = otaManager.localStatus?.osBuild ?? "27.3_26C5035r"
            let sameBuild = (rel.packOsBuild == nil || rel.packOsBuild == runBuild)
            let curVer = otaManager.localStatus?.installedVersion ?? "1.0.0"
            let cmp = compareSemVer(curVer, rel.version)

            if !sameBuild {
                otaCompatBadge.stringValue = "需工具升级"
                otaCompatBadge.textColor = CheckLevel.warn.color
                otaCompatBadge.layer?.backgroundColor = CheckLevel.warn.color.withAlphaComponent(0.16).cgColor
                otaInstallBtn.title = "跨版本需用部署工具"
                otaInstallBtn.isEnabled = false
            } else if cmp < 0 {
                otaCompatBadge.stringValue = "发现新版本"
                otaCompatBadge.textColor = CheckLevel.ok.color
                otaCompatBadge.layer?.backgroundColor = CheckLevel.ok.color.withAlphaComponent(0.16).cgColor
                otaInstallBtn.title = "下载并更新至 \(rel.tag)"
                otaInstallBtn.isEnabled = !busy
            } else {
                otaCompatBadge.stringValue = "已是最新"
                otaCompatBadge.textColor = .systemBlue
                otaCompatBadge.layer?.backgroundColor = NSColor.systemBlue.withAlphaComponent(0.16).cgColor
                otaInstallBtn.title = "重新安装 \(rel.tag)"
                otaInstallBtn.isEnabled = !busy
            }
        } else {
            otaInstallBtn.isEnabled = false
        }
    }

    @objc private func otaMirrorChanged() {
        if let m = OtaMirrorMode(rawValue: otaMirrorPopup.indexOfSelectedItem) {
            otaManager.mirrorMode = m
        }
    }

    @objc private func otaCheckOnline() {
        otaLogView.string = "▶ 正在查询 GitHub Releases (\(otaManager.repoSlug))…"
        otaManager.checkLatestRelease { [weak self] result in
            guard let self = self else { return }
            switch result {
            case .failure(let err):
                self.otaLogView.string += "\n❌ 检查失败：\(err.localizedDescription)\n💡 提示：若无法直连 GitHub，可手动下载 O1-macOSPack-jinghu-*.zip 后点击「选择本地更新包 (.zip)」进行离线 OTA。"
            case .success(let rel):
                let notes = rel.body.trimmingCharacters(in: .whitespacesAndNewlines)
                self.otaLogView.string = """
                ✓ 发现最新 Release：\(rel.name) (\(rel.tag))
                • 适配包：\(rel.packAssetName) (\(String(format: "%.2f", Double(rel.packSizeBytes) / (1024 * 1024))) MiB)
                • SHA256SUMS.txt：\(rel.sumsDownloadURL != nil ? "已附带（下载后自动核验）" : "未附带（将核验包内清单）")

                --- 更新日志 ---
                \(notes.isEmpty ? "(无更新说明)" : notes)
                """
            }
            self.refreshOtaUI()
        }
    }

    @objc private func otaDownloadAndInstall() {
        guard let rel = otaManager.latestRelease else { return }
        otaLogView.string = ""
        otaManager.downloadReleasePack(rel) { [weak self] dlRes in
            guard let self = self else { return }
            switch dlRes {
            case .failure(let err):
                let alert = NSAlert()
                alert.alertStyle = .warning
                alert.messageText = "下载更新包失败"
                alert.informativeText = err.localizedDescription + "\n\n建议：在上方「下载源」切换镜像加速，或手动下载后使用「选择本地更新包 (.zip)」。"
                alert.addButton(withTitle: "好的")
                alert.runModal()
            case .success(let zipPath):
                self.verifyAndConfirmApply(zipPath: zipPath)
            }
        }
    }

    @objc private func otaPickLocalZip() {
        let panel = NSOpenPanel()
        panel.title = "选择 O1-macOSPack-jinghu 更新包 (.zip)"
        panel.allowedContentTypes = [.zip]
        panel.allowsMultipleSelection = false
        panel.canChooseDirectories = false
        guard panel.runModal() == .OK, let url = panel.url else { return }
        otaLogView.string = "▶ 已选择本地更新包：\(url.path)\n▶ 正在执行只读完整性与签名门禁校验…"
        otaProgressBar.doubleValue = 0.25
        otaProgressLabel.stringValue = "正在校验本地更新包 SHA256SUMS.txt 与内核门禁…"
        verifyAndConfirmApply(zipPath: url.path)
    }

    private func verifyAndConfirmApply(zipPath: String) {
        otaManager.verifyLocalPack(zipPath: zipPath) { [weak self] vres in
            guard let self = self else { return }
            switch vres {
            case .failure(let err):
                self.otaProgressBar.doubleValue = 0
                self.otaProgressLabel.stringValue = "更新包校验未通过"
                self.otaLogView.string += "\n❌ 校验未通过：\(err.localizedDescription)"
                let alert = NSAlert()
                alert.alertStyle = .critical
                alert.messageText = "更新包校验失败，已拦截刷写"
                alert.informativeText = err.localizedDescription
                alert.addButton(withTitle: "好的")
                alert.runModal()
            case .success(let info):
                self.otaLogView.string += String(format: "\n✓ 包内校验 100%% 通过：v%@ | os_build=%@ | %d 个文件 | kernel=%.2f MiB (@0x8=%@, @0x8008=%@)",
                                                 info.packVersion, info.packOsBuild, info.verifiedFiles,
                                                 info.kernelSizeMB, info.kernelSub0, info.kernelSub8k)
                if !info.sameOsBuild {
                    self.otaProgressBar.doubleValue = 0
                    self.otaProgressLabel.stringValue = "检测到跨 macOS 大版本更新，需使用 O1 一键部署工具"
                    let alert = NSAlert()
                    alert.alertStyle = .informational
                    alert.messageText = "检测到跨 macOS 大版本升级 (\(info.runningOsBuild) → \(info.packOsBuild))"
                    alert.informativeText = "本机 OTA 仅用于同一 macOS 版本内的驱动 / 内核 / GPU 更新。\n\n为确保系统卷 (SHNGROOT) 与内核版本一致且 100% 保留您的 APFS 用户数据，请使用 Windows / Linux 端「O1 多系统一键部署工具」执行保留数据原地升级。"
                    alert.addButton(withTitle: "好的")
                    alert.runModal()
                    return
                }

                let ovDesc = info.overlayTargets.isEmpty ? "无" : info.overlayTargets.joined(separator: ", ")
                let confirm = NSAlert()
                confirm.alertStyle = .informational
                confirm.messageText = "确认安装适配包 v\(info.packVersion) (\(info.packOsBuild))？"
                confirm.informativeText = """
                • 全量 SHA-256 校验：\(info.verifiedFiles) 个文件 100% 通过
                • 内核门禁：\(String(format: "%.2f", info.kernelSizeMB)) MiB (arm64e @0x8=\(info.kernelSub0), @0x8008=\(info.kernelSub8k))
                • 更新范围：仅更新 ESP 启动载荷与 xnu boot-args（自动保留分区 LBA；APFS 用户数据零触碰）
                • 附带组件 (system_overlay)：\(ovDesc)

                点击「开始写入 ESP」后将请求系统管理员密码，写完自动执行 100% SHA-256 回读复核。
                """
                confirm.addButton(withTitle: "开始写入 ESP")
                confirm.addButton(withTitle: "取消")
                guard confirm.runModal() == .alertFirstButtonReturn else {
                    self.otaProgressLabel.stringValue = "已取消安装"
                    return
                }

                self.otaManager.applyPackElevated(zipPath: zipPath) { [weak self] applyRes in
                    guard let self = self else { return }
                    switch applyRes {
                    case .failure(let err):
                        let alert = NSAlert()
                        alert.alertStyle = .warning
                        alert.messageText = "OTA 更新未完成"
                        alert.informativeText = err.localizedDescription
                        alert.addButton(withTitle: "好的")
                        alert.runModal()
                    case .success:
                        let done = NSAlert()
                        done.alertStyle = .informational
                        done.messageText = "适配包 v\(info.packVersion) 安装成功！"
                        done.informativeText = "所有 ESP 启动载荷已写入并通过 100% SHA-256 磁盘回读核验。\n是否立即重启平板以应用新版本？"
                        done.addButton(withTitle: "立即重启")
                        done.addButton(withTitle: "稍后手动重启")
                        if done.runModal() == .alertFirstButtonReturn {
                            let p = Process()
                            p.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
                            p.arguments = ["-e", "tell application \"System Events\" to restart"]
                            try? p.run()
                        }
                    }
                }
            }
        }
    }

    @objc private func otaOpenReleasesWeb() {
        if let u = URL(string: otaManager.releasesPageURL) {
            NSWorkspace.shared.open(u)
        }
    }

    private func buildPenTab() -> NSView {
        let v = NSView(frame: NSRect(x: 0, y: 0, width: 820, height: 510))

        let title = NSTextField(labelWithString: "小米焦点触控笔 (Focus Pen M80P / P81C) 与 SC9625 磁吸充电控制")
        title.font = .boldSystemFont(ofSize: 15)
        title.frame = NSRect(x: 16, y: 472, width: 780, height: 24)
        v.addSubview(title)

        let hint = NSTextField(labelWithString: "已内置到本菜单栏工具中（无需单独运行 Focus Pen 窗口）；若搜不到笔，磁吸顶部笔座 2 秒再取下即可唤醒。")
        hint.font = .systemFont(ofSize: 12)
        hint.textColor = .secondaryLabelColor
        hint.frame = NSRect(x: 16, y: 448, width: 788, height: 18)
        v.addSubview(hint)

        penStatusLabel.font = .systemFont(ofSize: 13.5, weight: .semibold)
        penStatusLabel.frame = NSRect(x: 16, y: 416, width: 788, height: 22)
        v.addSubview(penStatusLabel)

        let btns: [(String, Selector)] = [
            ("一键连接笔", #selector(penConnect)),
            ("重新扫描", #selector(penRescan)),
            ("安全配对", #selector(penForcePair)),
            ("断开", #selector(penDisconnect)),
            ("磁吸唤醒", #selector(penDockWake)),
            ("磁吸充电", #selector(penDockCharge)),
            ("停充", #selector(penDockStop)),
            ("热恢复蓝牙", #selector(handleHotRecoverBt))
        ]
        var bx: CGFloat = 16
        for (label, sel) in btns {
            let b = NSButton(title: label, target: self, action: sel)
            b.bezelStyle = .rounded
            b.sizeToFit()
            let w = max(72, b.frame.width + 8)
            b.frame = NSRect(x: bx, y: 372, width: w, height: 32)
            v.addSubview(b)
            bx += w + 6
        }

        let diagBox = NSView(frame: NSRect(x: 16, y: 206, width: 788, height: 152))
        diagBox.wantsLayer = true
        diagBox.layer?.cornerRadius = 12
        diagBox.layer?.backgroundColor = NSColor.controlBackgroundColor.withAlphaComponent(0.65).cgColor
        diagBox.layer?.borderWidth = 1
        diagBox.layer?.borderColor = NSColor.separatorColor.withAlphaComponent(0.35).cgColor

        penDockLabel.frame = NSRect(x: 14, y: 84, width: 760, height: 58)
        penDockLabel.font = .monospacedSystemFont(ofSize: 11.5, weight: .regular)
        diagBox.addSubview(penDockLabel)

        penGoodixLabel.frame = NSRect(x: 14, y: 12, width: 760, height: 66)
        penGoodixLabel.font = .monospacedSystemFont(ofSize: 11.5, weight: .regular)
        penGoodixLabel.textColor = .secondaryLabelColor
        diagBox.addSubview(penGoodixLabel)
        v.addSubview(diagBox)

        penLogView.isEditable = false
        penLogView.font = .monospacedSystemFont(ofSize: 11, weight: .regular)
        let scroll = NSScrollView(frame: NSRect(x: 16, y: 16, width: 788, height: 176))
        scroll.documentView = penLogView
        scroll.hasVerticalScroller = true
        scroll.borderType = .bezelBorder
        v.addSubview(scroll)
        return v
    }

    func selectPenTab() { tabView.selectTabViewItem(withIdentifier: "pen") }

    func refreshPenUI() {
        if let pc = penController {
            penStatusLabel.stringValue = pc.statusText
            penLogView.string = pc.logLines.joined(separator: "\n")
            penLogView.scrollToEndOfDocument(nil)
        }
        penDockLabel.stringValue = readSysctlString("kern.jinghu_dock_status") ?? "SC9625 磁吸笔座：未检测到"
        let sty = readSysctlString("kern.jinghu_stylus_status") ?? ""
        let lines = sty.split(separator: "\n").prefix(4).joined(separator: "\n")
        penGoodixLabel.stringValue = lines.isEmpty ? "Goodix 7997F：未检测到" : lines
    }

    @objc private func penConnect()    { penController?.connectKnownPen(auto: false) }
    @objc private func penRescan()     { penController?.rescan() }
    @objc private func penForcePair()  { penController?.forcePair() }
    @objc private func penDisconnect() { penController?.disconnect() }
    @objc private func penDockWake()   { penController?.setDockTxMode(1, desc: "8秒唤醒脉冲"); refreshPenUI() }
    @objc private func penDockCharge() { penController?.setDockTxMode(2, desc: "安全磁吸充电"); refreshPenUI() }
    @objc private func penDockStop()   { penController?.setDockTxMode(0, desc: "停止无线发射"); refreshPenUI() }
    @objc private func handleHotRecoverBt() { onHotRecoverBluetooth?() }

    private func buildOverviewTab() -> NSView {
        let scroll = NSScrollView(frame: NSRect(x: 0, y: 0, width: 820, height: 510))
        scroll.hasVerticalScroller = true
        scroll.drawsBackground = false
        cardsContainer.frame = NSRect(x: 0, y: 0, width: 800, height: 540)
        scroll.documentView = cardsContainer
        return scroll
    }

    private func buildTelemetryTab() -> NSView {
        let v = NSView(frame: NSRect(x: 0, y: 0, width: 820, height: 510))
        let w: CGFloat = 392, h: CGFloat = 148
        chartPower.frame = NSRect(x: 10, y: 350, width: w, height: h)
        chartPower.titleText = "实时充放电功率 (W)"
        chartPower.strokeColor = .systemGreen
        chartTemp.frame = NSRect(x: 414, y: 350, width: w, height: h)
        chartTemp.titleText = "电池与机身温度 (°C)"
        chartTemp.strokeColor = .systemOrange
        chartTemp.fixedMin = 20; chartTemp.fixedMax = 48

        chartGpu.frame = NSRect(x: 10, y: 190, width: w, height: h)
        chartGpu.titleText = "Immortalis-G925 GPU 频率 (MHz)"
        chartGpu.strokeColor = .systemBlue
        chartGpu.fixedMin = 0; chartGpu.fixedMax = 1300

        chartMem.frame = NSRect(x: 414, y: 190, width: w, height: h)
        chartMem.titleText = "统一内存占用 (%)"
        chartMem.strokeColor = .systemPurple
        chartMem.fixedMin = 0; chartMem.fixedMax = 100

        v.addSubview(chartPower)
        v.addSubview(chartTemp)
        v.addSubview(chartGpu)
        v.addSubview(chartMem)

        let box = NSView(frame: NSRect(x: 10, y: 16, width: 796, height: 160))
        box.wantsLayer = true
        box.layer?.cornerRadius = 12
        box.layer?.backgroundColor = NSColor.controlBackgroundColor.withAlphaComponent(0.65).cgColor
        box.layer?.borderWidth = 1
        box.layer?.borderColor = NSColor.separatorColor.withAlphaComponent(0.35).cgColor

        telemetryText.frame = NSRect(x: 14, y: 10, width: 768, height: 140)
        telemetryText.font = NSFont.monospacedSystemFont(ofSize: 12, weight: .regular)
        telemetryText.textColor = .labelColor
        box.addSubview(telemetryText)
        v.addSubview(box)
        return v
    }

    private func buildBenchTab() -> NSView {
        let v = NSView(frame: NSRect(x: 0, y: 0, width: 820, height: 510))

        metalCanvas.frame = NSRect(x: 14, y: 248, width: 792, height: 248)
        metalCanvas.wantsLayer = true
        metalCanvas.layer?.cornerRadius = 12
        metalCanvas.layer?.masksToBounds = true
        metalCanvas.layer?.borderWidth = 1
        metalCanvas.layer?.borderColor = NSColor.separatorColor.withAlphaComponent(0.4).cgColor
        metalCanvas.onFpsUpdate = { [weak self] fps, avg, p95 in
            self?.benchFpsLabel.stringValue = String(format: "实时 Metal 渲染: %.1f FPS  |  帧耗时 avg %.2f ms  |  P95 %.2f ms", fps, avg, p95)
        }
        v.addSubview(metalCanvas)

        benchFpsLabel.frame = NSRect(x: 16, y: 214, width: 788, height: 24)
        benchFpsLabel.font = NSFont.monospacedDigitSystemFont(ofSize: 13.5, weight: .semibold)
        v.addSubview(benchFpsLabel)

        metalToggleBtn.target = self
        metalToggleBtn.action = #selector(toggleMetalBench)
        metalToggleBtn.bezelStyle = .rounded
        metalToggleBtn.frame = NSRect(x: 14, y: 168, width: 190, height: 34)
        v.addSubview(metalToggleBtn)

        let blurBtn = NSButton(title: "3200×2136 液态玻璃模糊跑分", target: self, action: #selector(runGpuBlurBench))
        blurBtn.bezelStyle = .rounded
        blurBtn.frame = NSRect(x: 216, y: 168, width: 220, height: 34)
        v.addSubview(blurBtn)

        let cpuBtn = NSButton(title: "X925 单核/多核 CPU 跑分", target: self, action: #selector(runCpuBench))
        cpuBtn.bezelStyle = .rounded
        cpuBtn.frame = NSRect(x: 448, y: 168, width: 190, height: 34)
        v.addSubview(cpuBtn)

        let awakeBtn = NSButton(title: "切换防休眠", target: self, action: #selector(handleKeepAwake))
        awakeBtn.bezelStyle = .rounded
        awakeBtn.frame = NSRect(x: 650, y: 168, width: 156, height: 34)
        v.addSubview(awakeBtn)

        let resBox = NSView(frame: NSRect(x: 14, y: 18, width: 792, height: 136))
        resBox.wantsLayer = true
        resBox.layer?.cornerRadius = 12
        resBox.layer?.backgroundColor = NSColor.controlBackgroundColor.withAlphaComponent(0.65).cgColor
        resBox.layer?.borderWidth = 1
        resBox.layer?.borderColor = NSColor.separatorColor.withAlphaComponent(0.35).cgColor
        benchResultBox.frame = NSRect(x: 14, y: 12, width: 764, height: 112)
        benchResultBox.font = NSFont.monospacedSystemFont(ofSize: 12.5, weight: .regular)
        resBox.addSubview(benchResultBox)
        v.addSubview(resBox)
        return v
    }

    func update(snapshot s: TelemetrySnapshot, checks: [SubsystemItem]) {
        latestSnap = s
        let pwrStr = String(format: "%+.1fW", s.battWatts)
        bannerSub.stringValue = "macOS 27.3 (arm64e) · \(s.dispPxW)×\(s.dispPxH)@\(Int(round(s.dispHz)))Hz · GPU \(s.gpuMhz)MHz · \(s.battSoc)% (\(pwrStr), \(String(format: "%.1f°C", s.battTempC))) · 运行 \(s.uptimeStr)"

        // Build or update 2-column subsystem cards
        let cols = 2
        let cardW: CGFloat = 386
        let cardH: CGFloat = 78
        let gap: CGFloat = 12
        let rows = (checks.count + cols - 1) / cols
        let totalH = max(510, CGFloat(rows) * (cardH + gap) + 20)
        cardsContainer.frame = NSRect(x: 0, y: 0, width: 804, height: totalH)

        if cardViews.count != checks.count {
            cardsContainer.subviews.forEach { $0.removeFromSuperview() }
            cardViews.removeAll()
            for idx in 0..<checks.count {
                let col = idx % cols
                let row = idx / cols
                let x = 10 + CGFloat(col) * (cardW + gap)
                let y = totalH - 12 - CGFloat(row + 1) * cardH - CGFloat(row) * gap

                let card = NSView(frame: NSRect(x: x, y: y, width: cardW, height: cardH))
                card.wantsLayer = true
                card.layer?.cornerRadius = 12
                card.layer?.backgroundColor = NSColor.controlBackgroundColor.withAlphaComponent(0.7).cgColor
                card.layer?.borderWidth = 1
                card.layer?.borderColor = NSColor.separatorColor.withAlphaComponent(0.32).cgColor

                let ic = NSImageView(frame: NSRect(x: 12, y: 26, width: 24, height: 24))
                let title = NSTextField(labelWithString: "")
                title.frame = NSRect(x: 44, y: 50, width: 274, height: 18)
                title.font = NSFont.systemFont(ofSize: 13, weight: .semibold)
                title.lineBreakMode = .byTruncatingTail

                let badge = NSTextField(labelWithString: "")
                badge.frame = NSRect(x: cardW - 58, y: 50, width: 46, height: 18)
                badge.alignment = .center
                badge.font = NSFont.systemFont(ofSize: 11, weight: .bold)
                badge.wantsLayer = true
                badge.layer?.cornerRadius = 6
                badge.layer?.masksToBounds = true

                let sum = NSTextField(labelWithString: "")
                sum.frame = NSRect(x: 44, y: 29, width: cardW - 54, height: 17)
                sum.font = NSFont.monospacedDigitSystemFont(ofSize: 11.8, weight: .medium)
                sum.textColor = .labelColor
                sum.lineBreakMode = .byTruncatingTail

                let det = NSTextField(labelWithString: "")
                det.frame = NSRect(x: 44, y: 9, width: cardW - 54, height: 16)
                det.font = NSFont.monospacedDigitSystemFont(ofSize: 10.8, weight: .regular)
                det.textColor = .secondaryLabelColor
                det.lineBreakMode = .byTruncatingTail

                card.addSubview(ic); card.addSubview(title); card.addSubview(badge); card.addSubview(sum); card.addSubview(det)
                cardsContainer.addSubview(card)
                cardViews.append((ic, title, sum, det, badge, card))
            }
        }

        for (i, item) in checks.enumerated() {
            let (ic, title, sum, det, badge, _) = cardViews[i]
            ic.image = NSImage(systemSymbolName: item.icon, accessibilityDescription: nil)?
                .withSymbolConfiguration(.init(pointSize: 18, weight: .medium))
            ic.contentTintColor = item.level.color
            title.stringValue = item.title
            sum.stringValue = item.summary
            det.stringValue = item.detail
            badge.stringValue = item.level.badge
            badge.textColor = item.level.color
            badge.layer?.backgroundColor = item.level.color.withAlphaComponent(0.16).cgColor
        }

        // Update sparklines
        chartPower.push(s.battWatts, label: String(format: "%+.1f W", s.battWatts))
        chartTemp.push(s.battTempC, label: String(format: "%.1f °C", s.battTempC))
        chartGpu.push(Double(s.gpuMhz), label: "\(s.gpuMhz) MHz (T\(s.dvfsTier))")
        chartMem.push(s.memPct, label: String(format: "%.1f / %.2f GB", s.memUsedGB, s.memTotalGB))
        refreshStorageButton(info: s.storageInfo)

        let socStr = s.socTempC > 0 ? " | SoC \(s.socTempC) °C" : ""
        let dlLine = (s.dlOk &+ s.dlLate &+ s.dlMiss) > 0
            ? "120Hz VSYNC  : 准时 \(s.dlOk) / 逼近 \(s.dlLate) / 丢帧 \(s.dlMiss) (HW=\(s.dlHwUsed), 裕量 \(s.dlMinMarginUs) µs, 周期 \(s.dlPeriodUs) µs) | SchedV3 up=\(s.schedUpMig) eb=\(s.schedEBlock)"
            : "XNU Sched V3 : up=\(s.schedUpMig) eb=\(s.schedEBlock) rot=\(s.schedPRot) | 蓝牙 \(s.btReady ? "READY" : "待机") (自愈 \(s.btRecoveries) 次)"
        let btShort = s.btStatusRaw.isEmpty ? "未读取" : (s.btReady ? "READY (自愈 \(s.btRecoveries) 次)" : "恢复中/待唤醒")
        telemetryText.font = NSFont.monospacedSystemFont(ofSize: 11.4, weight: .regular)
        telemetryText.stringValue = """
        SoC 集群频率 : A520 \(s.cpuMhz[0]) | A725L \(s.cpuMhz[1]) | A725H \(s.cpuMhz[2]) | X925 \(s.cpuMhz[3]) MHz (PM R\(s.pmRegime)/T\(s.dvfsTier))\(socStr)
        GPU & 内存   : Immortalis-G925 @ \(s.gpuMhz) MHz | LPDDR5T @ \(s.ddrMbps) MT/s | Mali Drain = \(s.maliDrainUs) µs
        显示与硬解   : DPU RCH9 TBU \(s.tbuFlips) 帧 (跳过 \(s.tbuSkips), 故障 \(s.tbuFaults)) | VC9000D \(s.vdecOkFrames) 帧 (\(s.vdecHwOn ? "\(s.vdecClkMhz)MHz" : "0MHz"))
        \(dlLine)
        电池与快充   : \(s.battSoc)% | \(String(format: "%.3f", Double(s.battMv)/1000.0)) V | \(s.battMa >= 0 ? "+" : "")\(s.battMa) mA | \(String(format: "%+.2f", s.battWatts)) W | 电池 \(String(format: "%.1f", s.battTempC)) °C
        网络与蓝牙   : IP \(s.wifiIp ?? "未连接") | ↓ \(String(format: "%.1f", s.netRxKBps)) ↑ \(String(format: "%.1f", s.netTxKBps)) KB/s | 蓝牙 \(btShort) | Load \(String(format: "%.2f", s.loadAvg.0))
        """
        refreshPenUI()
    }

    @objc private func handleExport() { onExportReport?() }
    @objc private func handleKeepAwake() { onToggleKeepAwake?() }
    @objc private func handleExpandStorage() { onExpandStorage?() }

    func refreshStorageButton(info: StorageExpansionInfo) {
        if info.canExpand {
            otaExpandBtn.title = String(format: "一键扩容 (+%.0f GiB)", info.expandableGiB)
        } else {
            otaExpandBtn.title = "检查/补全储存空间"
        }
    }

    @objc private func toggleMetalBench() {
        metalRunning.toggle()
        if metalRunning {
            metalToggleBtn.title = "停止 Metal 实测"
            metalCanvas.start()
        } else {
            metalToggleBtn.title = "开始 120Hz Metal 实测"
            metalCanvas.stop()
        }
    }

    @objc private func runGpuBlurBench() {
        benchResultBox.stringValue = "正在运行 3200×2136 全屏 5×5 Liquid Glass 模糊压测 (30 遍)…"
        DispatchQueue.global(qos: .userInitiated).async {
            let msg = Self.executeGpuBlurBench()
            DispatchQueue.main.async { self.benchResultBox.stringValue = msg }
        }
    }

    @objc private func runCpuBench() {
        benchResultBox.stringValue = "正在运行玄戒 O1 X925 单核 + 10核 AMP 多核计算跑分…"
        DispatchQueue.global(qos: .userInitiated).async {
            let t0 = CFAbsoluteTimeGetCurrent()
            var acc: UInt64 = 0
            for i in 1...15_000_000 { acc &+= UInt64(i) &* 2654435761 }
            let singleMs = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0

            let t1 = CFAbsoluteTimeGetCurrent()
            let group = DispatchGroup()
            var partials = [UInt64](repeating: 0, count: 10)
            for core in 0..<10 {
                group.enter()
                DispatchQueue.global(qos: .userInteractive).async {
                    var s: UInt64 = 0
                    for i in 1...15_000_000 { s &+= UInt64(i &+ core) &* 2654435761 }
                    partials[core] = s
                    group.leave()
                }
            }
            group.wait()
            let multiMs = (CFAbsoluteTimeGetCurrent() - t1) * 1000.0
            let speedup = (singleMs * 10.0) / max(1.0, multiMs)
            let checksum = acc ^ partials.reduce(0, ^)
            let res = String(format: """
            ✅ 玄戒 O1 10核 AMP CPU 跑分完成 (校验 0x%llx)
            • X925 单核耗时 : %.1f ms  (Edge 调度优先落 Super 核)
            • 10核并行耗时  : %.1f ms  (等效多核加速比 %.2f×)
            """, checksum, singleMs, multiMs, speedup)
            DispatchQueue.main.async { self.benchResultBox.stringValue = res }
        }
    }

    private static func executeGpuBlurBench() -> String {
        guard let dev = MTLCreateSystemDefaultDevice(), let q = dev.makeCommandQueue() else {
            return "❌ 无法创建 Metal 设备"
        }
        let src = """
        #include <metal_stdlib>
        using namespace metal;
        struct VOut { float4 pos [[position]]; float2 uv; };
        vertex VOut vmain(uint vid [[vertex_id]]) {
            float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };
            VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid]*0.5 + 0.5; return o;
        }
        fragment half4 fblur(VOut in [[stage_in]], texture2d<half> tex [[texture(0)]], sampler s [[sampler(0)]]) {
            float2 ts = 1.0 / float2(tex.get_width(), tex.get_height());
            half4 acc = half4(0);
            for (int dy = -2; dy <= 2; ++dy)
                for (int dx = -2; dx <= 2; ++dx)
                    acc += tex.sample(s, in.uv + float2(dx, dy) * ts * 2.0);
            return acc * half(1.0 / 25.0);
        }
        """
        guard let lib = try? dev.makeLibrary(source: src, options: nil) else { return "❌ Metal 着色器编译失败" }
        let pd = MTLRenderPipelineDescriptor()
        pd.vertexFunction = lib.makeFunction(name: "vmain")
        pd.fragmentFunction = lib.makeFunction(name: "fblur")
        pd.colorAttachments[0].pixelFormat = .bgra8Unorm
        guard let pso = try? dev.makeRenderPipelineState(descriptor: pd) else { return "❌ PSO 创建失败" }
        let sd = MTLSamplerDescriptor(); sd.minFilter = .linear; sd.magFilter = .linear
        let samp = dev.makeSamplerState(descriptor: sd)!
        let td = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: 3200, height: 2136, mipmapped: false)
        td.storageMode = .private; td.usage = [.shaderRead, .renderTarget]
        guard let texA = dev.makeTexture(descriptor: td), let texB = dev.makeTexture(descriptor: td) else {
            return "❌ 分配 3200×2136 纹理失败"
        }
        for _ in 0..<3 {
            let cb = q.makeCommandBuffer()!
            let rpd = MTLRenderPassDescriptor()
            rpd.colorAttachments[0].texture = texB; rpd.colorAttachments[0].loadAction = .dontCare; rpd.colorAttachments[0].storeAction = .store
            let enc = cb.makeRenderCommandEncoder(descriptor: rpd)!
            enc.setRenderPipelineState(pso); enc.setFragmentTexture(texA, index: 0); enc.setFragmentSamplerState(samp, index: 0)
            enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3); enc.endEncoding()
            cb.commit(); cb.waitUntilCompleted()
        }
        let n = 30
        let t0 = CFAbsoluteTimeGetCurrent()
        var prev: MTLCommandBuffer?
        for i in 0..<n {
            let cb = q.makeCommandBuffer()!
            let rpd = MTLRenderPassDescriptor()
            rpd.colorAttachments[0].texture = (i % 2 == 0) ? texB : texA
            rpd.colorAttachments[0].loadAction = .dontCare; rpd.colorAttachments[0].storeAction = .store
            let enc = cb.makeRenderCommandEncoder(descriptor: rpd)!
            enc.setRenderPipelineState(pso)
            enc.setFragmentTexture((i % 2 == 0) ? texA : texB, index: 0)
            enc.setFragmentSamplerState(samp, index: 0)
            enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
            enc.endEncoding()
            cb.commit()
            prev?.waitUntilCompleted()
            prev = cb
        }
        prev?.waitUntilCompleted()
        let dt = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0
        let avg = dt / Double(n)
        let fps = 1000.0 / max(0.01, avg)
        return String(format: """
        ✅ Immortalis-G925 MC16 全屏 3200×2136 25-tap 液态玻璃模糊跑分完成
        • 设备名称 : %@ (显存工作集 %d MB)
        • 30 遍总耗时 : %.1f ms  |  单遍平均 : %.2f ms  |  等效吞吐 : %.1f FPS
        """, dev.name, Int(dev.recommendedMaxWorkingSetSize / (1024*1024)), dt, avg, fps)
    }

    func windowWillClose(_ notification: Notification) {
        if metalRunning {
            metalRunning = false
            metalToggleBtn.title = "开始 120Hz Metal 实测"
            metalCanvas.stop()
        }
    }
}

// MARK: - App Delegate & Menu Bar Controller

private final class JinghuStatusApp: NSObject, NSApplicationDelegate {
    private let collector = TelemetryCollector()
    private let penController = FocusPenController()
    private let vkbdController = VirtualKeyboardController()
    private var statusItem: NSStatusItem!
    private var menu = NSMenu()
    private var menuSummaryItem = NSMenuItem(title: "正在加载…", action: nil, keyEquivalent: "")
    private var menuSocItem = NSMenuItem(title: "", action: nil, keyEquivalent: "")
    private var menuVdecItem = NSMenuItem(title: "", action: nil, keyEquivalent: "")
    private var menuPenItem = NSMenuItem(title: "焦点笔：待机", action: #selector(showPenDashboard), keyEquivalent: "p")
    private var menuExpandStorageItem: NSMenuItem!
    private var menuAutoHideKbdItem: NSMenuItem!
    private var menuToggleVkbdItem: NSMenuItem!
    private var menuKeepAwakeItem: NSMenuItem!
    private var dashboard: DashboardWindowController?
    private var timer: Timer?
    private var sleepAssertionId: IOPMAssertionID = 0
    private var keepAwake = false
    private var latestSnap = TelemetrySnapshot()
    private var cachedStorageInfo = StorageExpansionInfo()
    private var storageProbeInFlight = false
    private var lastStorageProbeTime: Date = .distantPast

    private var currentPollInterval: TimeInterval = 5.0
    private var tickCount: Int = 0

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.accessory)
        setupMenuBar()
        penController.onStateChanged = { [weak self] in
            guard let self = self else { return }
            self.menuPenItem.title = "焦点笔：\(self.penController.statusText)"
            if self.dashboard?.window?.isVisible == true {
                self.dashboard?.refreshPenUI()
            }
        }
        penController.startIfUnlocked()
        DistributedNotificationCenter.default().addObserver(
            self, selector: #selector(onScreenUnlocked),
            name: Notification.Name("com.apple.screenIsUnlocked"), object: nil)
        vkbdController.sync()
        refreshStorageProbeAsync(force: true)
        let openDashboard = !CommandLine.arguments.contains("--menubar-only")
        if openDashboard {
            showDashboard()
        }
        refreshNow()
        rescheduleTimer(interval: openDashboard ? 2.0 : 5.0)
    }

    @objc private func onScreenUnlocked() {
        penController.onSessionReady()
        vkbdController.sync()
    }

    func applicationDidBecomeActive(_ notification: Notification) {
        penController.onSessionReady()
    }

    private func rescheduleTimer(interval: TimeInterval) {
        if timer != nil && abs(currentPollInterval - interval) < 0.1 { return }
        currentPollInterval = interval
        timer?.invalidate()
        timer = Timer.scheduledTimer(withTimeInterval: interval, repeats: true) { [weak self] _ in
            self?.refreshNow()
        }
        timer?.tolerance = interval * 0.30
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        if !flag { showDashboard() }
        return true
    }

    private func setupMenuBar() {
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        statusItem.button?.font = NSFont.monospacedDigitSystemFont(ofSize: 12, weight: .medium)
        statusItem.button?.title = "O1 · --%"

        let openItem = NSMenuItem(title: "打开 Pad 7 Ultra 硬件检测面板", action: #selector(showDashboard), keyEquivalent: "d")
        openItem.target = self
        menu.addItem(openItem)
        menu.addItem(.separator())

        menuSummaryItem.isEnabled = false
        menuSocItem.isEnabled = false
        menuVdecItem.isEnabled = false
        menuPenItem.target = self
        menu.addItem(menuSummaryItem)
        menu.addItem(menuSocItem)
        menu.addItem(menuVdecItem)
        menu.addItem(menuPenItem)
        let btHealItem = NSMenuItem(title: "热恢复蓝牙 (免重启 / 不断 Wi-Fi)…", action: #selector(hotRecoverBluetoothInteractive), keyEquivalent: "b")
        btHealItem.target = self
        menu.addItem(btHealItem)
        menu.addItem(.separator())

        menuKeepAwakeItem = NSMenuItem(title: "保持屏幕常亮 (防休眠)", action: #selector(toggleKeepAwake), keyEquivalent: "k")
        menuKeepAwakeItem.target = self
        menu.addItem(menuKeepAwakeItem)

        menuAutoHideKbdItem = NSMenuItem(title: "连接物理键盘时自动隐藏悬浮键盘", action: #selector(toggleAutoHideKbd), keyEquivalent: "")
        menuAutoHideKbdItem.target = self
        menuAutoHideKbdItem.state = vkbdController.autoHideEnabled ? .on : .off
        menu.addItem(menuAutoHideKbdItem)

        menuToggleVkbdItem = NSMenuItem(title: "显示悬浮虚拟键盘", action: #selector(toggleVirtualKeyboard), keyEquivalent: "")
        menuToggleVkbdItem.target = self
        menu.addItem(menuToggleVkbdItem)
        menu.addItem(.separator())

        menuExpandStorageItem = NSMenuItem(title: "一键补全 macOS 储存空间…", action: #selector(expandStorageInteractive), keyEquivalent: "s")
        menuExpandStorageItem.target = self
        menu.addItem(menuExpandStorageItem)

        let exportItem = NSMenuItem(title: "导出完整硬件诊断报告到桌面", action: #selector(exportReport), keyEquivalent: "e")
        exportItem.target = self
        menu.addItem(exportItem)

        let updateItem = NSMenuItem(title: "检查系统更新 (OTA)…", action: #selector(showUpdateDashboard), keyEquivalent: "u")
        updateItem.target = self
        menu.addItem(updateItem)
        menu.addItem(.separator())

        let quitItem = NSMenuItem(title: "退出 JinghuStatus", action: #selector(quitApp), keyEquivalent: "q")
        quitItem.target = self
        menu.addItem(quitItem)

        statusItem.menu = menu
    }

    @objc private func showPenDashboard() {
        showDashboard()
        dashboard?.selectPenTab()
        dashboard?.refreshPenUI()
    }

    @objc private func showUpdateDashboard() {
        showDashboard()
        dashboard?.selectUpdateTab(autoCheck: true)
    }

    @objc private func showDashboard() {
        if dashboard == nil {
            let d = DashboardWindowController()
            d.penController = penController
            d.onExportReport = { [weak self] in self?.exportReport() }
            d.onToggleKeepAwake = { [weak self] in self?.toggleKeepAwake() }
            d.onExpandStorage = { [weak self] in self?.expandStorageInteractive() }
            d.onHotRecoverBluetooth = { [weak self] in self?.hotRecoverBluetoothInteractive() }
            d.isKeepAwakeOn = { [weak self] in self?.keepAwake ?? false }
            dashboard = d
        }
        NSApp.activate(ignoringOtherApps: true)
        dashboard?.showWindow(nil)
        dashboard?.window?.makeKeyAndOrderFront(nil)
        rescheduleTimer(interval: 2.0)
        let checks = collector.buildSubsystemChecks(latestSnap)
        dashboard?.update(snapshot: latestSnap, checks: checks)
    }

    @objc private func toggleKeepAwake() {
        if keepAwake {
            if sleepAssertionId != 0 {
                IOPMAssertionRelease(sleepAssertionId)
                sleepAssertionId = 0
            }
            keepAwake = false
        } else {
            let rc = IOPMAssertionCreateWithName(
                kIOPMAssertionTypePreventUserIdleDisplaySleep as CFString,
                IOPMAssertionLevel(kIOPMAssertionLevelOn),
                "JinghuStatus Keep Awake" as CFString,
                &sleepAssertionId
            )
            keepAwake = (rc == kIOReturnSuccess)
        }
        menuKeepAwakeItem.state = keepAwake ? .on : .off
    }

    @objc private func toggleAutoHideKbd() {
        vkbdController.autoHideEnabled = !vkbdController.autoHideEnabled
        menuAutoHideKbdItem.state = vkbdController.autoHideEnabled ? .on : .off
        vkbdController.sync()
        menuToggleVkbdItem.state = vkbdController.isVirtualKeyboardEnabled() ? .on : .off
    }

    @objc private func toggleVirtualKeyboard() {
        vkbdController.toggleManual()
        menuToggleVkbdItem.state = vkbdController.isVirtualKeyboardEnabled() ? .on : .off
    }

    private func refreshStorageProbeAsync(force: Bool = false) {
        if storageProbeInFlight { return }
        if !force && Date().timeIntervalSince(lastStorageProbeTime) < 30.0 { return }
        storageProbeInFlight = true
        DispatchQueue.global(qos: .utility).async {
            let info = StorageExpansionManager.probe()
            DispatchQueue.main.async {
                self.cachedStorageInfo = info
                self.lastStorageProbeTime = Date()
                self.storageProbeInFlight = false
                if info.canExpand {
                    self.menuExpandStorageItem.title = String(format: "一键补全储存空间 (+%.1f GiB 可用)…", info.expandableGiB)
                } else if info.currentTotalBytes > 0 {
                    self.menuExpandStorageItem.title = String(format: "储存空间状态 (%.1f GiB 已满载)…", info.currentGiB)
                } else {
                    self.menuExpandStorageItem.title = "一键补全 macOS 储存空间…"
                }
                self.dashboard?.refreshStorageButton(info: info)
            }
        }
    }

    @objc private func expandStorageInteractive() {
        NSApp.activate(ignoringOtherApps: true)
        DispatchQueue.global(qos: .userInitiated).async {
            let info = StorageExpansionManager.probe()
            DispatchQueue.main.async {
                self.cachedStorageInfo = info
                self.lastStorageProbeTime = Date()
                self.dashboard?.refreshStorageButton(info: info)

                guard !info.containerDisk.isEmpty else {
                    let a = NSAlert()
                    a.alertStyle = .warning
                    a.messageText = "未能识别 APFS 数据容器"
                    a.informativeText = "请确认当前运行在 Pad 7 Ultra macOS 环境下，或运行 diskutil list 检查磁盘状态。"
                    a.addButton(withTitle: "好的")
                    a.runModal()
                    return
                }

                if !info.canExpand {
                    let a = NSAlert()
                    a.alertStyle = .informational
                    if info.wholeDiskBytes <= 70_000_000_000 {
                        a.messageText = String(format: "底层虚拟盘当前为 %.1f GiB，暂无可扩空间", info.wholeGiB)
                        a.informativeText = "原因可能是：\n1. 尚未重启进入 v1.0.8+ 内核；\n2. 最初分配给 macOS (linux 分区) 的总容量 ≤ 85 GiB（前 20 GiB 固定为只读系统，数据盘 64 GiB 已占满）。"
                    } else {
                        a.messageText = String(format: "储存空间已满载 (%.1f GiB)", info.currentGiB)
                        a.informativeText = String(format: "APFS 容器 (/dev/%@) 已用满底层 SHNGDATA 全部容量 (%.1f GiB)，当前剩余可用 %.1f GiB，无需重复扩容。", info.containerDisk, info.wholeGiB, info.availGiB)
                    }
                    a.addButton(withTitle: "好的")
                    a.runModal()
                    return
                }

                let confirm = NSAlert()
                confirm.alertStyle = .informational
                confirm.messageText = String(format: "发现 +%.1f GiB 可用未分配空间，是否一键在线无损扩容？", info.expandableGiB)
                confirm.informativeText = String(format: """
                • APFS 容器盘符：/dev/%@（底层 /dev/%@）
                • 当前容器容量：%.2f GiB（可用 %.2f GiB）
                • 底层磁盘总容量：%.2f GiB
                • 预计扩容增量：+%.2f GiB

                在线扩容采用原生 diskutil apfs resizeContainer，零丢数据、无需重启。点击「开始扩容」后将请求管理员授权。
                """, info.containerDisk, info.physStore.isEmpty ? info.physWhole : info.physStore,
                     info.currentGiB, info.availGiB, info.wholeGiB, info.expandableGiB)
                confirm.addButton(withTitle: "开始无损扩容")
                confirm.addButton(withTitle: "取消")
                guard confirm.runModal() == .alertFirstButtonReturn else { return }

                StorageExpansionManager.expandElevated(info: info) { res in
                    switch res {
                    case .failure(let err):
                        let a = NSAlert()
                        a.alertStyle = .warning
                        a.messageText = "储存空间扩容未完成"
                        a.informativeText = err.localizedDescription
                        a.addButton(withTitle: "好的")
                        a.runModal()
                    case .success(let after):
                        self.cachedStorageInfo = after
                        self.lastStorageProbeTime = Date()
                        self.dashboard?.refreshStorageButton(info: after)
                        let a = NSAlert()
                        a.alertStyle = .informational
                        a.messageText = "储存空间补全成功！"
                        a.informativeText = String(format: "macOS 数据卷已在线无损扩容：\n• 扩容前：%.2f GiB\n• 扩容后：%.2f GiB（可用 %.2f GiB）\n\n无需重启，所有数据 100%% 完好保留。", info.currentGiB, after.currentGiB, after.availGiB)
                        a.addButton(withTitle: "太棒了")
                        a.runModal()
                    }
                }
            }
        }
    }

    @objc private func hotRecoverBluetoothInteractive() {
        NSApp.activate(ignoringOtherApps: true)
        guard readSysctlString("kern.jinghu_bt_status") != nil else {
            let a = NSAlert()
            a.alertStyle = .warning
            a.messageText = "当前内核尚未包含蓝牙热恢复接口"
            a.informativeText = "请先通过「系统更新与存储」升级至 v1.0.13 及以上内核，即可使用免重启蓝牙热恢复。"
            a.addButton(withTitle: "好的")
            a.runModal()
            return
        }
        let confirm = NSAlert()
        confirm.alertStyle = .informational
        confirm.messageText = "确认执行 MT6639 蓝牙独立热恢复？"
        confirm.informativeText = "将仅重置蓝牙核心 (GPIO_114 + BT RGU) 并重新下载补丁，约耗时 2.5 秒：\n• 不会重启平板，Wi-Fi 与网络保持不断线\n• 已配对的焦点笔/蓝牙外设将自动重连\n\n点击「立即热恢复」后将请求管理员授权。"
        confirm.addButton(withTitle: "立即热恢复")
        confirm.addButton(withTitle: "取消")
        guard confirm.runModal() == .alertFirstButtonReturn else { return }

        let cmd = "/usr/sbin/sysctl -w kern.jinghu_bt_reset=1"
        let appleScript = "do shell script \"\(appleScriptEscape(cmd))\" with administrator privileges with prompt \"Pad 7 Ultra 硬件助手需要管理员权限执行蓝牙芯片独立热恢复（不断 Wi-Fi、无需重启）。\""
        DispatchQueue.global(qos: .userInitiated).async {
            let t0 = CFAbsoluteTimeGetCurrent()
            let p = Process()
            p.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
            p.arguments = ["-e", appleScript]
            let outPipe = Pipe(), errPipe = Pipe()
            p.standardOutput = outPipe; p.standardError = errPipe
            do {
                try p.run()
                let outStr = String(data: outPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
                let errStr = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
                p.waitUntilExit()
                guard p.terminationStatus == 0 else {
                    let combined = (errStr + "\n" + outStr).trimmingCharacters(in: .whitespacesAndNewlines)
                    let canceled = combined.contains("-128") || combined.localizedCaseInsensitiveContains("User canceled")
                    DispatchQueue.main.async {
                        let a = NSAlert()
                        a.alertStyle = .warning
                        a.messageText = canceled ? "已取消蓝牙热恢复" : "蓝牙热恢复触发失败"
                        a.informativeText = canceled ? "未对蓝牙子系统做任何更改。" : combined
                        a.addButton(withTitle: "好的")
                        a.runModal()
                    }
                    return
                }
                // Wait up to 6s for stage=READY
                var finalStatus = ""
                var ready = false
                for _ in 0..<24 {
                    Thread.sleep(forTimeInterval: 0.25)
                    let st = readSysctlString("kern.jinghu_bt_status") ?? ""
                    finalStatus = st
                    if st.contains("stage=READY") && !st.contains("rec=0 ") {
                        ready = true
                        break
                    }
                }
                if !ready {
                    finalStatus = readSysctlString("kern.jinghu_bt_status") ?? finalStatus
                    ready = finalStatus.contains("stage=READY")
                }
                let elapsed = CFAbsoluteTimeGetCurrent() - t0
                DispatchQueue.main.async {
                    self.refreshNow()
                    if ready {
                        self.penController.connectKnownPen(auto: false)
                    }
                    let a = NSAlert()
                    a.alertStyle = ready ? .informational : .warning
                    a.messageText = ready ? String(format: "蓝牙热恢复成功 (%.2f 秒)", elapsed) : "蓝牙热恢复已触发，仍在初始化中"
                    a.informativeText = "当前内核蓝牙状态：\n\(finalStatus)"
                    a.addButton(withTitle: "好的")
                    a.runModal()
                }
            } catch {
                DispatchQueue.main.async {
                    let a = NSAlert()
                    a.alertStyle = .warning
                    a.messageText = "执行失败"
                    a.informativeText = error.localizedDescription
                    a.addButton(withTitle: "好的")
                    a.runModal()
                }
            }
        }
    }

    @objc private func exportReport() {
        let s = latestSnap
        let checks = collector.buildSubsystemChecks(s)
        let df = DateFormatter(); df.dateFormat = "yyyyMMdd_HHmmss"
        let fname = "JinghuDiag_\(df.string(from: Date())).txt"
        let path = (NSHomeDirectory() as NSString).appendingPathComponent("Desktop/\(fname)")
        var lines: [String] = []
        lines.append("=== Xiaomi Pad 7 Ultra (jinghu / XRING O1) macOS 27.3 硬件诊断报告 ===")
        lines.append("生成时间: \(Date())  |  已运行: \(s.uptimeStr)")
        lines.append("屏幕: \(s.dispPxW)x\(s.dispPxH) (逻辑 \(s.dispLogW)x\(s.dispLogH)) @ \(String(format: "%.2f", s.dispHz)) Hz")
        lines.append("DVFS Tier \(s.dvfsTier): CPU=\(s.cpuMhz) MHz  GPU=\(s.gpuMhz) MHz  DDR=\(s.ddrMbps) MT/s")
        lines.append(String(format: "电池: %d%%  %.3fV  %+dmA  %+.2fW  %.1f°C  charging=%@", s.battSoc, Double(s.battMv)/1000.0, s.battMa, s.battWatts, s.battTempC, s.battCharging ? "YES" : "NO"))
        lines.append("")
        lines.append("--- 16 项硬件自检 ---")
        for c in checks {
            lines.append("[\(c.level.badge)] \(c.title): \(c.summary) | \(c.detail)")
        }
        lines.append("")
        lines.append("--- 原始内核遥测 ---")
        lines.append("jinghu-perf-diag: \(s.perfDiagRaw)")
        lines.append("jinghu-xnu-v3: \(s.xnuV3Raw)")
        lines.append("kern.jinghu_bt_status: \(s.btStatusRaw)")
        lines.append("kern.jinghu_vdec_status: \(s.vdecRaw)")
        lines.append("kern.jinghu_stylus_status: \(s.stylusRaw)")
        lines.append("kern.jinghu_dp_status: \(s.dpRaw)")
        lines.append("kern.jinghu_npu_status: \(s.npuRaw)")
        let content = lines.joined(separator: "\n") + "\n"
        try? content.write(toFile: path, atomically: true, encoding: .utf8)

        let alert = NSAlert()
        alert.messageText = "诊断报告已导出"
        alert.informativeText = "已保存至：\(path)"
        alert.addButton(withTitle: "好的")
        alert.runModal()
    }

    @objc private func quitApp() {
        if sleepAssertionId != 0 { IOPMAssertionRelease(sleepAssertionId) }
        NSApp.terminate(nil)
    }

    private func refreshNow() {
        let dashVisible = (dashboard?.window?.isVisible == true)
        rescheduleTimer(interval: dashVisible ? 2.0 : 5.0)

        vkbdController.sync()
        menuAutoHideKbdItem.state = vkbdController.autoHideEnabled ? .on : .off
        menuToggleVkbdItem.state = vkbdController.isVirtualKeyboardEnabled() ? .on : .off
        refreshStorageProbeAsync(force: false)

        var snap = collector.collect()
        snap.storageInfo = cachedStorageInfo
        snap.pogoAttached = vkbdController.pogoAttached
        snap.extKeyboards = vkbdController.externalKeyboardNames
        snap.virtualKbdEnabled = vkbdController.isVirtualKeyboardEnabled()
        latestSnap = snap

        let pwr = String(format: "%+.0fW", snap.battWatts)
        let awakeTag = keepAwake ? " ☀" : ""
        statusItem.button?.title = String(format: "O1 %d%% %@ %.1f°C%@", snap.battSoc, pwr, snap.battTempC, awakeTag)

        menuSummaryItem.title = String(format: "电池 %d%% · %.2fV · %+dmA (%.1f°C)", snap.battSoc, Double(snap.battMv)/1000.0, snap.battMa, snap.battTempC)
        menuSocItem.title = "Tier \(snap.dvfsTier) · X925 \(snap.cpuMhz[3])MHz · GPU \(snap.gpuMhz)MHz · DDR \(snap.ddrMbps)"
        menuVdecItem.title = "4K硬解 \(snap.vdecOkFrames)帧 (\(snap.vdecHwOn ? "\(snap.vdecClkMhz)MHz" : "已自动休眠")) · TBU \(snap.tbuFlips)帧"

        if dashVisible, let d = dashboard {
            let checks = collector.buildSubsystemChecks(snap)
            d.update(snapshot: snap, checks: checks)
        }
    }
}

private let app = NSApplication.shared
private let delegate = JinghuStatusApp()
app.delegate = delegate
app.run()
