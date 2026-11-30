# USB Second Screen (USB 有线副屏)

[English](README.md) | 简体中文

通过一根 USB 数据线将 Android 平板变为 Windows 电脑的有线扩展显示器——全程走 USB，无需 Wi-Fi 或同一局域网。

## 架构

```
Windows 端                                                   Android 端
──────────                                                   ──────────
Virtual Display Driver (VDD 虚拟显示器)
  │
  ▼
DXGI Desktop Duplication 采集 (含 GPU 光标合成)
  │  ID3D11Texture2D (零拷贝)
  ▼
NVIDIA NVENC (H.265 / HEVC CBR, 低延迟 P1 预设)
  │
  ▼
TCP (127.0.0.1:27183 视频 / 27184 控制)
  └──── USB 数据线 (adb reverse 隧道) ────▶ MediaCodec 硬解 ──▶ SurfaceView (横屏全屏)
```

> **为什么用 ADB 隧道而不是 USB AOA？**
> Android 设备插入 Windows 后会自动绑定 MTP/WPD 驱动（实测 `WUDFWpdMtp`），导致 `WinUsb_Initialize` 返回 `ERROR_NOT_SUPPORTED (50)` 而无法使用 AOA。`adb reverse` 隧道直接在 USB 会话内转发本地 TCP，无需替换驱动，也不影响正常的 MTP 文件传输。历史 AOA/WinUSB 代码（`aoa_host.*`、`usb_transport.*`、`AoaConnection.kt`）仅作参考保留，**默认未启用**（`USS_USE_ADB_TRANSPORT=1`）。

## 能力矩阵

| 能力 | 状态 | 说明 |
|---|---|---|
| 有线扩展显示 (Windows → Android) | ✅ 支持 | 锁定横屏显示（`screenOrientation="landscape"`） |
| 硬件编解码 | ✅ 支持 | NVIDIA NVENC H.265/HEVC → Android MediaCodec 硬解 |
| 鼠标指针同帧合成 | ✅ 支持 | DXGI 采集阶段 GPU 合成光标，指针与画面零滞后 |
| 断线自动重连 | ✅ 支持 | 自动重建 `adb reverse` 隧道与协议握手 |
| 端到端延迟自观测 | ✅ 支持 | 心跳回显测 RTT + Android `VIDEO_STATS` 每 5 秒汇总上报 |
| 平板触摸输入 | ⚠️ 仅防御性保留 | 非核心使用场景，未做实机维护 |
| 音频转发 | ❌ 不支持 | — |
| 键盘 / 手写笔转发 | ❌ 不支持 | — |
| 竖屏 / 自动旋转 | ❌ 不支持 | 锁定横屏 |
| Intel QSV / AMD AMF | ❌ 不支持 | 目前仅支持 NVIDIA GPU (NVENC) |
| USB AOA 免调试模式 | ❌ 未启用 | 受限于 Windows MTP 驱动抢占 |

## 实测延迟

测试条件：**2800×2000 @ 60 fps**，H.265 40 Mbps CBR（RTX 4060 Laptop → OPPO Pad 3）：

| 分段 | 实测耗时 |
|---|---|
| PC 段（NVENC 编码 + TCP 发送） | 4–7 ms |
| 链路段（心跳回显 RTT / 2） | 3–7 ms |
| Android 解码段（MediaCodec 硬解 + Surface 渲染） | P50: 36–42 ms / P95: 54–63 ms |
| **端到端估计总延迟** | **P50: ~46–56 ms / P95: ~64–77 ms** |

实测对端解码输入队列深度为 0–1、累计丢帧 0；约 40 ms 的解码段耗时属于 MediaCodec 硬件解码 + Surface vsync 对齐的固有成本。

## 前置条件

