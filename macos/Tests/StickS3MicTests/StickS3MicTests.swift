import Foundation
import XCTest
@testable import StickS3MicCore

final class StickS3MicTests: XCTestCase {
    func testHidKeyMappingModifiersAndKeys() {
        XCTAssertEqual(HidKeyMapping.parse("right_option"), HidShortcut(modifiers: 0x40, keycode: 0x00))
        XCTAssertEqual(HidKeyMapping.parse("ropt"), HidShortcut(modifiers: 0x40, keycode: 0x00))
        XCTAssertEqual(HidKeyMapping.parse("left_option"), HidShortcut(modifiers: 0x04, keycode: 0x00))
        XCTAssertEqual(HidKeyMapping.parse("return"), HidShortcut(modifiers: 0x00, keycode: 0x28))
        XCTAssertEqual(HidKeyMapping.parse("escape"), HidShortcut(modifiers: 0x00, keycode: 0x29))
        XCTAssertEqual(HidKeyMapping.parse("f13"), HidShortcut(modifiers: 0x00, keycode: 0x68))
        XCTAssertEqual(HidKeyMapping.parse("f24"), HidShortcut(modifiers: 0x00, keycode: 0x73))
        XCTAssertEqual(HidKeyMapping.parse("cmd+shift+space"), HidShortcut(modifiers: 0x0A, keycode: 0x2C))
        XCTAssertEqual(HidKeyMapping.parse("none"), HidShortcut.none)
        XCTAssertEqual(HidKeyMapping.parse(""), HidShortcut.none)
        XCTAssertNil(HidKeyMapping.parse("unknown_key_xyz"))
        XCTAssertNil(HidKeyMapping.parse("a+b"))
    }

    func testAudioFrameParsing() {
        let payload = Data([0xAA, 0xBB, 0xCC, 0xDD])
        var raw = Data([
            1,          // version
            0x00,       // flag: data
            0x34, 0x12, // session_id = 0x1234
            0x07, 0x00, 0x00, 0x00, // seq = 7
            0x04, 0x00, // len = 4
            0x00, 0x00, // reserved
        ])
        raw.append(payload)

        let frame = AudioFrame.parse(raw)
        XCTAssertEqual(frame?.version, 1)
        XCTAssertEqual(frame?.flag, .data)
        XCTAssertEqual(frame?.sessionID, 0x1234)
        XCTAssertEqual(frame?.sequence, 7)
        XCTAssertEqual(frame?.payload, payload)

        // Start & End frames with empty payload
        let startRaw = Data([1, 0x01, 0x01, 0x00, 0, 0, 0, 0, 0, 0, 0, 0])
        XCTAssertEqual(AudioFrame.parse(startRaw)?.flag, .start)
        let endRaw = Data([1, 0x02, 0x01, 0x00, 9, 0, 0, 0, 0, 0, 0, 0])
        XCTAssertEqual(AudioFrame.parse(endRaw)?.flag, .end)

        // Malformed inputs
        XCTAssertNil(AudioFrame.parse(Data([1, 0x00, 0]))) // too short
        XCTAssertNil(AudioFrame.parse(Data([2, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]))) // bad version
        XCTAssertNil(AudioFrame.parse(Data([1, 0x09, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]))) // bad flag
        XCTAssertNil(AudioFrame.parse(Data([1, 0x00, 0, 0, 0, 0, 0, 0, 10, 0, 0, 0]))) // truncated payload
    }

