# StickS3 Mic

将 **M5Stack StickS3** 变成 macOS 的**原生蓝牙键盘（BLE HID）+ 无线 Opus 麦克风**，专为外部语音输入法（如微信输入法 WeType、macOS 原生听写、Superwhisper 等）打造。

Turn an **M5Stack StickS3** into a **native Bluetooth HID Keyboard + wireless Opus microphone** for macOS — purpose-built for external voice input methods (WeType, macOS Dictation, Superwhisper, etc.).

---

## 核心特点 / Highlights

- **零辅助功能权限（Zero Accessibility Permissions）**
  StickS3 通过标准蓝牙 **BLE HID（HOGP `0x1812`）** 直接向 macOS 发送硬件按键（如 `Right Option`、`Return`、`Escape`），macOS 伴侣程序不需要「辅助功能」「输入监控」「屏幕录制」或任何私有系统权限——仅需「蓝牙」权限。
- **原生虚拟麦克风链路（Opus → CoreAudio → BlackHole 2ch）**
  固件采集 ES8311 麦克风（16 kHz / 60 ms 单声道 Opus）经 BLE 传至 macOS，伴侣 App 实时解码为 48 kHz Float32 PCM 并直接注入 `BlackHole 2ch`，**不改变系统默认扬声器**，录音结束后自动停止音频引擎，不阻止 Mac 休眠。
- **固件原生听写状态机（On-Device Dictation Controls）**
  - 正面大键：单击开始/停止录音（支持 `click_to_talk` / `hold_to_talk` × `tap` / `hold` / `double_tap`），内置尾部缓冲 `stop_delay_ms` 防止切掉尾音。
  - **阶梯自动回车（Duration-Tiered Auto-Enter）**：说完自动根据说话时长等待不同时间再发回车（默认 `5:1000,15:1800,*:3000`）。
  - 侧面键：单击发送 `Return`（手动回车并取消待发自动回车）；双击中断并发送 `Escape`；长按 3 秒清除配对并重新进入配对模式。
- **真息屏省电 + 延长待机（True LCD Screen-Off & Extended Idle Sleep）**
  开启 **Keep Screen Off** 后，真正关闭 ST7789 背光 PWM、关闭面板显示、进入 LCD Sleep 并挂起 LVGL 刷新任务；同时已连接待机深睡自动延长至 **1 小时**（亮屏默认 5 分钟），并可通过配置自定义。
- **极简架构（Minimal Footprint）**
  仅支持 M5Stack StickS3，无云端 ASR、无 IMU 手势、无猫动画素材；macOS App 仅依赖 1 个 Swift 包（`TOMLKit`）。

---

## 工作原理 / Architecture

```text
M5Stack StickS3 (ESP32-S3, ES8311 Mic, ST7789 LCD)
 ├── BLE HID Keyboard (HOGP 0x1812) ──► macOS 原生蓝牙键盘驱动 ──► 触发微信输入法 / 回车 / 取消（无需辅助功能）
 ├── BLE Battery Service (0x180F)   ──► macOS 系统原生电量显示
 └── Custom BLE Audio & Control     ──► StickS3Mic.app (菜单栏桥接) ──► BlackHole 2ch (虚拟麦克风输入)
```

---

## 快速开始 / Quick Start

### 1. 安装虚拟声卡 / Install BlackHole 2ch

```bash
brew install --cask blackhole-2ch
```

安装后在 **系统设置 → 声音 → 输入**（或在你的语音输入法设置中）将麦克风设为 **`BlackHole 2ch`**（系统「输出」仍保持你原来的扬声器/耳机不变）。

### 2. 烧录 StickS3 固件 / Flash StickS3 Firmware

需要 ESP-IDF（推荐 v5.4+ / v6.x，支持 `esp32s3`）。插上 M5Stack StickS3 的 USB-C 线后运行：

```bash
./scripts/flash-sticks3.sh
# 或指定串口并打开日志监视：
./scripts/flash-sticks3.sh -p /dev/cu.usbmodemXXXX -m
```

### 3. 在 macOS 蓝牙中配对 / Pair in macOS Bluetooth Settings

1. 首次烧录后 StickS3 会自动进入配对模式，屏幕显示 `StickS3-Mic-XXXX`（如需重新配对，长按侧面键 **3 秒**）。
2. 打开 **系统设置 → 蓝牙**，连接 **`StickS3-Mic-XXXX`**。
3. 配对完成后，macOS 会直接将其识别为原生蓝牙键盘并显示电量。

### 4. 构建并启动 macOS 菜单栏桥接 App / Build & Run macOS App

需要 macOS 13+ 和 Xcode Command Line Tools：

```bash
./scripts/build-macos.sh --install
open /Applications/StickS3Mic.app
```

首次启动时允许「蓝牙」权限即可（**不需要**授予辅助功能权限）。

---

## 按键说明（默认适配微信输入法 WeType） / Default Controls

| 操作 / Action | 行为 / Behavior |
|---|---|
| 正面大键单击 / Front button click | 开始 / 停止无线录音，并由 StickS3 直接发送 `Right Option`（HID） |
| 侧面键单击 / Side button click | 发送 `Return`（HID），同时取消待执行的自动回车 |
| 侧面键双击 / Side button double-click | 中止录音并发送 `Escape`（HID） |
| 侧面键长按 3 秒 / Side button hold 3s | 清除已保存的 BLE 绑定并重新开启 90 秒配对模式 |
| 休眠唤醒 / Wake from deep sleep | 按正面大键唤醒，自动回连 macOS |

---

## 配置文件 / Configuration

配置文件位于 `~/Library/Application Support/StickS3Mic/config.toml`（首次启动自动生成，也可从菜单栏点击 **Open Config File** 打开，修改后点 **Reload Config** 立即同步至 StickS3 并持久化到设备 NVS）。

完整示例见 [config.example.toml](config.example.toml)。常用快捷键写法：

- 单修饰键：`right_option`、`left_option`、`right_command`、`left_control`
- 功能键：`return`、`escape`、`space`、`tab`、`f1`–`f24`
- 组合键：`cmd+shift+space`、`ctrl+alt+v`
- 禁用：`none`

---

## 开发与测试 / Development & Testing

```bash
# 运行 macOS 单元测试 / Run macOS unit tests
cd macos && swift test

# 仅编译 StickS3 固件 / Build firmware only
cd firmware && idf.py set-target esp32s3 && idf.py build
```

---

## 致谢与许可 / Credits & License

本项目基于 [78/voicestick](https://github.com/78/voicestick)（MIT License, Copyright © 2026 Terrence）的 M5Stack StickS3 板级支持与 Opus/BlackHole 思路重构精简而成，剥离了云端 ASR、多板卡适配、运动手势与 CGEvent 辅助功能注入，改用原生 BLE HID 键盘 + 真息屏省电架构。

Licensed under the [MIT License](LICENSE).
