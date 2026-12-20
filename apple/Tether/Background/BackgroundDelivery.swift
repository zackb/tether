//
//  BackgroundDelivery.swift
//  Tether
//
//  Opt-in. Holds a Bluetooth LE connection to each paired computer and
//  subscribes to tetherd's doorbell (docs/PROTOCOL.md, "Bluetooth doorbell").
//  iOS relaunches the suspended app when it rings:
//  - files: connect over TLS, save what the outbox holds, post "received";
//  - clipboard: post "tap to copy". iOS refuses pasteboard writes from the
//    background, so the copy happens when the tap opens the app.
//  No data rides on Bluetooth.
//

#if os(iOS)
import CoreBluetooth
import os
import TetherFramework
import UIKit
import UserNotifications

final class BackgroundDelivery: NSObject {
    static let shared = BackgroundDelivery()

    static let enabledKey = "TetherBackgroundDelivery"
    static let nudgeDismissedKey = "TetherBackgroundDeliveryNudgeDismissed"
    private static let restoreIdentifier = "net.jeedup.tether.doorbell"
    private static let peripheralsKey = "TetherDoorbellPeripherals"
    private static let clipboardNotificationID = "tether.clipboard"

    // Notification userInfo keys.
    static let kindKey = "kind"
    static let fingerprintKey = "fp"
    static let clipboardKind = "clipboard"
    static let filesKind = "files"

    static var isEnabled: Bool {
        UserDefaults.standard.bool(forKey: enabledKey)
    }

    // Set by the view model: whether the foreground session to this host is up, so a ring is redundant.
    var isConnectedInForeground: (String) -> Bool = { _ in false }
    // Set by the view model: a "tap to copy" was tapped. Unset until the UI is up; then it is held.
    var onClipboardTap: ((String) -> Void)? {
        didSet { flushClipboardTap() }
    }
    // Set by the view model: a "received" notification was tapped.
    var onFilesTap: (() -> Void)? {
        didSet { if pendingFilesTap, let onFilesTap { pendingFilesTap = false; onFilesTap() } }
    }

    private var central: CBCentralManager?
    private var held: [UUID: CBPeripheral] = [:]
    // What each held peripheral's LAN info characteristic said: its fingerprint, name and addresses.
    private var hosts: [UUID: LanInfo] = [:]
    // Fingerprints with a file pull running, and those rung again meanwhile.
    private var pulling: Set<String> = []
    private var rungDuringPull: Set<String> = []
    private var pendingClipboardTap: String?
    private var pendingFilesTap = false
    private let certificates = CertificateManager()
    private var certificatesLoaded = false

    private let logger = Logger(subsystem: "net.jeedup.Tether", category: "doorbell")

    // MARK: - Lifecycle

    // From didFinishLaunching, so a relaunch for a Bluetooth event finds the restored manager.
    func start() {
        UNUserNotificationCenter.current().delegate = self
        // A relaunch before the first unlock could not check the computers; do it once unlocked.
        NotificationCenter.default.addObserver(
            forName: UIApplication.protectedDataDidBecomeAvailableNotification, object: nil, queue: .main
        ) { [weak self] _ in
            guard let self, self.central?.state == .poweredOn else { return }
            self.held.values.filter { self.hosts[$0.identifier] == nil }.forEach(self.discover)
        }
        // Picks up a computer paired, or an LE link that came up, since launch.
        NotificationCenter.default.addObserver(
            forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main
        ) { [weak self] _ in
            self?.connectAll()
        }
        if Self.isEnabled {
            startCentral()
        }
    }

    // The settings toggle. Turning it on asks for notifications, and Bluetooth if not yet granted.
    func setEnabled(_ enabled: Bool) {
        UserDefaults.standard.set(enabled, forKey: Self.enabledKey)
        if enabled {
            UNUserNotificationCenter.current().requestAuthorization(options: [.alert, .sound]) { _, _ in }
            startCentral()
        } else {
            stopCentral()
        }
    }

