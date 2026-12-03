import Foundation

/// USB HID keyboard modifier bitmask and usage ID (Usage Page 0x07).
public struct HidShortcut: Equatable, Sendable {
    public let modifiers: UInt8
    public let keycode: UInt8

    public static let none = HidShortcut(modifiers: 0, keycode: 0)

    public init(modifiers: UInt8, keycode: UInt8) {
        self.modifiers = modifiers
        self.keycode = keycode
    }

    public var isNone: Bool {
        modifiers == 0 && keycode == 0
    }
}

public enum HidKeyMapping {
    // Standard USB HID keyboard modifier bits (Byte 0 of 8-byte boot/report keyboard report).
    private static let modifierMap: [String: UInt8] = [
        "lctrl": 0x01, "left_ctrl": 0x01, "left_control": 0x01, "ctrl": 0x01, "control": 0x01,
        "lshift": 0x02, "left_shift": 0x02, "shift": 0x02,
        "lalt": 0x04, "left_alt": 0x04, "lopt": 0x04, "left_option": 0x04, "option": 0x04, "opt": 0x04, "alt": 0x04,
        "lcmd": 0x08, "left_cmd": 0x08, "left_command": 0x08, "lgui": 0x08, "cmd": 0x08, "command": 0x08, "gui": 0x08, "meta": 0x08,
        "rctrl": 0x10, "right_ctrl": 0x10, "right_control": 0x10,
        "rshift": 0x20, "right_shift": 0x20,
        "ralt": 0x40, "right_alt": 0x40, "ropt": 0x40, "right_option": 0x40,
        "rcmd": 0x80, "right_cmd": 0x80, "right_command": 0x80, "rgui": 0x80,
    ]

    // Standard USB HID Keyboard/Keypad Usage IDs (Usage Page 0x07, range 0x04..0x73).
    private static let keycodeMap: [String: UInt8] = [
        "a": 0x04, "b": 0x05, "c": 0x06, "d": 0x07, "e": 0x08, "f": 0x09,
        "g": 0x0A, "h": 0x0B, "i": 0x0C, "j": 0x0D, "k": 0x0E, "l": 0x0F,
        "m": 0x10, "n": 0x11, "o": 0x12, "p": 0x13, "q": 0x14, "r": 0x15,
        "s": 0x16, "t": 0x17, "u": 0x18, "v": 0x19, "w": 0x1A, "x": 0x1B,
        "y": 0x1C, "z": 0x1D,
        "1": 0x1E, "2": 0x1F, "3": 0x20, "4": 0x21, "5": 0x22,
        "6": 0x23, "7": 0x24, "8": 0x25, "9": 0x26, "0": 0x27,
        "return": 0x28, "enter": 0x28,
        "escape": 0x29, "esc": 0x29,
        "backspace": 0x2A, "delete": 0x2A,
        "tab": 0x2B,
        "space": 0x2C,
        "minus": 0x2D, "-": 0x2D,
        "equal": 0x2E, "equals": 0x2E, "=": 0x2E,
        "leftbracket": 0x2F, "[": 0x2F,
        "rightbracket": 0x30, "]": 0x30,
        "backslash": 0x31, "\\": 0x31,
        "semicolon": 0x33, ";": 0x33,
        "quote": 0x34, "'": 0x34,
        "grave": 0x35, "backtick": 0x35, "`": 0x35,
        "comma": 0x36, ",": 0x36,
        "period": 0x37, "dot": 0x37, ".": 0x37,
        "slash": 0x38, "/": 0x38,
        "capslock": 0x39, "caps_lock": 0x39,
        "f1": 0x3A, "f2": 0x3B, "f3": 0x3C, "f4": 0x3D, "f5": 0x3E, "f6": 0x3F,
        "f7": 0x40, "f8": 0x41, "f9": 0x42, "f10": 0x43, "f11": 0x44, "f12": 0x45,
        "home": 0x4A, "pageup": 0x4B, "page_up": 0x4B,
        "forwarddelete": 0x4C, "forward_delete": 0x4C,
        "end": 0x4D, "pagedown": 0x4E, "page_down": 0x4E,
        "right": 0x4F, "left": 0x50, "down": 0x51, "up": 0x52,
        "f13": 0x68, "f14": 0x69, "f15": 0x6A, "f16": 0x6B,
        "f17": 0x6C, "f18": 0x6D, "f19": 0x6E, "f20": 0x6F,
        "f21": 0x70, "f22": 0x71, "f23": 0x72, "f24": 0x73,
    ]

    /// Parses a human-readable shortcut specification such as `"right_option"`, `"return"`,
    /// `"escape"`, `"cmd+shift+space"`, or `"none"`.
    public static func parse(_ raw: String) -> HidShortcut? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty {
            return HidShortcut.none
        }
        let normalized = trimmed.lowercased()
        if normalized == "none" || normalized == "disabled" {
            return HidShortcut.none
        }

        let parts = normalized
            .split(separator: "+", omittingEmptySubsequences: false)
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines).replacingOccurrences(of: "-", with: "_") }

        var modifiers: UInt8 = 0
        var keycode: UInt8 = 0

        for part in parts {
            guard !part.isEmpty else { return nil }
            if let mod = modifierMap[part] {
                modifiers |= mod
            } else if let key = keycodeMap[part] {
                guard keycode == 0 else { return nil } // Only one primary non-modifier key per shortcut.
                keycode = key
            } else if part == "_" && trimmed.contains("-") {
                // Handle literal "-" key when passed as "-" or "cmd+-".
                guard keycode == 0 else { return nil }
                keycode = 0x2D
            } else {
                return nil
            }
        }

        if modifiers == 0 && keycode == 0 {
            return nil
        }
        return HidShortcut(modifiers: modifiers, keycode: keycode)
    }
}
