// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS App for Xiaomi Focus Pen (M80P / P81C) BLE Discovery, Pairing, Battery & Goodix 7997F Diagnostics.
import AppKit
import CoreBluetooth
import Darwin
import Foundation
import IOKit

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

private func cbDynamicKey(_ sym: String) -> String? {
    guard let ptr = dlsym(UnsafeMutableRawPointer(bitPattern: -2), sym) else { return nil }
    let ns = ptr.assumingMemoryBound(to: Unmanaged<NSString>?.self).pointee?.takeUnretainedValue()
    return ns as String?
}

private func buildFocusPenConnectOptions() -> [String: Any] {
    var opts: [String: Any] = [
        CBConnectPeripheralOptionNotifyOnConnectionKey: true,
        CBConnectPeripheralOptionNotifyOnDisconnectionKey: true,
        CBConnectPeripheralOptionNotifyOnNotificationKey: true
    ]
    if let k = cbDynamicKey("CBConnectPeripheralOptionDoNotDisconnectOnEncryptionFailure") { opts[k] = true }
    if let k = cbDynamicKey("CBConnectPeripheralOptionResetDisconnectionHistory") { opts[k] = true }
    if let k = cbDynamicKey("CBConnectPeripheralOptionConnectionCompleteAfterPoll") { opts[k] = false }
    if let k = cbDynamicKey("CBConnectPeripheralOptionEnableTransportBridgingKey") { opts[k] = false }
    return opts
}

private func cbPairingAgent(_ cm: CBCentralManager) -> NSObject? {
    let sel = NSSelectorFromString("sharedPairingAgent")
    guard cm.responds(to: sel) else { return nil }
    return cm.perform(sel)?.takeUnretainedValue() as? NSObject
}

private func cbSetPairingDelegate(_ agent: NSObject?, _ delegate: AnyObject) {
    guard let agent = agent else { return }
    let sel = NSSelectorFromString("setDelegate:")
    if agent.responds(to: sel) { _ = agent.perform(sel, with: delegate) }
}

private func cbIsPeerPaired(_ agent: NSObject?, _ p: CBPeripheral) -> Bool {
    guard let agent = agent else { return false }
    let sel = NSSelectorFromString("isPeerPaired:")
    guard agent.responds(to: sel), let imp = agent.method(for: sel) else { return false }
    typealias Fn = @convention(c) (AnyObject, Selector, AnyObject) -> ObjCBool
    return unsafeBitCast(imp, to: Fn.self)(agent, sel, p).boolValue
}

private func cbUnpairPeer(_ agent: NSObject?, _ p: CBPeripheral) {
    guard let agent = agent else { return }
    let sel = NSSelectorFromString("unpairPeer:")
    if agent.responds(to: sel) { _ = agent.perform(sel, with: p) }
}

private func cbPairPeerJustWorks(_ agent: NSObject?, _ p: CBPeripheral) -> String {
    guard let agent = agent else { return "no_agent" }
    let sOpt = NSSelectorFromString("pairPeer:options:")
    var opts: [String: Any] = [:]
    if let k = cbDynamicKey("CBPairingOptionsUseMITMAuthentication") { opts[k] = false }
    if let k = cbDynamicKey("CBPairingOptionsDistributeIRK") { opts[k] = true }
    if let k = cbDynamicKey("CBMsgArgPairingOptionsDisableCTKD") { opts[k] = true }
    if agent.responds(to: sOpt), !opts.isEmpty, let imp = agent.method(for: sOpt) {
        typealias Fn = @convention(c) (AnyObject, Selector, AnyObject, AnyObject) -> Void
        unsafeBitCast(imp, to: Fn.self)(agent, sOpt, p, opts as NSDictionary)
        return "pairPeer:options:(MITM=0,IRK=1,NoCTKD=1,keys=\(opts.count))"
    }
    let s = NSSelectorFromString("pairPeer:")
    if agent.responds(to: s) {
        _ = agent.perform(s, with: p)
        return "pairPeer:"
    }
    return "no_sel"
}