    // Before the first unlock after a reboot the keychain is shut, and CertificateManager would take
    // that for a first launch and mint a new identity. A file with the same protection class tells.
    private func loadCertificates() -> Bool {
        if certificatesLoaded { return true }
        let marker = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("doorbell-unlocked")
        if (try? Data(contentsOf: marker)) == nil {
            try? FileManager.default.createDirectory(
                at: marker.deletingLastPathComponent(), withIntermediateDirectories: true)
            let protection: Data.WritingOptions = .completeFileProtectionUntilFirstUserAuthentication
            guard (try? Data([1]).write(to: marker, options: protection)) != nil else {
                logger.log("doorbell: not unlocked since boot; waiting")
                return false
            }
        }
        certificates.initialize()
        // A locked keychain can still refuse the identity; try again on the next ring or unlock.
        guard !certificates.myFingerprint.isEmpty else {
            logger.log("doorbell: identity unavailable (\(self.certificates.lastIdentityError ?? "unknown", privacy: .public)); waiting")
            return false
        }
        certificatesLoaded = true
        return true
    }

    private func startCentral() {
        guard central == nil else { return }
        central = CBCentralManager(
            delegate: self,
            queue: .main,
            options: [
                CBCentralManagerOptionRestoreIdentifierKey: Self.restoreIdentifier,
                CBCentralManagerOptionShowPowerAlertKey: false,
            ]
        )
    }

    private func stopCentral() {
        guard let central else { return }
        for peripheral in held.values {
            if let ring = ringCharacteristic(of: peripheral), ring.isNotifying {
                peripheral.setNotifyValue(false, for: ring)
            }
            central.cancelPeripheralConnection(peripheral)
        }
        held.removeAll()
        hosts.removeAll()
        UserDefaults.standard.removeObject(forKey: Self.peripheralsKey)
        self.central = nil
    }

    // MARK: - Connection

    private func adopt(_ peripheral: CBPeripheral) {
        held[peripheral.identifier] = peripheral
        peripheral.delegate = self
        UserDefaults.standard.set(held.keys.map(\.uuidString), forKey: Self.peripheralsKey)
    }

    private func connectAll() {
        guard let central, central.state == .poweredOn else { return }
        var found = central.retrieveConnectedPeripherals(withServices: [BluetoothDiscovery.serviceUUID])
        let stored = (UserDefaults.standard.stringArray(forKey: Self.peripheralsKey) ?? []).compactMap(UUID.init)
        let known = Set(found.map(\.identifier))
        found += central.retrievePeripherals(withIdentifiers: stored.filter { !known.contains($0) })
        for peripheral in found {
            adopt(peripheral)
            connect(peripheral)
        }
    }

    private func connect(_ peripheral: CBPeripheral) {
        if peripheral.state == .connected {
            discover(peripheral)
        } else {
            // Never cancelled while enabled: iOS keeps it pending and re-dials when LE comes back.
            central?.connect(peripheral)
        }
    }

    private func discover(_ peripheral: CBPeripheral) {
        if let service = peripheral.services?.first(where: { $0.uuid == BluetoothDiscovery.serviceUUID }) {
            discoverCharacteristics(peripheral, service: service)
        } else {
            peripheral.discoverServices([BluetoothDiscovery.serviceUUID])
        }
    }

    private func discoverCharacteristics(_ peripheral: CBPeripheral, service: CBService) {
        let wanted = [BluetoothDiscovery.characteristicUUID, BluetoothDiscovery.ringUUID]
        let have = service.characteristics ?? []
        guard wanted.allSatisfy({ uuid in have.contains { $0.uuid == uuid } }) else {
            peripheral.discoverCharacteristics(wanted, for: service)
            return
        }
        // Subscribe once the LAN info says this is a paired computer.
        if let info = have.first(where: { $0.uuid == BluetoothDiscovery.characteristicUUID }) {
            peripheral.readValue(for: info)
        }
    }