- **Windows 10/11 (x64)**，配备支持 NVENC 的 **NVIDIA 显卡**
- **[Virtual-Display-Driver (VDD)](https://github.com/VirtualDrivers/Virtual-Display-Driver)**（MIT 许可，需单独安装；本仓库不分发驱动二进制）
- **Android 8.0+ (API 26+)** 平板，支持 H.265 硬解并开启 **USB 调试**
- **ADB (`adb.exe`)**：来自 [Android SDK Platform Tools](https://developer.android.com/tools/releases/platform-tools)

## 快速开始

1. **安装并启用虚拟显示器 (VDD)**
   从 [VDD 官方仓库](https://github.com/VirtualDrivers/Virtual-Display-Driver) 下载安装。确保设备管理器 →「显示适配器」中 Virtual Display Driver 已启用，并在 Windows 显示设置中设为**「扩展这些显示器」**。
   *（建议：将虚拟屏分辨率设为平板物理分辨率，如 `2800x2000`，以消除画面缩放与拉伸。）*

2. **平板开启 USB 调试并安装 App**
   - 平板端：**设置 → 关于本机 → 连续点击「版本号」7 次** → **开发者选项 → 开启「USB 调试」**。
   - 用数据线连接电脑，在平板弹窗中勾选始终允许并点击**「允许」**。
   - 安装 APK（`adb install -r app-debug.apk`）。
   - 在平板电池/应用管理中允许 **USB Second Screen** 后台运行与自启动，防止系统速冻杀后台。

3. **一键启动**
   ```powershell
   .\tools\start.ps1
   ```
   常用参数：
   ```powershell
   .\tools\start.ps1 -Fps 60 -Bitrate 40m -Width 2800 -Height 2000
   .\tools\start.ps1 -NoCursor          # 关闭鼠标指针合成
   .\tools\start.ps1 -MonitorName DISPLAY18
   ```
   停止服务：
   ```powershell
   .\tools\stop.ps1
   ```

## 从源码构建

### Windows 端 (`uss_app.exe`)

需要 CMake 3.20+ 与 C++17 工具链（MSVC 或 MinGW-w64 x64）。仓库已内置 NVENC 头文件（`third_party/nvenc12`），无需额外下载 NVIDIA Video Codec SDK。

```powershell
cmake -B windows/build -S windows
cmake --build windows/build --config Release
# 产物: windows/build/bin/uss_app.exe
```

### Android 端 (`app-debug.apk`)

需要 Android SDK 与 **JDK 17 或 JDK 21**（不支持 JDK 25，Gradle 内嵌 Kotlin 编译器会报错）。

```powershell
cd android
.\gradlew.bat assembleDebug --console-plain "-Dorg.gradle.java.home=C:\path\to\jdk-21"
# 产物: android/app/build/outputs/apk/debug/app-debug.apk
```

## 依赖与开源许可

| 组件 | 许可证 | 用途 |
|---|---|---|
| [Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) | MIT | 外部虚拟显示器驱动（不随仓库分发） |
| [nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) | MIT | 内置 NVENC 头文件（`third_party/nvenc12`） |
| Windows SDK | — | D3D11、DXGI、D3DCompiler、Winsock2（未启用的 AOA 参考代码还链接了 WinUSB/SetupAPI） |

## 常见问题 (FAQ)

- **端口占用 / bind 失败 (`127.0.0.1:27183` / `27184`)**：
  先运行 `.\tools\stop.ps1` 清理残留的 `uss_app.exe` 进程和 `adb reverse` 规则，再重试。
- **一直卡在「连接中」/ 超时**：
  执行 `adb reverse --list` 确认输出包含 `tcp:27183` 与 `tcp:27184`；确保 PC 端 `uss_app.exe` 已启动监听后再拉起平板 App。
- **`adb devices` 显示 `unauthorized` 或超时僵死**：
  - `unauthorized`：解锁平板并点击「允许 USB 调试」。
  - `adb` 无响应/超时：通常是 Windows 下 `%TEMP%\adb.log` 损坏导致 daemon 无法启动。结束所有 `adb.exe` 进程、删除 `%TEMP%\adb.log` 后重新 `adb start-server`（`start.ps1` 已自动处理）。
- **NVENC 初始化报错误码 `14` 或 `15` (`NV_ENC_ERR_INVALID_VERSION`)**：
  NVENC 头文件 API 版本（`NVENCAPI_MAJOR_VERSION`）不能高于当前显卡驱动支持的版本。内置 `third_party/nvenc12` 对应 SDK 12.x（实测兼容驱动 566.36+）。如遇版本不匹配请升级显卡驱动，或通过 `-DUSS_NVENC_SDK_DIR` 指定对应版本的 SDK。
- **启动即报错退出或黑屏（HDR 相关）**：
  Windows 开启 HDR 后桌面纹理为 `R16G16B16A16_FLOAT`，而当前采集/NVENC 管线固定要求 `B8G8R8A8_UNORM`。请在 **Windows 设置 → 系统 → 显示** 中关闭虚拟屏的 HDR。
