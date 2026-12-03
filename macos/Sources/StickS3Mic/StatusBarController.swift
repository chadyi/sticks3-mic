import AppKit
import Foundation
import StickS3MicCore

final class StatusBarController: NSObject {
    private let statusItem: NSStatusItem
    private let configStore: ConfigStore
    private let audioOutput: VirtualAudioOutput
    private let bleManager: BleManager
    private var config: AppConfig
    private var snapshot = BridgeSnapshot()

    private let menu = NSMenu()
    private let deviceItem = NSMenuItem(title: "Waiting for StickS3-Mic...", action: nil, keyEquivalent: "")
    private let detailItem = NSMenuItem(title: "Pair StickS3-Mic in macOS Bluetooth Settings", action: nil, keyEquivalent: "")
    private let audioItem = NSMenuItem(title: "Audio: Checking...", action: nil, keyEquivalent: "")
    private let screenOffItem = NSMenuItem(title: "Keep Screen Off", action: #selector(toggleScreenOff), keyEquivalent: "")
    private let autoEnterItem = NSMenuItem(title: "Auto Enter", action: #selector(toggleAutoEnter), keyEquivalent: "")
    private let singleButtonItem = NSMenuItem(title: "Front-Button Full Control", action: #selector(toggleSingleButtonMode), keyEquivalent: "")
    private let clickModeItem = NSMenuItem(title: "Click to Talk", action: #selector(selectClickToTalk), keyEquivalent: "")
    private let holdModeItem = NSMenuItem(title: "Hold to Talk", action: #selector(selectHoldToTalk), keyEquivalent: "")

    init(configStore: ConfigStore = ConfigStore()) {
        self.configStore = configStore
        self.config = (try? configStore.load()) ?? AppConfig()
        self.audioOutput = VirtualAudioOutput()
        self.audioOutput.configure(deviceName: config.virtualAudioDevice, gain: config.audioGain)
        self.audioOutput.prepare()
        self.bleManager = BleManager(config: config, audioRouter: audioOutput)
        self.statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        super.init()

        buildMenu()
        statusItem.menu = menu
        refreshUI()

        bleManager.onSnapshotChanged = { [weak self] next in
            self?.snapshot = next
            self?.refreshUI()
        }

        NSWorkspace.shared.notificationCenter.addObserver(
            self,
            selector: #selector(handleSystemWake),
            name: NSWorkspace.didWakeNotification,
            object: nil
        )
    }

    deinit {
        NSWorkspace.shared.notificationCenter.removeObserver(self)
        bleManager.shutdown()
    }

    private func buildMenu() {
        deviceItem.isEnabled = false
        detailItem.isEnabled = false
        audioItem.isEnabled = false

        screenOffItem.target = self
        autoEnterItem.target = self
        singleButtonItem.target = self
        clickModeItem.target = self
        holdModeItem.target = self

        let modeMenu = NSMenu()
        modeMenu.addItem(clickModeItem)
        modeMenu.addItem(holdModeItem)
        let modeParent = NSMenuItem(title: "Interaction Mode", action: nil, keyEquivalent: "")
        modeParent.submenu = modeMenu

        let openConfig = NSMenuItem(title: "Open Config File", action: #selector(openConfigFile), keyEquivalent: ",")
        openConfig.target = self
        let reloadConfig = NSMenuItem(title: "Reload Config", action: #selector(reloadConfigFile), keyEquivalent: "r")
        reloadConfig.target = self
        let reconnect = NSMenuItem(title: "Reconnect", action: #selector(reconnectDevice), keyEquivalent: "")
        reconnect.target = self
        let openBluetooth = NSMenuItem(title: "Open Bluetooth Settings...", action: #selector(openBluetoothSettings), keyEquivalent: "")
        openBluetooth.target = self
        let quit = NSMenuItem(title: "Quit StickS3 Mic", action: #selector(quitApp), keyEquivalent: "q")
        quit.target = self

        menu.addItem(deviceItem)
        menu.addItem(detailItem)
        menu.addItem(audioItem)
        menu.addItem(.separator())
        menu.addItem(screenOffItem)
        menu.addItem(autoEnterItem)
        menu.addItem(singleButtonItem)
        menu.addItem(modeParent)
        menu.addItem(.separator())
        menu.addItem(openConfig)
        menu.addItem(reloadConfig)
        menu.addItem(reconnect)
        menu.addItem(openBluetooth)
        menu.addItem(.separator())
        menu.addItem(quit)
    }

    private func refreshUI() {
        updateStatusIcon()

        switch snapshot.connection {
        case .bluetoothUnavailable(let reason):
            deviceItem.title = reason
            detailItem.title = "Enable Bluetooth to connect StickS3-Mic"
        case .searching:
            deviceItem.title = "Waiting for \(config.deviceNamePrefix)..."
            detailItem.title = "Pair in macOS Bluetooth Settings (no Accessibility needed)"
        case .connecting(let name):
            deviceItem.title = "Connecting to \(name)..."
            detailItem.title = "Attaching wireless audio stream"
        case .connected(let name):
            if let status = snapshot.deviceStatus {
                let bolt = status.charging ? " ⚡" : (status.usbPowered ? " USB" : "")
                deviceItem.title = "\(name) · \(status.battery)%\(bolt)"
                let hidBadge = status.hidReady ? "HID Keyboard Ready" : "HID Pending"
                let recBadge = snapshot.isRecording ? " · Listening" : ""
                detailItem.title = "\(hidBadge)\(recBadge) · fw \(status.firmware)"
            } else {
                deviceItem.title = "\(name) · Connected"
                detailItem.title = "Syncing configuration..."
            }
        }

        let audioAvailable = audioOutput.isDeviceAvailable(named: config.virtualAudioDevice)
        audioItem.title = audioAvailable
            ? "Audio Output: \(config.virtualAudioDevice)"
            : "Audio Output Missing: \(config.virtualAudioDevice)"

        screenOffItem.state = config.screenOff ? .on : .off
        autoEnterItem.state = config.autoEnter ? .on : .off
        singleButtonItem.state = config.singleButtonMode ? .on : .off
        clickModeItem.state = config.interactionMode == .clickToTalk ? .on : .off
        holdModeItem.state = config.interactionMode == .holdToTalk ? .on : .off
    }

    private func updateStatusIcon() {
        guard let button = statusItem.button else { return }
        let symbolName: String
        let description: String

        if snapshot.isRecording {
            symbolName = "mic.fill"
            description = "StickS3 Mic Listening"
        } else if case .connected = snapshot.connection {
            symbolName = "waveform"
            description = "StickS3 Mic Connected"
        } else {
            symbolName = "mic.slash"
            description = "StickS3 Mic Disconnected"
        }

        if let image = NSImage(systemSymbolName: symbolName, accessibilityDescription: description) {
            image.isTemplate = true
            button.image = image
            button.title = ""
        } else {
            button.title = snapshot.isRecording ? "REC" : "Mic"
        }
    }

    private func persistAndSyncConfig() {
        try? configStore.save(config)
        bleManager.updateConfig(config, pushToDevice: true)
        refreshUI()
    }

    @objc private func toggleScreenOff() {
        config.screenOff.toggle()
        try? configStore.save(config)
        bleManager.setScreenOff(config.screenOff)
        refreshUI()
    }

    @objc private func toggleAutoEnter() {
        config.autoEnter.toggle()
        persistAndSyncConfig()
    }

    @objc private func toggleSingleButtonMode() {
        config.singleButtonMode.toggle()
        persistAndSyncConfig()
    }

    @objc private func selectClickToTalk() {
        config.interactionMode = .clickToTalk
        persistAndSyncConfig()
    }

    @objc private func selectHoldToTalk() {
        config.interactionMode = .holdToTalk
        persistAndSyncConfig()
    }

    @objc private func openConfigFile() {
        try? configStore.ensureFileExists()
        NSWorkspace.shared.open(configStore.fileURL)
    }

    @objc private func reloadConfigFile() {
        if let loaded = try? configStore.load() {
            config = loaded
            bleManager.updateConfig(config, pushToDevice: true)
            refreshUI()
        }
    }

    @objc private func reconnectDevice() {
        bleManager.reconnectNow()
    }

    @objc private func openBluetoothSettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.BluetoothSettings") {
            NSWorkspace.shared.open(url)
        }
    }

    @objc private func handleSystemWake() {
        bleManager.reconnectNow()
    }

    @objc private func quitApp() {
        bleManager.shutdown()
        NSApp.terminate(nil)
    }
}
