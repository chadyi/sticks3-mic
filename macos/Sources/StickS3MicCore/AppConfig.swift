import Foundation
import TOMLKit

public enum InteractionMode: String, Codable, CaseIterable, Sendable {
    case clickToTalk = "click_to_talk"
    case holdToTalk = "hold_to_talk"

    public var displayName: String {
        switch self {
        case .clickToTalk: return "Click to Talk"
        case .holdToTalk: return "Hold to Talk"
        }
    }
}

public enum TriggerMode: String, Codable, CaseIterable, Sendable {
    case tap = "tap"
    case hold = "hold"
    case doubleTap = "double_tap"
}

public struct AppConfig: Equatable, Sendable {
    public var deviceNamePrefix: String = "StickS3-Mic"
    public var deviceID: String = ""

    public var virtualAudioDevice: String = "BlackHole 2ch"
    public var audioGain: Double = 1.0

    public var interactionMode: InteractionMode = .clickToTalk
    public var triggerMode: TriggerMode = .tap
    public var primaryShortcut: String = "right_option"
    public var secondarySingleClickShortcut: String = "return"
    public var secondaryDoubleClickShortcut: String = "escape"
    public var secondaryDoubleClickMs: Int = 280
    public var stopDelayMs: Int = 180

    public var autoEnter: Bool = true
    public var autoEnterDelayMs: Int = 1500
    public var autoEnterDelayTiers: String = "5:1000,15:1800,*:3000"

    public var singleButtonMode: Bool = true
    public var primaryDoubleClickMs: Int = 240
    public var primaryLongPressMs: Int = 550

    public var screenOff: Bool = false
    public var idleSleepSeconds: Int = 0

    public init() {}

    public func normalized() -> AppConfig {
        var copy = self
        copy.deviceNamePrefix = deviceNamePrefix.trimmingCharacters(in: .whitespacesAndNewlines)
        if copy.deviceNamePrefix.isEmpty {
            copy.deviceNamePrefix = "StickS3-Mic"
        }
        copy.deviceID = deviceID.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        copy.virtualAudioDevice = virtualAudioDevice.trimmingCharacters(in: .whitespacesAndNewlines)
        if copy.virtualAudioDevice.isEmpty {
            copy.virtualAudioDevice = "BlackHole 2ch"
        }
        copy.audioGain = min(8.0, max(0.0, audioGain))
        copy.secondaryDoubleClickMs = min(1000, max(100, secondaryDoubleClickMs))
        copy.stopDelayMs = min(2000, max(0, stopDelayMs))
        copy.autoEnterDelayMs = min(30_000, max(0, autoEnterDelayMs))
        copy.autoEnterDelayTiers = String(autoEnterDelayTiers.trimmingCharacters(in: .whitespacesAndNewlines).prefix(95))
        if copy.primaryDoubleClickMs <= 0 {
            copy.primaryDoubleClickMs = 0
        } else {
            copy.primaryDoubleClickMs = min(1000, max(100, copy.primaryDoubleClickMs))
        }
        copy.primaryLongPressMs = min(1500, max(300, primaryLongPressMs))
        if copy.idleSleepSeconds <= 0 {
            copy.idleSleepSeconds = 0
        } else {
            copy.idleSleepSeconds = min(86_400, max(30, copy.idleSleepSeconds))
        }
        return copy
    }

    public var resolvedPrimaryHid: HidShortcut {
        HidKeyMapping.parse(primaryShortcut) ?? HidShortcut(modifiers: 0x40, keycode: 0x00)
    }

    public var resolvedSecondarySingleHid: HidShortcut {
        HidKeyMapping.parse(secondarySingleClickShortcut) ?? HidShortcut(modifiers: 0x00, keycode: 0x28)
    }

    public var resolvedSecondaryDoubleHid: HidShortcut {
        HidKeyMapping.parse(secondaryDoubleClickShortcut) ?? HidShortcut(modifiers: 0x00, keycode: 0x29)
    }

    /// Matches a BLE peripheral name against `deviceNamePrefix` and optional `deviceID`.
    public func matchesPeripheralName(_ name: String?) -> Bool {
        guard let rawName = name?.trimmingCharacters(in: .whitespacesAndNewlines), !rawName.isEmpty else {
            return false
        }
        let lowerName = rawName.lowercased()
        let lowerPrefix = deviceNamePrefix.lowercased()
        guard lowerName.hasPrefix(lowerPrefix) else {
            return false
        }
        if deviceID.isEmpty {
            return true
        }
        return lowerName.hasSuffix(deviceID.lowercased())
    }
}

public final class ConfigStore {
    public let fileURL: URL

    public static var defaultURL: URL {
        let support = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
            ?? URL(fileURLWithPath: NSHomeDirectory()).appendingPathComponent("Library/Application Support")
        return support
            .appendingPathComponent("StickS3Mic", isDirectory: true)
            .appendingPathComponent("config.toml")
    }

    public init(fileURL: URL = ConfigStore.defaultURL) {
        self.fileURL = fileURL
    }

    public func ensureFileExists() throws {
        if FileManager.default.fileExists(atPath: fileURL.path) {
            return
        }
        try save(AppConfig())
    }

    public func load() throws -> AppConfig {
        if !FileManager.default.fileExists(atPath: fileURL.path) {
            let defaults = AppConfig()
            try? save(defaults)
            return defaults
        }
        let content = try String(contentsOf: fileURL, encoding: .utf8)
        return try Self.parse(tomlString: content)
    }