    private func ringCharacteristic(of peripheral: CBPeripheral) -> CBCharacteristic? {
        peripheral.services?
            .first { $0.uuid == BluetoothDiscovery.serviceUUID }?
            .characteristics?
            .first { $0.uuid == BluetoothDiscovery.ringUUID }
    }

    private func learned(_ info: LanInfo, from peripheral: CBPeripheral) {
        guard loadCertificates() else { return }
        // Pairing may have happened since the hosts were loaded.
        if !certificates.isHostKnown(info.fp) {
            certificates.initialize()
        }
        // An unpaired computer's doorbell is not ours to answer.
        guard certificates.isHostKnown(info.fp) else {
            logger.log("doorbell: \(info.name, privacy: .public) is not paired; not subscribing")
            return
        }
        hosts[peripheral.identifier] = info
        if let ring = ringCharacteristic(of: peripheral), !ring.isNotifying {
            peripheral.setNotifyValue(true, for: ring)
        }
    }

    // MARK: - Ring

    private func rang(_ value: Data?, from peripheral: CBPeripheral) {
        guard let value, let ring = Ring.decode(value), let host = hosts[peripheral.identifier],
              loadCertificates() else { return }
        guard ring.isFor(fingerprint: certificates.myFingerprint) else { return }
        // The foreground session already gets the clipboard and files directly.
        if UIApplication.shared.applicationState == .active, isConnectedInForeground(host.fp) { return }

        logger.log("doorbell: ring \(ring.seq) from \(host.name, privacy: .public)")
        switch ring.kind {
        case .clipboard:
            postClipboard(from: host)
        case .files:
            pullFiles(from: host)
        }
    }

    private func pullFiles(from host: LanInfo) {
        guard !pulling.contains(host.fp) else {
            rungDuringPull.insert(host.fp)
            return
        }
        pulling.insert(host.fp)
        rungDuringPull.remove(host.fp)

        var task: UIBackgroundTaskIdentifier = .invalid
        task = UIApplication.shared.beginBackgroundTask(withName: "tether-receive") {
            UIApplication.shared.endBackgroundTask(task)
            task = .invalid
        }
        Task { @MainActor in
            let result = await ShareSender.receiveQueuedFiles(
                from: host.fp,
                fallback: BluetoothDiscovery.endpoint(for: host)
            )
            switch result {
            case .success(let files):
                logger.log("doorbell: received \(files.count) file(s)")
                for file in files {
                    ReceivedFiles.recordBackground(.init(filename: file.filename, size: file.size))
                }
                postReceived(files, from: host)
            case .failure(let error):
                logger.error("doorbell: receive failed: \(error.localizedDescription, privacy: .public)")
            }
            pulling.remove(host.fp)
            if rungDuringPull.contains(host.fp) {
                pullFiles(from: host)
            }
            if task != .invalid {
                UIApplication.shared.endBackgroundTask(task)
                task = .invalid
            }
        }
    }

    // MARK: - Notifications

    // One at a time: a newer copy replaces the older notification.
    private func postClipboard(from host: LanInfo) {
        let content = UNMutableNotificationContent()
        content.title = "Clipboard from \(host.name)"
        content.body = "Tap to copy"
        content.threadIdentifier = Self.clipboardNotificationID
        content.userInfo = [Self.kindKey: Self.clipboardKind, Self.fingerprintKey: host.fp]
        post(content, id: Self.clipboardNotificationID)
    }

    private func postReceived(_ files: [ReceivedFile], from host: LanInfo) {
        guard let first = files.first else { return }
        let content = UNMutableNotificationContent()
        content.title = files.count == 1 ? "\(first.filename) received" : "\(files.count) files received"
        content.body = "From \(host.name). Tap to open Files."
        content.sound = .default
        content.userInfo = [Self.kindKey: Self.filesKind, Self.fingerprintKey: host.fp]
        post(content, id: "tether.files.\(UUID().uuidString)")
    }

