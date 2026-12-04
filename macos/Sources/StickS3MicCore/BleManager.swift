import CoreBluetooth
import Foundation
import OSLog

public enum BleConnectionState: Equatable, Sendable {
    case bluetoothUnavailable(String)
    case searching
    case connecting(String)
    case connected(String)
}

public struct BridgeSnapshot: Equatable, Sendable {
    public var connection: BleConnectionState = .searching
    public var deviceStatus: DeviceStatus?
    public var isStreamingAudio: Bool = false

    public init() {}

    public var isRecording: Bool {
        isStreamingAudio || (deviceStatus?.recording ?? false)
    }
}

/// CoreBluetooth central manager designed to coexist cleanly with macOS's native BLE HID driver.
/// Because macOS takes ownership of the BLE link once StickS3 is paired as a Bluetooth keyboard
/// (causing StickS3 to stop advertising), this manager attaches via `retrieveConnectedPeripherals`
/// in addition to fallback scanning.
public final class BleManager: NSObject {
    private static let log = Logger(subsystem: "app.sticks3mic.mac", category: "ble")
    private static let pollIntervalSeconds: TimeInterval = 0.5

    private let queue = DispatchQueue(label: "app.sticks3mic.ble", qos: .userInteractive)
    private let audioRouter: VirtualAudioRouting
    private var central: CBCentralManager!
    private var config: AppConfig

    private var peripheral: CBPeripheral?
    private var audioTxChar: CBCharacteristic?
    private var controlRxChar: CBCharacteristic?
    private var statusTxChar: CBCharacteristic?
    private var pollTimer: DispatchSourceTimer?
    private var authRetryWorkItem: DispatchWorkItem?

    private var activeSessionID: UInt16?
    private var snapshot = BridgeSnapshot()

    public var onSnapshotChanged: ((BridgeSnapshot) -> Void)?

    public init(config: AppConfig, audioRouter: VirtualAudioRouting) {
        self.config = config.normalized()
        self.audioRouter = audioRouter
        super.init()
        self.central = CBCentralManager(delegate: self, queue: queue)
    }

    deinit {
        pollTimer?.cancel()
        authRetryWorkItem?.cancel()
    }

    public func updateConfig(_ newConfig: AppConfig, pushToDevice: Bool = true) {
        let normalized = newConfig.normalized()
        queue.async { [weak self] in
            guard let self else { return }
            self.config = normalized
            self.audioRouter.configure(deviceName: normalized.virtualAudioDevice, gain: normalized.audioGain)
            if pushToDevice {
                self.sendConfigLocked()
            }
        }
    }

    public func setScreenOff(_ off: Bool) {
        queue.async { [weak self] in
            guard let self else { return }
            self.config.screenOff = off
            self.writeControlLocked(ControlCommand.setScreenOff(off))
        }
    }

    public func requestStatus() {
        queue.async { [weak self] in
            self?.writeControlLocked(ControlCommand.getStatus())
        }
    }

    public func reconnectNow() {
        queue.async { [weak self] in
            guard let self else { return }
            guard self.central.state == .poweredOn else { return }
            if let existing = self.peripheral, existing.state == .connected {
                self.sendConfigLocked()
                self.writeControlLocked(ControlCommand.getStatus())
                return
            }
            self.attemptAttachLocked()
        }
    }

    public func shutdown() {
        queue.async { [weak self] in
            guard let self else { return }
            self.stopPollTimerLocked()
            self.authRetryWorkItem?.cancel()
            self.authRetryWorkItem = nil
            if let p = self.peripheral {
                self.central.cancelPeripheralConnection(p)
            }
            self.audioRouter.stop()
        }
    }

    // MARK: - Internal discovery & attachment

    private func startPollTimerLocked() {
        guard pollTimer == nil else { return }
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(
            deadline: .now() + Self.pollIntervalSeconds,
            repeating: Self.pollIntervalSeconds,
            leeway: .milliseconds(100)
        )
        timer.setEventHandler { [weak self] in
            guard let self, self.central.state == .poweredOn else { return }
            if self.peripheral == nil {
                self.attemptAttachLocked()
            }
        }
        timer.resume()
        pollTimer = timer
    }

    private func stopPollTimerLocked() {
        pollTimer?.cancel()
        pollTimer = nil
    }

    /// Only attach to peripherals already paired & connected by macOS Bluetooth HID (`BTLEServer`).
    /// Scanning and grabbing an unpaired StickS3 directly would steal its single BLE connection slot
    /// from System Settings -> Bluetooth and prevent macOS from mounting the BLE HID keyboard.
    private func attemptAttachLocked() {
        guard central.state == .poweredOn else { return }
        guard peripheral == nil else { return }

        let connected = central.retrieveConnectedPeripherals(withServices: [BleProtocol.serviceUUID])
        if let matched = connected.first(where: { config.matchesPeripheralName($0.name) }) ?? connected.first {
            Self.log.notice("Found OS-connected StickS3 HID peripheral '\(matched.name ?? "StickS3-Mic", privacy: .public)'")
            attachLocked(matched)
            return
        }

        startPollTimerLocked()
        updateSnapshotLocked { state in
            state.connection = .searching
        }
    }