    public func save(_ config: AppConfig) throws {
        let directory = fileURL.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let content = Self.renderTOML(config.normalized())
        try content.write(to: fileURL, atomically: true, encoding: .utf8)
    }

    public static func parse(tomlString: String) throws -> AppConfig {
        let table = try TOMLTable(string: tomlString)
        var cfg = AppConfig()

        if let device = table["device"]?.table {
            if let v = device["name_prefix"]?.string { cfg.deviceNamePrefix = v }
            if let v = device["id"]?.string { cfg.deviceID = v }
        }

        if let audio = table["audio"]?.table {
            if let v = audio["virtual_device"]?.string { cfg.virtualAudioDevice = v }
            if let v = audio["gain"]?.double { cfg.audioGain = v }
            else if let v = audio["gain"]?.int { cfg.audioGain = Double(v) }
        }

        if let hid = table["hid"]?.table {
            if let v = hid["interaction_mode"]?.string, let mode = InteractionMode(rawValue: v) {
                cfg.interactionMode = mode
            }
            if let v = hid["trigger_mode"]?.string, let trig = TriggerMode(rawValue: v) {
                cfg.triggerMode = trig
            }
            if let v = hid["primary_shortcut"]?.string { cfg.primaryShortcut = v }
            if let v = hid["secondary_single_click_shortcut"]?.string { cfg.secondarySingleClickShortcut = v }
            if let v = hid["secondary_double_click_shortcut"]?.string { cfg.secondaryDoubleClickShortcut = v }
            if let v = hid["secondary_double_click_ms"]?.int { cfg.secondaryDoubleClickMs = v }
            if let v = hid["stop_delay_ms"]?.int { cfg.stopDelayMs = v }
            if let v = hid["auto_enter"]?.bool { cfg.autoEnter = v }
            if let v = hid["auto_enter_delay_ms"]?.int { cfg.autoEnterDelayMs = v }
            if let v = hid["auto_enter_delay_tiers"]?.string { cfg.autoEnterDelayTiers = v }
            if let v = hid["single_button_mode"]?.bool { cfg.singleButtonMode = v }
            if let v = hid["primary_double_click_ms"]?.int { cfg.primaryDoubleClickMs = v }
            if let v = hid["primary_long_press_ms"]?.int { cfg.primaryLongPressMs = v }
        }

        if let power = table["power"]?.table {
            if let v = power["screen_off"]?.bool { cfg.screenOff = v }
            if let v = power["idle_sleep_seconds"]?.int { cfg.idleSleepSeconds = v }
        }

        return cfg.normalized()
    }

    public static func renderTOML(_ config: AppConfig) -> String {
        let c = config.normalized()
        return """
        # StickS3 Mic configuration
        # Changes are pushed to StickS3 over BLE on connect or via "Reload Config".

        [device]
        name_prefix = \(escape(c.deviceNamePrefix))
        # Optional 4-hex suffix (e.g. "9298") to bind to a specific StickS3; leave empty for any.
        id = \(escape(c.deviceID))

        [audio]
        # Target virtual audio output device (e.g. "BlackHole 2ch"). System speaker is untouched.
        virtual_device = \(escape(c.virtualAudioDevice))
        # Software gain multiplier (0.0 .. 8.0)
        gain = \(String(format: "%.2f", c.audioGain))

        [hid]
        # "click_to_talk" or "hold_to_talk"
        interaction_mode = \(escape(c.interactionMode.rawValue))
        # "tap" (WeType / macOS Dictation), "hold", or "double_tap"
        trigger_mode = \(escape(c.triggerMode.rawValue))
        # Key sent directly by StickS3 BLE HID keyboard (no macOS Accessibility needed!)
        primary_shortcut = \(escape(c.primaryShortcut))
        secondary_single_click_shortcut = \(escape(c.secondarySingleClickShortcut))
        secondary_double_click_shortcut = \(escape(c.secondaryDoubleClickShortcut))
        secondary_double_click_ms = \(c.secondaryDoubleClickMs)
        # Keep mic streaming briefly after stop click to avoid clipping final syllables
        stop_delay_ms = \(c.stopDelayMs)
        # Automatically press secondary_single_click_shortcut after dictation finishes
        auto_enter = \(c.autoEnter ? "true" : "false")
        auto_enter_delay_ms = \(c.autoEnterDelayMs)
        # Duration-tiered auto-enter delays: "<seconds>:<delay_ms>,...,*:<fallback_ms>"
        auto_enter_delay_tiers = \(escape(c.autoEnterDelayTiers))
        # Map all daily actions (talk/stop/enter/cancel) to the front button so you don't need the side button
        single_button_mode = \(c.singleButtonMode ? "true" : "false")
        # Front button idle double-click window (ms); set 0 for instant 0ms start (disables double-click)
        primary_double_click_ms = \(c.primaryDoubleClickMs)
        # Front button long-press threshold (ms) for cancel/Escape
        primary_long_press_ms = \(c.primaryLongPressMs)

        [power]
        # Power off the StickS3 ST7789 LCD panel and backlight while connected
        screen_off = \(c.screenOff ? "true" : "false")
        # 0 = firmware default (3600s when screen_off=true, 300s when screen_off=false)
        idle_sleep_seconds = \(c.idleSleepSeconds)
        """
    }

    private static func escape(_ value: String) -> String {
        let escaped = value
            .replacingOccurrences(of: "\\", with: "\\\\")
            .replacingOccurrences(of: "\"", with: "\\\"")
        return "\"\(escaped)\""
    }
}