    private func post(_ content: UNNotificationContent, id: String) {
        let request = UNNotificationRequest(identifier: id, content: content, trigger: nil)
        UNUserNotificationCenter.current().add(request) { [logger] error in
            if let error {
                logger.error("doorbell: notification failed: \(error.localizedDescription, privacy: .public)")
            }
        }
    }

    private func flushClipboardTap() {
        guard let fingerprint = pendingClipboardTap, let onClipboardTap else { return }
        pendingClipboardTap = nil
        onClipboardTap(fingerprint)
    }
}

// MARK: - CBCentralManagerDelegate

extension BackgroundDelivery: CBCentralManagerDelegate {
    func centralManager(_ central: CBCentralManager, willRestoreState dict: [String: Any]) {
        let peripherals = dict[CBCentralManagerRestoredStatePeripheralsKey] as? [CBPeripheral] ?? []
        logger.log("doorbell: restored \(peripherals.count) peripheral(s)")
        peripherals.forEach(adopt)
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        guard central.state == .poweredOn else { return }
        if held.isEmpty {
            connectAll()
        } else {
            held.values.forEach(connect)
        }
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        discover(peripheral)
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        if held[peripheral.identifier] != nil {
            central.connect(peripheral)
        }
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        // LE dropped; stay pending so the ring works again once it is back.
        if held[peripheral.identifier] != nil {
            central.connect(peripheral)
        }
    }
}

// MARK: - CBPeripheralDelegate

extension BackgroundDelivery: CBPeripheralDelegate {
    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        guard let service = peripheral.services?.first(where: { $0.uuid == BluetoothDiscovery.serviceUUID }) else {
            return
        }
        discoverCharacteristics(peripheral, service: service)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        if !(service.characteristics?.contains { $0.uuid == BluetoothDiscovery.ringUUID } ?? false) {
            // An older tetherd, or iOS still has the service's old GATT table cached.
            logger.log("doorbell: no ring characteristic on \(peripheral.identifier, privacy: .public)")
        }
        if let info = service.characteristics?.first(where: { $0.uuid == BluetoothDiscovery.characteristicUUID }) {
            peripheral.readValue(for: info)
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        guard error == nil else { return }
        switch characteristic.uuid {
        case BluetoothDiscovery.ringUUID:
            rang(characteristic.value, from: peripheral)
        case BluetoothDiscovery.characteristicUUID:
            if let value = characteristic.value, let info = LanInfo.decode(value) {
                learned(info, from: peripheral)
            }
        default:
            break
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didModifyServices invalidatedServices: [CBService]) {
        // tetherd re-registered its service; find the characteristics again.
        peripheral.discoverServices([BluetoothDiscovery.serviceUUID])
    }
}

// MARK: - UNUserNotificationCenterDelegate

extension BackgroundDelivery: UNUserNotificationCenterDelegate {
    func userNotificationCenter(
        _ center: UNUserNotificationCenter,
        willPresent notification: UNNotification
    ) async -> UNNotificationPresentationOptions {
        [.banner, .list]
    }

    func userNotificationCenter(
        _ center: UNUserNotificationCenter,
        didReceive response: UNNotificationResponse
    ) async {
        let info = response.notification.request.content.userInfo
        guard response.actionIdentifier == UNNotificationDefaultActionIdentifier else { return }
        switch info[Self.kindKey] as? String {
        case Self.clipboardKind:
            pendingClipboardTap = info[Self.fingerprintKey] as? String
            flushClipboardTap()
        case Self.filesKind:
            if let onFilesTap {
                onFilesTap()
            } else {
                pendingFilesTap = true
            }
        default:
            break
        }
    }
}

// MARK: - App delegate

final class TetherAppDelegate: NSObject, UIApplicationDelegate {
    func application(
        _ application: UIApplication,
        didFinishLaunchingWithOptions launchOptions: [UIApplication.LaunchOptionsKey: Any]? = nil
    ) -> Bool {
        BackgroundDelivery.shared.start()
        return true
    }
}
#endif