    private func attachLocked(_ target: CBPeripheral) {
        stopPollTimerLocked()
        peripheral = target
        target.delegate = self
        let displayName = target.name ?? config.deviceNamePrefix
        updateSnapshotLocked { state in
            state.connection = .connecting(displayName)
        }
        central.connect(target, options: nil)
    }

    private func scheduleAuthRetryLocked() {
        guard authRetryWorkItem == nil else { return }
        let workItem = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.authRetryWorkItem = nil
            guard let p = self.peripheral, p.state == .connected else { return }
            Self.log.info("Retrying BLE notifications, status read & config sync after encryption settled")
            if let audioChar = self.audioTxChar, !audioChar.isNotifying {
                p.setNotifyValue(true, for: audioChar)
            }
            if let statusChar = self.statusTxChar {
                if !statusChar.isNotifying {
                    p.setNotifyValue(true, for: statusChar)
                }
                p.readValue(for: statusChar)
            }
            self.sendConfigLocked()
        }
        authRetryWorkItem = workItem
        queue.asyncAfter(deadline: .now() + 1.5, execute: workItem)
    }

    private func sendConfigLocked() {
        guard let payload = ControlCommand.setConfig(config) else { return }
        writeControlLocked(payload)
    }

    private func writeControlLocked(_ data: Data) {
        guard let p = peripheral, p.state == .connected, let char = controlRxChar else {
            return
        }
        // Always use .withResponse so CoreBluetooth transparently performs ATT Long Write when needed.
        p.writeValue(data, for: char, type: .withResponse)
    }

    private func handleAudioNotificationLocked(_ data: Data) {
        guard let frame = AudioFrame.parse(data) else {
            Self.log.warning("Dropped malformed audio packet (len=\(data.count, privacy: .public))")
            return
        }
        switch frame.flag {
        case .start:
            activeSessionID = frame.sessionID
            audioRouter.beginUtterance()
            updateSnapshotLocked { $0.isStreamingAudio = true }

        case .data:
            if activeSessionID != frame.sessionID {
                activeSessionID = frame.sessionID
                audioRouter.beginUtterance()
                updateSnapshotLocked { $0.isStreamingAudio = true }
            }
            if !frame.payload.isEmpty {
                audioRouter.appendOpusFrame(frame.payload)
            }

        case .end:
            if activeSessionID == frame.sessionID || snapshot.isStreamingAudio {
                activeSessionID = nil
                audioRouter.endUtterance()
                updateSnapshotLocked { $0.isStreamingAudio = false }
            }
        }
    }

    private func updateSnapshotLocked(_ mutate: (inout BridgeSnapshot) -> Void) {
        var next = snapshot
        mutate(&next)
        guard next != snapshot else { return }
        snapshot = next
        let callback = onSnapshotChanged
        DispatchQueue.main.async {
            callback?(next)
        }
    }
}

// MARK: - CBCentralManagerDelegate

extension BleManager: CBCentralManagerDelegate {
    public func centralManagerDidUpdateState(_ central: CBCentralManager) {
        switch central.state {
        case .poweredOn:
            Self.log.info("Bluetooth powered on; waiting for OS-paired StickS3 HID device")
            audioRouter.configure(deviceName: config.virtualAudioDevice, gain: config.audioGain)
            attemptAttachLocked()
        case .poweredOff:
            Self.log.warning("Bluetooth powered off")
            stopPollTimerLocked()
            authRetryWorkItem?.cancel()
            authRetryWorkItem = nil
            peripheral = nil
            audioTxChar = nil
            controlRxChar = nil
            statusTxChar = nil
            audioRouter.flush()
            updateSnapshotLocked {
                $0.connection = .bluetoothUnavailable("Bluetooth is turned off")
                $0.deviceStatus = nil
                $0.isStreamingAudio = false
            }
        case .unauthorized:
            updateSnapshotLocked {
                $0.connection = .bluetoothUnavailable("Bluetooth permission denied")
            }
        case .unsupported:
            updateSnapshotLocked {
                $0.connection = .bluetoothUnavailable("Bluetooth LE unsupported")
            }
        default:
            updateSnapshotLocked {
                $0.connection = .searching
            }
        }
    }

