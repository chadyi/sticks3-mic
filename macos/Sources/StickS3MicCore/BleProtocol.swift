import CoreBluetooth
import Foundation

public enum BleProtocol {
    public static let serviceUUID = CBUUID(string: "534D0000-4D49-4331-8000-00805F9B34FB")
    public static let audioTxUUID = CBUUID(string: "534D0001-4D49-4331-8000-00805F9B34FB")
    public static let controlRxUUID = CBUUID(string: "534D0002-4D49-4331-8000-00805F9B34FB")
    public static let statusTxUUID = CBUUID(string: "534D0003-4D49-4331-8000-00805F9B34FB")

    public static let audioHeaderSize = 12
    public static let audioVersion: UInt8 = 1
}

public enum AudioFrameFlag: UInt8, Equatable, Sendable {
    case data = 0x00
    case start = 0x01
    case end = 0x02
}

public struct AudioFrame: Equatable, Sendable {
    public let version: UInt8
    public let flag: AudioFrameFlag
    public let sessionID: UInt16
    public let sequence: UInt32
    public let payload: Data

    public static func parse(_ data: Data) -> AudioFrame? {
        guard data.count >= BleProtocol.audioHeaderSize else { return nil }
        let bytes = [UInt8](data)
        let version = bytes[0]
        guard version == BleProtocol.audioVersion else { return nil }
        guard let flag = AudioFrameFlag(rawValue: bytes[1]) else { return nil }

        let sessionID = UInt16(bytes[2]) | (UInt16(bytes[3]) << 8)
        let sequence = UInt32(bytes[4])
            | (UInt32(bytes[5]) << 8)
            | (UInt32(bytes[6]) << 16)
            | (UInt32(bytes[7]) << 24)
        let payloadLen = Int(UInt16(bytes[8]) | (UInt16(bytes[9]) << 8))

        guard data.count >= BleProtocol.audioHeaderSize + payloadLen else { return nil }
        let startIdx = data.index(data.startIndex, offsetBy: BleProtocol.audioHeaderSize)
        let endIdx = data.index(startIdx, offsetBy: payloadLen)
        return AudioFrame(
            version: version,
            flag: flag,
            sessionID: sessionID,
            sequence: sequence,
            payload: Data(data[startIdx..<endIdx])
        )
    }
}

public struct DeviceStatus: Equatable, Sendable {
    public let firmware: String
    public let battery: Int
    public let charging: Bool
    public let usbPowered: Bool
    public let recording: Bool
    public let hidReady: Bool
    public let screenOff: Bool
    public let idleSleepSeconds: Int
    public let mode: InteractionMode
    public let autoEnter: Bool
    public let singleButtonMode: Bool

    public static func parse(jsonData: Data) -> DeviceStatus? {
        guard let obj = try? JSONSerialization.jsonObject(with: jsonData) as? [String: Any] else {
            return nil
        }
        let firmware = (obj["fw"] as? String) ?? (obj["firmware"] as? String) ?? "unknown"
        let battery = (obj["bat"] as? Int) ?? (obj["battery"] as? Int) ?? 0
        let charging = (obj["chg"] as? Bool) ?? (obj["charging"] as? Bool) ?? false
        let usbPowered = (obj["usb"] as? Bool) ?? (obj["usb_powered"] as? Bool) ?? false
        let recording = (obj["rec"] as? Bool) ?? (obj["recording"] as? Bool) ?? false
        let hidReady = (obj["hid"] as? Bool) ?? (obj["hid_ready"] as? Bool) ?? false
        let screenOff = (obj["off"] as? Bool) ?? (obj["screen_off"] as? Bool) ?? false
        let idleSleepSeconds = (obj["slp"] as? Int) ?? (obj["idle_sleep_s"] as? Int) ?? 300
        let modeStr = (obj["mode"] as? String) ?? InteractionMode.clickToTalk.rawValue
        let mode = InteractionMode(rawValue: modeStr) ?? .clickToTalk
        let autoEnter = (obj["auto"] as? Bool) ?? (obj["auto_enter"] as? Bool) ?? true
        let singleButtonMode = (obj["sbtn"] as? Bool) ?? (obj["single_btn"] as? Bool) ?? true

        return DeviceStatus(
            firmware: firmware,
            battery: battery,
            charging: charging,
            usbPowered: usbPowered,
            recording: recording,
            hidReady: hidReady,
            screenOff: screenOff,
            idleSleepSeconds: idleSleepSeconds,
            mode: mode,
            autoEnter: autoEnter,
            singleButtonMode: singleButtonMode
        )
    }
}

public enum ControlCommand {
    public static func getStatus() -> Data {
        Data(#"{"cmd":"get_status"}"#.utf8)
    }

    public static func setScreenOff(_ off: Bool) -> Data {
        Data("{\"cmd\":\"set_screen_off\",\"off\":\(off ? "true" : "false")}".utf8)
    }

    public static func setConfig(_ config: AppConfig) -> Data? {
        let c = config.normalized()
        let primary = c.resolvedPrimaryHid
        let secSingle = c.resolvedSecondarySingleHid
        let secDouble = c.resolvedSecondaryDoubleHid

        let payload: [String: Any] = [
            "cmd": "set_config",
            "mode": c.interactionMode.rawValue,
            "trigger": c.triggerMode.rawValue,
            "primary_mod": Int(primary.modifiers),
            "primary_key": Int(primary.keycode),
            "sec_single_mod": Int(secSingle.modifiers),
            "sec_single_key": Int(secSingle.keycode),
            "sec_double_mod": Int(secDouble.modifiers),
            "sec_double_key": Int(secDouble.keycode),
            "sec_double_ms": c.secondaryDoubleClickMs,
            "stop_delay_ms": c.stopDelayMs,
            "auto_enter": c.autoEnter,
            "auto_enter_delay_ms": c.autoEnterDelayMs,
            "auto_enter_tiers": c.autoEnterDelayTiers,
            "single_btn": c.singleButtonMode,
            "primary_double_ms": c.primaryDoubleClickMs,
            "primary_long_ms": c.primaryLongPressMs,
            "screen_off": c.screenOff,
            "idle_sleep_s": c.idleSleepSeconds,
        ]
        return try? JSONSerialization.data(withJSONObject: payload, options: [.sortedKeys])
    }
}