private func cbRespondPairing(_ agent: NSObject?, _ peer: AnyObject, _ type: Int, _ accept: Bool, _ passkey: NSNumber?) {
    guard let agent = agent else { return }
    let sel = NSSelectorFromString("respondToPairingRequest:type:accept:data:")
    guard agent.responds(to: sel), let imp = agent.method(for: sel) else { return }
    var data: NSDictionary? = nil
    if let pk = passkey, let kPass = cbDynamicKey("CBPairingAgentPairingDataPasskeyKey") {
        data = [kPass: pk] as NSDictionary
    }
    typealias Fn = @convention(c) (AnyObject, Selector, AnyObject, Int, ObjCBool, AnyObject?) -> Void
    unsafeBitCast(imp, to: Fn.self)(agent, sel, peer, type, ObjCBool(accept), data)
}

struct DiscoveredPen {
    let id: UUID
    let peripheral: CBPeripheral
    var name: String
    var rssi: Int
    var services: [String]
    var mfgHex: String
    var isPenCandidate: Bool
    var lastSeen: Date
}

final class FocusPenApp: NSObject, NSApplicationDelegate, CBCentralManagerDelegate, CBPeripheralDelegate,
                         NSTableViewDataSource, NSTableViewDelegate {
    var window: NSWindow!
    let table = NSTableView()
    let statusLabel = NSTextField(labelWithString: "正在初始化 CoreBluetooth…")
    let dockLabel = NSTextField(labelWithString: "SC9625 磁吸笔座状态读取中…")
    let diagLabel = NSTextField(labelWithString: "Goodix 7997F 诊断读取中…")
    let logView = NSTextView()
    let showAllToggle = NSButton(checkboxWithTitle: "显示全部附近 BLE 设备（勾选可排查未命名/私有广播笔）", target: nil, action: nil)

    var cm: CBCentralManager?
    var allDevices = [UUID: DiscoveredPen]()
    var visibleList = [DiscoveredPen]()
    var activePeripheral: CBPeripheral?
    var cachedPenPeripheral: CBPeripheral?
    var autoConnectAttempted = false
    var autoConnectToggle = NSButton(checkboxWithTitle: "发现 Xiaomi Focus Pen 时自动连接", target: nil, action: nil)
    var connectedBattery: Int? = nil
    var diagTimer: Timer?
    var uiRefreshTimer: Timer?
    var listDirty = false
    let logFile = URL(fileURLWithPath: "/tmp/jinghu-pen-ble.log")
    let defaultKnownPenUUID = "998020E3-1358-4572-EFFD-FC9E2F537C9A"

    func appendLog(_ line: String) {
        let ts = ISO8601DateFormatter().string(from: Date())
        let msg = "[\(ts)] \(line)\n"
        if let data = msg.data(using: .utf8) {
            if FileManager.default.fileExists(atPath: logFile.path),
               let fh = try? FileHandle(forWritingTo: logFile) {
                fh.seekToEndOfFile()
                fh.write(data)
                try? fh.close()
            } else {
                try? data.write(to: logFile)
            }
        }
        DispatchQueue.main.async {
            self.logView.string += msg
            self.logView.scrollToEndOfDocument(nil)
        }
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        try? "".write(to: logFile, atomically: true, encoding: .utf8)

        window = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 760, height: 600),
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false
        )
        window.title = "Xiaomi Focus Pen · 蓝牙配对与诊断"
        window.center()

        let stack = NSStackView()
        stack.orientation = .vertical
        stack.alignment = .leading
        stack.spacing = 12
        stack.translatesAutoresizingMaskIntoConstraints = false
        window.contentView!.addSubview(stack)
        NSLayoutConstraint.activate([
            stack.leadingAnchor.constraint(equalTo: window.contentView!.leadingAnchor, constant: 20),
            stack.trailingAnchor.constraint(equalTo: window.contentView!.trailingAnchor, constant: -20),
            stack.topAnchor.constraint(equalTo: window.contentView!.topAnchor, constant: 18),
            stack.bottomAnchor.constraint(equalTo: window.contentView!.bottomAnchor, constant: -18)
        ])

        let title = NSTextField(labelWithString: "小米焦点触控笔 (Focus Pen M80P / P81C) 配对助手")
        title.font = .boldSystemFont(ofSize: 18)
        stack.addArrangedSubview(title)

        let hint = NSTextField(labelWithString: "提示：若搜不到笔，请将触控笔磁吸到平板顶部笔座 2 秒再取下，或同时长按笔身两个侧键唤醒 BLE 广播。")
        hint.font = .systemFont(ofSize: 12)
        hint.textColor = .secondaryLabelColor
        hint.lineBreakMode = .byWordWrapping
        stack.addArrangedSubview(hint)

        let col = NSTableColumn(identifier: NSUserInterfaceItemIdentifier("dev"))
        col.title = "扫描到的 BLE 设备（小米触控笔候选自动置顶）"
        col.width = 700
        table.addTableColumn(col)
        table.dataSource = self
        table.delegate = self
        table.rowHeight = 32
        table.allowsEmptySelection = true
        table.target = self
        table.doubleAction = #selector(connectSelected)
        let scroll = NSScrollView()
        scroll.documentView = table
        scroll.hasVerticalScroller = true
        scroll.heightAnchor.constraint(equalToConstant: 190).isActive = true
        scroll.widthAnchor.constraint(equalToConstant: 720).isActive = true
        stack.addArrangedSubview(scroll)

        let bar = NSStackView()
        bar.orientation = .horizontal
        bar.spacing = 8
        for (name, sel) in [
            ("磁吸唤醒笔 (8s)", #selector(dockWakePulse)),
            ("磁吸充电", #selector(dockStartCharge)),
            ("停止充电", #selector(dockStopTx)),
            ("一键连接 Focus Pen", #selector(connectFocusPen)),
            ("安全配对(1812)", #selector(forceJustWorksPair)),
            ("重新扫描", #selector(rescan)),
            ("断开", #selector(disconnectActive))
        ] {
            let b = NSButton(title: name, target: self, action: sel)
            b.bezelStyle = .rounded
            bar.addArrangedSubview(b)
        }
        stack.addArrangedSubview(bar)

        let optBar = NSStackView()
        optBar.orientation = .horizontal
        optBar.spacing = 18
        autoConnectToggle.state = .on
        optBar.addArrangedSubview(autoConnectToggle)
        showAllToggle.state = .off
        showAllToggle.target = self
        showAllToggle.action = #selector(reloadList)
        optBar.addArrangedSubview(showAllToggle)
        stack.addArrangedSubview(optBar)

        statusLabel.font = .systemFont(ofSize: 13, weight: .medium)
        stack.addArrangedSubview(statusLabel)

        dockLabel.font = .monospacedSystemFont(ofSize: 11, weight: .regular)
        dockLabel.textColor = .secondaryLabelColor
        dockLabel.lineBreakMode = .byWordWrapping
        dockLabel.maximumNumberOfLines = 4
        dockLabel.widthAnchor.constraint(equalToConstant: 720).isActive = true
        stack.addArrangedSubview(dockLabel)

        diagLabel.font = .monospacedSystemFont(ofSize: 11, weight: .regular)
        diagLabel.textColor = .secondaryLabelColor
        diagLabel.lineBreakMode = .byWordWrapping
        diagLabel.maximumNumberOfLines = 2
        diagLabel.widthAnchor.constraint(equalToConstant: 720).isActive = true
        stack.addArrangedSubview(diagLabel)

        logView.isEditable = false
        logView.font = .monospacedSystemFont(ofSize: 11, weight: .regular)
        let logScroll = NSScrollView()
        logScroll.documentView = logView
        logScroll.hasVerticalScroller = true
        logScroll.heightAnchor.constraint(equalToConstant: 145).isActive = true
        logScroll.widthAnchor.constraint(equalToConstant: 720).isActive = true
        stack.addArrangedSubview(logScroll)

        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)

        let dnc = DistributedNotificationCenter.default()
        dnc.addObserver(self, selector: #selector(onSessionReadyForBluetooth),
                        name: Notification.Name("com.apple.screenIsUnlocked"), object: nil)
        NSWorkspace.shared.notificationCenter.addObserver(
            self, selector: #selector(onSessionReadyForBluetooth),
            name: NSWorkspace.sessionDidBecomeActiveNotification, object: nil)

        if isConsoleLocked() {
            statusLabel.stringValue = "锁屏中，解锁桌面后自动初始化蓝牙并连接 Focus Pen…"
            appendLog("Console locked at launch: deferring CBCentralManager init until unlock to avoid TCC state=3")
        } else {
            initCentralManager()
        }
        diagTimer = Timer.scheduledTimer(withTimeInterval: 3.0, repeats: true) { [weak self] _ in
            self?.refreshKernelDiag()
        }
        diagTimer?.tolerance = 0.75
        uiRefreshTimer = Timer.scheduledTimer(withTimeInterval: 1.5, repeats: true) { [weak self] _ in
            guard let self = self, self.listDirty else { return }
            self.listDirty = false
            self.reloadList()
        }
        uiRefreshTimer?.tolerance = 0.4
        refreshKernelDiag()
    }

    func initCentralManager() {
        let mgr = CBCentralManager(delegate: self, queue: nil)
        cm = mgr
        if let pa = cbPairingAgent(mgr) {
            cbSetPairingDelegate(pa, self)
            appendLog("CBPairingAgent attached: \(type(of: pa))")
        }
    }

    @objc func onSessionReadyForBluetooth() {
        if isConsoleLocked() { return }
        if cm == nil || cm?.state == .unauthorized {
            appendLog("Session unlocked/active: initializing CBCentralManager (prev state=\(cm?.state.rawValue ?? -1))")
            initCentralManager()
        }
    }

    func applicationDidBecomeActive(_ notification: Notification) {
        if !isConsoleLocked() && (cm == nil || cm?.state == .unauthorized) {
            onSessionReadyForBluetooth()
        }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

    func setDockTxMode(_ mode: Int32, desc: String) {
        var val = mode
        let rc = sysctlbyname("kern.jinghu_dock_tx", nil, nil, &val, MemoryLayout<Int32>.size)
        if rc == 0 {
            statusLabel.stringValue = "磁吸笔座：\(desc) 已下发"
            appendLog("DOCK_TX mode=\(mode) (\(desc)) -> OK")
        } else {
            let err = errno
            let reason = (err == EACCES) ? "请先把触控笔磁吸贴合到平板顶部笔座" : "errno=\(err)"
            statusLabel.stringValue = "磁吸笔座未启动：\(reason)"
            appendLog("DOCK_TX mode=\(mode) FAILED errno=\(err)")
        }
        refreshKernelDiag()
    }

    @objc func dockWakePulse()   { setDockTxMode(1, desc: "8秒唤醒脉冲") }
    @objc func dockStartCharge() { setDockTxMode(2, desc: "安全磁吸充电(自动温控/FOD/满电停)") }
    @objc func dockStopTx()      { setDockTxMode(0, desc: "停止无线发射") }

    func refreshKernelDiag() {
        /* Skip telemetry polling while window is miniaturized/occluded or console locked to keep idle CPU ~0% */
        if (window != nil && !window.isVisible) || isConsoleLocked() { return }
        DispatchQueue.global(qos: .utility).async {
            var dockBuf = [CChar](repeating: 0, count: 1024)
            var dockLen = dockBuf.count
            let dockStr: String
            if sysctlbyname("kern.jinghu_dock_status", &dockBuf, &dockLen, nil, 0) == 0 {
                dockStr = String(cString: dockBuf).trimmingCharacters(in: .whitespacesAndNewlines)
            } else {
                dockStr = "SC9625 磁吸笔座：未检测到"
            }

            /* Zero-fork sysctl read (<0.05ms) instead of spawning /usr/sbin/ioreg every 2s (which burned ~28% CPU!) */
            var styBuf = [CChar](repeating: 0, count: 1024)
            var styLen = styBuf.count
            let diag: String
            if sysctlbyname("kern.jinghu_stylus_status", &styBuf, &styLen, nil, 0) == 0 {
                diag = String(cString: styBuf).trimmingCharacters(in: .whitespacesAndNewlines)
            } else {
                diag = ""
            }
            DispatchQueue.main.async {
                self.dockLabel.stringValue = dockStr
                if !diag.isEmpty {
                    let bat = self.connectedBattery.map { " | 笔电量: \($0)%" } ?? ""
                    self.diagLabel.stringValue = diag + bat
                }
            }
        }
    }

    func isExactFocusPen(_ d: DiscoveredPen) -> Bool {
        let lower = d.name.lowercased()
        if lower.contains("focus pen") || lower.contains("xiaomi stylus") || lower.contains("smart pen") {
            return true
        }
        return d.services.contains(where: { $0.uppercased() == "FEF5" })
    }

    func isPenCandidate(name: String, svcs: [String], mfgHex: String) -> Bool {
        let lower = name.lowercased()
        if lower.contains("band") || lower.contains("watch") || lower.contains("buds") {
            return false
        }
        if svcs.contains(where: { $0.uppercased() == "FDAA" }) {
            return false // HyperConnect phone/tablet beacon, not Focus Pen
        }
        if ["focus", "pen", "stylus", "m80", "p81", "mi smart"].contains(where: { lower.contains($0) }) {
            return true
        }
        let targetSvcs = Set(["1812", "FE10", "FE11", "FE12", "FEF5", "FCC0", "FC66", "0000FE10-AA6C-462A-964A-7F2ED5B3E512"])
        if svcs.contains(where: { s in targetSvcs.contains(s.uppercased()) || s.uppercased().hasPrefix("0000FE1") }) {
            return true
        }
        return false
    }

    @objc func reloadList() {
        let selectedId: UUID? = (table.selectedRow >= 0 && table.selectedRow < visibleList.count)
            ? visibleList[table.selectedRow].id : nil
        let showAll = (showAllToggle.state == .on)
        let list = allDevices.values.filter { showAll || $0.isPenCandidate }
        visibleList = list.sorted { a, b in
            let fa = isExactFocusPen(a), fb = isExactFocusPen(b)
            if fa != fb { return fa }
            if a.isPenCandidate != b.isPenCandidate { return a.isPenCandidate }
            if a.name != b.name { return a.name < b.name }
            return a.id.uuidString < b.id.uuidString
        }
        table.reloadData()
        if let sid = selectedId, let idx = visibleList.firstIndex(where: { $0.id == sid }) {
            table.selectRowIndexes(IndexSet(integer: idx), byExtendingSelection: false)
        } else if !visibleList.isEmpty && table.selectedRow < 0 {
            table.selectRowIndexes(IndexSet(integer: 0), byExtendingSelection: false)
        }
    }

    func numberOfRows(in tableView: NSTableView) -> Int { visibleList.count }

    func tableView(_ tableView: NSTableView, viewFor tableColumn: NSTableColumn?, row: Int) -> NSView? {
        let d = visibleList[row]
        let exact = isExactFocusPen(d)
        let tag = exact ? "★ [Focus Pen] " : (d.isPenCandidate ? "◆ [小米候选] " : "   ")
        let nm = d.name.isEmpty ? "(未命名)" : d.name
        let svcs = d.services.isEmpty ? "-" : d.services.joined(separator: ",")
        let mfg = d.mfgHex.isEmpty ? "-" : String(d.mfgHex.prefix(20))
        let txt = "\(tag)\(nm)  |  RSSI \(d.rssi)  |  UUID \(d.id.uuidString.prefix(8))  |  Svcs:[\(svcs)]  |  Mfg:\(mfg)"

        let cell = NSTableCellView()
        let lbl = NSTextField(labelWithString: txt)
        lbl.font = exact ? .boldSystemFont(ofSize: 13) : (d.isPenCandidate ? .systemFont(ofSize: 12, weight: .medium) : .monospacedSystemFont(ofSize: 11, weight: .regular))
        lbl.lineBreakMode = .byTruncatingTail
        lbl.translatesAutoresizingMaskIntoConstraints = false
        cell.addSubview(lbl)
        cell.textField = lbl
        NSLayoutConstraint.activate([
            lbl.leadingAnchor.constraint(equalTo: cell.leadingAnchor, constant: 6),
            lbl.trailingAnchor.constraint(equalTo: cell.trailingAnchor, constant: -6),
            lbl.centerYAnchor.constraint(equalTo: cell.centerYAnchor)
        ])
        return cell
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        appendLog("CBCentralManager state=\(central.state.rawValue)")
        switch central.state {
        case .poweredOn:
            statusLabel.stringValue = "蓝牙已就绪，正在直连已记住的 Xiaomi Focus Pen 并持续扫描…"
            startScan()
            tryConnectKnownPen(auto: true)
        case .unauthorized:
            statusLabel.stringValue = "蓝牙权限未授予：请在「系统设置 -> 隐私与安全性 -> 蓝牙」中允许 Xiaomi Focus Pen"
        case .poweredOff:
            statusLabel.stringValue = "蓝牙未开启，请在系统设置中打开蓝牙"
        default:
            statusLabel.stringValue = "蓝牙状态: \(central.state.rawValue)"
        }
    }

    func savedPenUUID() -> UUID? {
        let s = UserDefaults.standard.string(forKey: "KnownFocusPenUUID") ?? defaultKnownPenUUID
        return UUID(uuidString: s)
    }

    func tryConnectKnownPen(auto: Bool) {
        guard let cm = cm, cm.state == .poweredOn, let u = savedPenUUID() else { return }
        let list = cm.retrievePeripherals(withIdentifiers: [u])
        appendLog("retrievePeripherals(\(u.uuidString)) count=\(list.count)")
        guard let p = list.first else { return }
        cachedPenPeripheral = p
        let nm = p.name ?? "Xiaomi Focus Pen (已记住 70:61:EE:C0:17:FF)"
        if allDevices[p.identifier] == nil {
            allDevices[p.identifier] = DiscoveredPen(
                id: p.identifier, peripheral: p, name: nm, rssi: -50,
                services: ["FEF5", "CACHED"], mfgHex: "", isPenCandidate: true, lastSeen: Date()
            )
            reloadList()
        }
        if !auto || (autoConnectToggle.state == .on && activePeripheral == nil) {
            activePeripheral = p
            p.delegate = self
            statusLabel.stringValue = "已挂起直连监听 \(nm) — 只要唤醒笔（磁吸充电唤醒）将瞬间秒连…"
            appendLog("PENDING_CONNECT known Focus Pen \(p.identifier.uuidString) name='\(p.name ?? "")' state=\(p.state.rawValue)")
            cm.connect(p, options: buildFocusPenConnectOptions())
        }
    }

    func startScan() {
        guard let cm = cm, cm.state == .poweredOn else { return }
        cm.stopScan()
        checkConnected()
        if activePeripheral?.state == .connected { return }
        cm.scanForPeripherals(withServices: nil, options: [CBCentralManagerScanOptionAllowDuplicatesKey: false])
        appendLog("Started BLE scan (no duplicates, 20s window)")
        DispatchQueue.main.asyncAfter(deadline: .now() + 20.0) { [weak self] in
            guard let self = self, let cm = self.cm, cm.isScanning else { return }
            cm.stopScan()
            self.appendLog("Auto-stopped BLE scan after 20s idle to save power (pending direct connect remains active)")
        }
    }

    @objc func rescan() {
        autoConnectAttempted = false
        allDevices.removeAll()
        reloadList()
        startScan()
        tryConnectKnownPen(auto: true)
    }

    @objc func checkConnected() {
        guard let cm = cm, cm.state == .poweredOn else { return }
        let uuids = ["1812", "180F", "FE10", "FE11", "FEF5", "FCC0", "FC66"].map { CBUUID(string: $0) }
        let connected = cm.retrieveConnectedPeripherals(withServices: uuids)
        appendLog("retrieveConnectedPeripherals(HID/Xiaomi) count=\(connected.count)")
        for p in connected {
            appendLog("  CONNECTED: \(p.name ?? "(nil)") uuid=\(p.identifier.uuidString)")
            allDevices[p.identifier] = DiscoveredPen(
                id: p.identifier, peripheral: p, name: p.name ?? "Xiaomi Focus Pen (Connected)",
                rssi: -30, services: ["FEF5", "CONNECTED"], mfgHex: "", isPenCandidate: true, lastSeen: Date()
            )
        }
        reloadList()
    }

    func centralManager(_ central: CBCentralManager, didDiscover p: CBPeripheral,
                        advertisementData adv: [String: Any], rssi RSSI: NSNumber) {
        let name = p.name ?? (adv[CBAdvertisementDataLocalNameKey] as? String) ?? ""
        let svcs = (adv[CBAdvertisementDataServiceUUIDsKey] as? [CBUUID])?.map { $0.uuidString } ?? []
        let mfg = (adv[CBAdvertisementDataManufacturerDataKey] as? Data)?.map { String(format: "%02x", $0) }.joined() ?? ""
        let prev = allDevices[p.identifier]
        let bestName = name.isEmpty ? (prev?.name ?? "") : name
        let bestSvcs = svcs.isEmpty ? (prev?.services ?? []) : svcs
        let bestMfg = mfg.isEmpty ? (prev?.mfgHex ?? "") : mfg
        let cand = isPenCandidate(name: bestName, svcs: bestSvcs, mfgHex: bestMfg)
        let rec = DiscoveredPen(
            id: p.identifier, peripheral: p, name: bestName, rssi: RSSI.intValue,
            services: bestSvcs, mfgHex: bestMfg, isPenCandidate: cand, lastSeen: Date()
        )
        allDevices[p.identifier] = rec
        let isNew = (prev == nil)
        if isNew || (cand && (prev?.name ?? "") != bestName) {
            appendLog("DISCOVER \(cand ? "[PEN?] " : "")rssi=\(RSSI) id=\(p.identifier.uuidString.prefix(8)) name='\(bestName)' svcs=[\(bestSvcs.joined(separator:","))] mfg=\(bestMfg)")
            reloadList()
        } else {
            listDirty = true
        }
        if isExactFocusPen(rec) {
            UserDefaults.standard.set(rec.id.uuidString, forKey: "KnownFocusPenUUID")
            if autoConnectToggle.state == .on && (activePeripheral == nil || activePeripheral?.state != .connected) && !autoConnectAttempted {
                autoConnectAttempted = true
                appendLog("AUTO-CONNECT Focus Pen id=\(rec.id.uuidString) name='\(rec.name)'")
                connectTarget(rec)
            }
        }
    }

    func connectTarget(_ target: DiscoveredPen) {
        guard let cm = cm else { return }
        cm.stopScan()
        if let prev = activePeripheral, prev.identifier != target.peripheral.identifier {
            cm.cancelPeripheralConnection(prev)
        }
        activePeripheral = target.peripheral
        target.peripheral.delegate = self
        let disp = target.name.isEmpty ? target.id.uuidString : target.name
        statusLabel.stringValue = "正在连接 \(disp)…"
        appendLog("Connecting (scan stopped) to \(target.id.uuidString) name='\(target.name)' state=\(target.peripheral.state.rawValue)")
        cm.connect(target.peripheral, options: buildFocusPenConnectOptions())
    }

    @objc func connectFocusPen() {
        if let pen = allDevices.values.first(where: { isExactFocusPen($0) }) {
            connectTarget(pen)
            return
        }
        tryConnectKnownPen(auto: false)
    }

    @objc func connectSelected() {
        let row = table.selectedRow
        guard row >= 0 && row < visibleList.count else {
            connectFocusPen()
            return
        }
        connectTarget(visibleList[row])
    }

    @objc func disconnectActive() {
        if let p = activePeripheral {
            cm?.cancelPeripheralConnection(p)
            activePeripheral = nil
            autoConnectAttempted = false
            statusLabel.stringValue = "已断开连接，继续扫描 Focus Pen…"
            appendLog("Disconnected")
            startScan()
        }
    }

    @objc func forceJustWorksPair() {
        guard let cm = cm, let p = activePeripheral ?? cachedPenPeripheral else {
            appendLog("PAIR: no active/cached Focus Pen")
            return
        }
        let pa = cbPairingAgent(cm)
        let wasPaired = cbIsPeerPaired(pa, p)
        appendLog("PAIR_FORCE: uuid=\(p.identifier.uuidString) wasPaired=\(wasPaired) state=\(p.state.rawValue)")
        if wasPaired {
            cbUnpairPeer(pa, p)
            appendLog("PAIR_FORCE: unpaired stale bond record")
        }
        let how = cbPairPeerJustWorks(pa, p)
        appendLog("PAIR_FORCE: invoked \(how)")
        statusLabel.stringValue = "正在发起 Just-Works 安全配对解锁 0x1812 HID…"
    }

    @objc(pairingAgent:didRequestPairingForPeer:type:passkey:)
    func pairingAgentDidRequestPairing(_ agent: AnyObject, peer: AnyObject, type: Int, passkey: NSNumber?) {
        appendLog("PAIR_REQ(didRequest): type=\(type) passkey=\(passkey?.stringValue ?? "nil") -> accept=YES")
        cbRespondPairing(agent as? NSObject, peer, type, true, passkey)
    }

    @objc(pairingAgent:peerDidRequestPairing:type:passkey:)
    func pairingAgentPeerDidRequestPairing(_ agent: AnyObject, peer: AnyObject, type: Int, passkey: NSNumber?) {
        appendLog("PAIR_REQ(peerDidRequest): type=\(type) passkey=\(passkey?.stringValue ?? "nil") -> accept=YES")
        cbRespondPairing(agent as? NSObject, peer, type, true, passkey)
    }

    @objc(pairingAgent:peerDidCompletePairing:)
    func pairingAgentPeerDidCompletePairing(_ agent: AnyObject, peer: AnyObject) {
        appendLog("PAIR_COMPLETE: SUCCESS! Discovering services to unlock 0x1812 HOGP...")
        statusLabel.stringValue = "安全配对完成 (enc=1)！已解锁 Focus Pen 压感与侧键"
        if let p = activePeripheral {
            p.discoverServices(nil)
        }
    }

    @objc(pairingAgent:peerDidFailToCompletePairing:error:)
    func pairingAgentPeerDidFail(_ agent: AnyObject, peer: AnyObject, error: NSError?) {
        appendLog("PAIR_FAIL: code=\(error?.code ?? -1) err=\(error?.localizedDescription ?? "unknown")")
    }

    @objc(pairingAgent:peerDidUnpair:)
    func pairingAgentPeerDidUnpair(_ agent: AnyObject, peer: AnyObject) {
        appendLog("PAIR_UNPAIRED")
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        central.stopScan() /* Stop continuous BLE scanning once connected (0% idle CPU) */
        statusLabel.stringValue = "已连接：\(peripheral.name ?? peripheral.identifier.uuidString) — 正在检查加密配对与 GATT 服务…"
        let pa = cbPairingAgent(central)
        let paired = cbIsPeerPaired(pa, peripheral)
        appendLog("CONNECTED \(peripheral.identifier.uuidString) name='\(peripheral.name ?? "")' isPeerPaired=\(paired) (scan stopped)")
        peripheral.delegate = self
        if !paired {
            let how = cbPairPeerJustWorks(pa, peripheral)
            appendLog("AUTO_PAIR (not paired yet): \(how)")
        }
        peripheral.discoverServices(nil)
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        statusLabel.stringValue = "连接失败：\(error?.localizedDescription ?? "unknown")（已恢复扫描）"
        appendLog("FAIL_CONNECT: \(error?.localizedDescription ?? "unknown")")
        activePeripheral = nil
        autoConnectAttempted = false
        startScan()
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        statusLabel.stringValue = "连接已断开：\(error?.localizedDescription ?? "normal")（已恢复扫描）"
        appendLog("DISCONNECTED: \(error?.localizedDescription ?? "normal")")
        activePeripheral = nil
        autoConnectAttempted = false
        startScan()
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        guard let services = peripheral.services else {
            appendLog("didDiscoverServices err=\(error?.localizedDescription ?? "none")")
            return
        }
        appendLog("SERVICES (\(services.count)): " + services.map { $0.uuid.uuidString }.joined(separator: ", "))
        for s in services {
            peripheral.discoverCharacteristics(nil, for: s)
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        guard let chars = service.characteristics else {
            appendLog("didDiscoverChars svc=\(service.uuid.uuidString) err=\(error?.localizedDescription ?? "none")")
            return
        }
        for c in chars {
            let u = c.uuid.uuidString.uppercased()
            appendLog("  SVC \(service.uuid.uuidString) CHAR \(u) props=0x\(String(c.properties.rawValue, radix: 16))")
            if c.properties.contains(.read) && ["2A19", "2A24", "2A25", "2A26", "2A27", "2A28", "2A29", "2A50", "2A4A", "2A4B"].contains(u) {
                peripheral.readValue(for: c)
            }
            if c.properties.contains(.notify) || c.properties.contains(.indicate) {
                peripheral.setNotifyValue(true, for: c)
            }
        }
        statusLabel.stringValue = "已连接并订阅 GATT 通知！请用触控笔在屏幕上滑动测试…"
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateNotificationStateFor characteristic: CBCharacteristic, error: Error?) {
        let u = characteristic.uuid.uuidString.uppercased()
        appendLog("  NOTIFY \(u) enabled=\(characteristic.isNotifying) err=\(error?.localizedDescription ?? "ok")")
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        let u = characteristic.uuid.uuidString.uppercased()
        let data = characteristic.value ?? Data()
        let hex = data.map { String(format: "%02x", $0) }.joined(separator: " ")
        if u == "2A19", let pct = data.first {
            connectedBattery = Int(pct)
            statusLabel.stringValue = "已连接 \(peripheral.name ?? "Focus Pen") · 电量 \(pct)% · 正在监听笔事件"
        }
        let ascii = String(data: data, encoding: .utf8)?.trimmingCharacters(in: .controlCharacters) ?? ""
        appendLog("  VAL \(u) (\(data.count)B): \(hex)\(ascii.isEmpty ? "" : " '\(ascii)'")")
    }
}

let app = NSApplication.shared
let delegate = FocusPenApp()
app.delegate = delegate
app.setActivationPolicy(.regular)
app.run()