    public func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        let name = peripheral.name ?? config.deviceNamePrefix
        Self.log.notice("Attached to OS-paired '\(name, privacy: .public)'")
        updateSnapshotLocked {
            $0.connection = .connected(name)
        }
        peripheral.discoverServices([BleProtocol.serviceUUID])
    }

    public func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        Self.log.warning("Failed to attach: \(error?.localizedDescription ?? "unknown", privacy: .public)")
        if self.peripheral?.identifier == peripheral.identifier {
            self.peripheral = nil
        }
        attemptAttachLocked()
    }

    public func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        Self.log.notice("Disconnected from '\(peripheral.name ?? "StickS3-Mic", privacy: .public)' (\(error?.localizedDescription ?? "clean", privacy: .public))")
        if self.peripheral?.identifier == peripheral.identifier {
            self.peripheral = nil
            self.audioTxChar = nil
            self.controlRxChar = nil
            self.statusTxChar = nil
        }
        authRetryWorkItem?.cancel()
        authRetryWorkItem = nil
        activeSessionID = nil
        audioRouter.flush()
        updateSnapshotLocked {
            $0.connection = .searching
            $0.deviceStatus = nil
            $0.isStreamingAudio = false
        }
        attemptAttachLocked()
    }
}

// MARK: - CBPeripheralDelegate

extension BleManager: CBPeripheralDelegate {
    public func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        if let error {
            Self.log.error("Service discovery failed: \(error.localizedDescription, privacy: .public)")
            return
        }
        guard let service = peripheral.services?.first(where: { $0.uuid == BleProtocol.serviceUUID }) else {
            Self.log.warning("StickS3-Mic service not found on peripheral")
            return
        }
        peripheral.discoverCharacteristics(
            [BleProtocol.audioTxUUID, BleProtocol.controlRxUUID, BleProtocol.statusTxUUID],
            for: service
        )
    }

    public func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        if let error {
            Self.log.error("Characteristic discovery failed: \(error.localizedDescription, privacy: .public)")
            return
        }
        for char in service.characteristics ?? [] {
            switch char.uuid {
            case BleProtocol.audioTxUUID:
                audioTxChar = char
                peripheral.setNotifyValue(true, for: char)
            case BleProtocol.controlRxUUID:
                controlRxChar = char
            case BleProtocol.statusTxUUID:
                statusTxChar = char
                peripheral.setNotifyValue(true, for: char)
                peripheral.readValue(for: char)
            default:
                break
            }
        }
        Self.log.info("Characteristics ready; pushing configuration to StickS3")
        sendConfigLocked()
    }

    public func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        if let error {
            Self.log.warning("Characteristic update error (\(characteristic.uuid.uuidString, privacy: .public)): \(error.localizedDescription, privacy: .public)")
            if (error as NSError).code == CBATTError.insufficientAuthentication.rawValue ||
               (error as NSError).code == CBATTError.insufficientEncryption.rawValue {
                scheduleAuthRetryLocked()
            }
            return
        }
        guard let data = characteristic.value else { return }
        switch characteristic.uuid {
        case BleProtocol.audioTxUUID:
            handleAudioNotificationLocked(data)
        case BleProtocol.statusTxUUID:
            if let status = DeviceStatus.parse(jsonData: data) {
                if status != snapshot.deviceStatus {
                    Self.log.info("Device status: bat=\(status.battery, privacy: .public)% hid=\(status.hidReady, privacy: .public) off=\(status.screenOff, privacy: .public) auto=\(status.autoEnter, privacy: .public) sbtn=\(status.singleButtonMode, privacy: .public) mode=\(status.mode.rawValue, privacy: .public)")
                }
                updateSnapshotLocked { $0.deviceStatus = status }
            }
        default:
            break
        }
    }

    public func peripheral(_ peripheral: CBPeripheral, didUpdateNotificationStateFor characteristic: CBCharacteristic, error: Error?) {
        if let error {
            Self.log.warning("Notification subscribe error (\(characteristic.uuid.uuidString, privacy: .public)): \(error.localizedDescription, privacy: .public)")
            if (error as NSError).code == CBATTError.insufficientAuthentication.rawValue ||
               (error as NSError).code == CBATTError.insufficientEncryption.rawValue {
                scheduleAuthRetryLocked()
            }
            return
        }
        if characteristic.uuid == BleProtocol.audioTxUUID {
            Self.log.notice("Audio stream notify=\(characteristic.isNotifying, privacy: .public)")
        } else if characteristic.uuid == BleProtocol.statusTxUUID {
            Self.log.info("Status stream notify=\(characteristic.isNotifying, privacy: .public)")
        }
    }

    public func peripheral(_ peripheral: CBPeripheral, didWriteValueFor characteristic: CBCharacteristic, error: Error?) {
        if let error {
            Self.log.error("Control write failed: \(error.localizedDescription, privacy: .public)")
            if (error as NSError).code == CBATTError.insufficientAuthentication.rawValue ||
               (error as NSError).code == CBATTError.insufficientEncryption.rawValue {
                scheduleAuthRetryLocked()
            }
        }
    }
}