    func testDeviceStatusParsingCompactAndVerbose() {
        let compact = Data(#"{"fw":"0.1.0","bat":86,"chg":false,"usb":true,"rec":true,"hid":true,"off":true,"slp":3600,"mode":"hold_to_talk","auto":false,"sbtn":false}"#.utf8)
        let parsed = DeviceStatus.parse(jsonData: compact)
        XCTAssertEqual(parsed?.firmware, "0.1.0")
        XCTAssertEqual(parsed?.battery, 86)
        XCTAssertEqual(parsed?.charging, false)
        XCTAssertEqual(parsed?.usbPowered, true)
        XCTAssertEqual(parsed?.recording, true)
        XCTAssertEqual(parsed?.hidReady, true)
        XCTAssertEqual(parsed?.screenOff, true)
        XCTAssertEqual(parsed?.idleSleepSeconds, 3600)
        XCTAssertEqual(parsed?.mode, .holdToTalk)
        XCTAssertEqual(parsed?.autoEnter, false)
        XCTAssertEqual(parsed?.singleButtonMode, false)
    }

    func testControlCommandSetConfigSerialization() throws {
        var cfg = AppConfig()
        cfg.interactionMode = .holdToTalk
        cfg.triggerMode = .doubleTap
        cfg.primaryShortcut = "cmd+shift+space"
        cfg.singleButtonMode = true
        cfg.primaryDoubleClickMs = 260
        cfg.primaryLongPressMs = 600
        cfg.screenOff = true
        cfg.idleSleepSeconds = 1800

        let data = try XCTUnwrap(ControlCommand.setConfig(cfg))
        let json = try XCTUnwrap(JSONSerialization.jsonObject(with: data) as? [String: Any])
        XCTAssertEqual(json["cmd"] as? String, "set_config")
        XCTAssertEqual(json["mode"] as? String, "hold_to_talk")
        XCTAssertEqual(json["trigger"] as? String, "double_tap")
        XCTAssertEqual(json["primary_mod"] as? Int, 0x0A)
        XCTAssertEqual(json["primary_key"] as? Int, 0x2C)
        XCTAssertEqual(json["sec_single_key"] as? Int, 0x28)
        XCTAssertEqual(json["sec_double_key"] as? Int, 0x29)
        XCTAssertEqual(json["single_btn"] as? Bool, true)
        XCTAssertEqual(json["primary_double_ms"] as? Int, 260)
        XCTAssertEqual(json["primary_long_ms"] as? Int, 600)
        XCTAssertEqual(json["screen_off"] as? Bool, true)
        XCTAssertEqual(json["idle_sleep_s"] as? Int, 1800)
    }

    func testConfigTomlRoundTripAndClamping() throws {
        var cfg = AppConfig()
        cfg.deviceID = "9298"
        cfg.virtualAudioDevice = "BlackHole 2ch"
        cfg.audioGain = 12.0 // should clamp to 8.0
        cfg.stopDelayMs = 240
        cfg.autoEnter = false
        cfg.autoEnterDelayTiers = "4:800,12:1500,*:2500"
        cfg.singleButtonMode = true
        cfg.primaryDoubleClickMs = 0 // 0 disables double-click for instant 0ms start
        cfg.primaryLongPressMs = 200 // should clamp to 300
        cfg.screenOff = true
        cfg.idleSleepSeconds = 10 // should clamp to 30

        let rendered = ConfigStore.renderTOML(cfg)
        let parsed = try ConfigStore.parse(tomlString: rendered)
        XCTAssertEqual(parsed.deviceID, "9298")
        XCTAssertEqual(parsed.audioGain, 8.0, accuracy: 0.001)
        XCTAssertEqual(parsed.stopDelayMs, 240)
        XCTAssertEqual(parsed.autoEnter, false)
        XCTAssertEqual(parsed.autoEnterDelayTiers, "4:800,12:1500,*:2500")
        XCTAssertEqual(parsed.singleButtonMode, true)
        XCTAssertEqual(parsed.primaryDoubleClickMs, 0)
        XCTAssertEqual(parsed.primaryLongPressMs, 300)
        XCTAssertEqual(parsed.screenOff, true)
        XCTAssertEqual(parsed.idleSleepSeconds, 30)

        XCTAssertTrue(parsed.matchesPeripheralName("StickS3-Mic-9298"))
        XCTAssertFalse(parsed.matchesPeripheralName("StickS3-Mic-1111"))
        XCTAssertFalse(parsed.matchesPeripheralName("OtherDevice"))
    }

    func testAudioRingBufferPrebufferAndDrain() {
        let ring = AudioRingBuffer(capacity: 16, maxBufferedFrames: 12)
        ring.beginUtterance(prebufferFrames: 6)

        var out = [Float](repeating: -1, count: 4)
        let samples1: [Float] = [0.25, 0.5, 0.75, 1.0]
        samples1.withUnsafeBufferPointer { ring.write($0, gain: 1.0) }

        // Not primed yet (4 < 6), read returns silence without underrun.
        XCTAssertEqual(ring.read(into: &out, count: 4), 0)
        XCTAssertEqual(out, [0, 0, 0, 0])
        XCTAssertEqual(ring.takeUnderrunCount(), 0)

        // Push 2 more samples to prime (total 6).
        let samples2: [Float] = [-0.5, 2.0]
        samples2.withUnsafeBufferPointer { ring.write($0, gain: 1.0) }

        XCTAssertEqual(ring.read(into: &out, count: 4), 4)
        XCTAssertEqual(out, [0.25, 0.5, 0.75, 1.0])

        ring.markDraining()
        XCTAssertEqual(ring.read(into: &out, count: 4), 2)
        XCTAssertEqual(out, [-0.5, 1.0, 0, 0])
        XCTAssertEqual(ring.takeUnderrunCount(), 0)
    }
}
