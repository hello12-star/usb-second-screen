# USB Second Screen (USB 有线副屏)

[English](README.md) | 简体中文

通过一根 USB 数据线将 Android 平板变为 Windows 电脑的有线扩展显示器——全程只走 USB 数据线，无需 Wi-Fi、无需在同一局域网，支持高刷（实测 90 fps）、同帧鼠标指针合成、动态码率/帧率调节。

---

## 一、运行条件（开始前请确认）

| 项目 | 要求 | 说明 |
|---|---|---|
| **Windows 电脑** | Windows 10 / 11 (x64) | 需要管理员权限安装一次虚拟显示器驱动 |
| **电脑显卡** | **NVIDIA 独立显卡** (GTX 10 系列及以上) | 目前仅支持 NVIDIA NVENC 硬件编码 |
| **Android 平板** | Android 8.0+ (API 26+)，支持 H.265 硬解 | 绝大多数主流平板均支持 |
| **USB 线材** | **支持数据传输的 USB 线**（推荐 USB 3.0+） | 仅充电线无法识别设备；建议直插电脑主板/机身接口 |
| **ADB 工具** | `adb.exe` | 来自 [Android SDK Platform Tools](https://developer.android.com/tools/releases/platform-tools)（解压即用） |

---

## 二、普通用户快速上手（无需编译，4 步搞定）

> 从本仓库右侧 **[Releases](https://github.com/hello12-star/usb-second-screen/releases)** 下载最新压缩包 `usb-second-screen-v*.zip` 并解压到任意英文路径（例如 `D:\usb-second-screen`）。

### 第 1 步：安装并配置虚拟显示器 (VDD)

Windows 本身不会凭空多出一块屏幕，需要安装开源虚拟显示器驱动：

1. 前往 **[Virtual-Display-Driver (VDD)](https://github.com/VirtualDrivers/Virtual-Display-Driver)** 官方 Releases 下载并安装驱动。
2. 安装后打开 **设备管理器**（`Win + X` → 设备管理器）→ 展开 **「显示适配器」**，确认 **Virtual Display Driver** 已启用（没有感叹号或向下箭头）。
3. **设为扩展模式（关键）**：右键桌面 → **显示设置** → 选中多出来的第 2 块屏幕 → 多显示器下拉选择 **「扩展这些显示器」**。
4. **匹配平板分辨率（消除黑边或拉伸）**：在显示设置中将虚拟屏分辨率设为平板物理分辨率（如 `2800×2000` 或 `2560×1600`）。
   - *进阶（启用 90 Hz / 120 Hz 高刷）*：编辑 `C:\VirtualDisplayDriver\vdd_settings.xml`，添加 `<resolution><width>2800</width><height>2000</height><refresh_rate>90</refresh_rate></resolution>`，在设备管理器禁用再启用 VDD 驱动，随后在「高级显示设置」中选择 90 Hz。

### 第 2 步：平板开启 USB 调试并安装 App

1. **开启 USB 调试**：
   - 平板进入 **设置 → 关于本机（版本信息）** → 连续点击 **「版本号」7 次** 开启开发者模式。
   - 返回 **设置 → 系统 → 开发者选项** → 打开 **「USB 调试」**。
2. **授权电脑**：用 USB 数据线连接平板和电脑，平板弹出「是否允许 USB 调试？」时，勾选 **「始终允许」** 并点击 **「允许」**。
3. **关闭后台限制（重要）**：在平板 **设置 → 电池 / 应用管理 → USB Second Screen** 中开启 **允许后台运行 / 自启动**，防止系统几分钟后自动杀掉投屏服务。
4. **安装 APK**：
   - 将压缩包里的 `USBSecondScreen-debug.apk` 传到平板点击安装；
   - 或在电脑命令行直接让脚本自动安装（见第 3 步 `-ApkPath` 参数）。

### 第 3 步：一键启动投屏

在解压目录打开 PowerShell 运行：

```powershell
# 首次运行（未安装时自动装 APK；帧率自动跟随虚拟屏刷新率, 40 Mbps）
.\tools\start.ps1 -ApkPath .\USBSecondScreen-debug.apk

# 日常启动（帧率跟随虚拟屏, 40 Mbps, 保持当前虚拟屏分辨率）
.\tools\start.ps1
```

看到 `=== 启动成功 ===` 且平板显示出扩展桌面即成功！

#### 常用启动参数

| 参数 | 默认值 | 说明 |
|---|---|---|
| `-Fps` | `0`（跟随虚拟屏） | 目标帧率；`0` = 使用虚拟屏当前刷新率（如 `-Fps 60` / `-Fps 90` / `-Fps 120`） |
| `-Bitrate` | `40m` | 目标初始码率（支持 `20m`、`40m`、`60m` 等） |
| `-Width` / `-Height` | `0`（不修改） | 显式切换虚拟屏分辨率，例如 `-Width 2800 -Height 2000` |
| `-NoCursor` | 关闭 | 禁用光标合成（仅画面传输） |
| `-MonitorName` | 自动识别副屏 | 显式指定虚拟屏，例如 `-MonitorName DISPLAY18` |
| `-Serial` | 自动选首台 | 多台 Android 设备连接时指定序列号 |
| `-ApkPath` | 空 | 平板未装 App 时自动通过 `adb install -r` 安装 |
| `-AdbPath` | 自动搜索 | 显式指定 `adb.exe` 路径 |

### 第 4 步：日常使用与停止

- **把窗口移到平板**：鼠标直接把窗口拖过屏幕边缘即可，或选中窗口按快捷键 **`Win + Shift + ← / →`** 一键跨屏移动。
- **平板端实时设置**：点击屏幕右上角半透明 **「设置」** 按钮（或未连接时底部状态栏的「设置」），可查看实时分辨率/fps/编码/解码延迟，并动态切换 **目标码率（10–80 Mbps）**、**请求刷新关键帧 (IDR)** 或断开。弹窗会同时显示 **目标码率** 与 **当前生效码率**——链路或解码受限时，生效值会被 PC 端自适应下调。帧率在 PC 端通过 `-Fps` 配置，始终与虚拟屏实际刷新率一致。
- **停止投屏**：
  ```powershell
  .\tools\stop.ps1
  ```
  *(也可在系统托盘/命令行结束，建议用 `stop.ps1` 一并清理 `adb reverse` 端口映射。)*

---

## 三、技术架构与实测性能

```
Windows 端                                                   Android 端
──────────                                                   ──────────
Virtual Display Driver (VDD 虚拟显示器)
  │
  ▼
DXGI Desktop Duplication 采集 (Per-Monitor V2 DPI + GPU 光标合成)
  │  ID3D11Texture2D (零拷贝)
  ▼
NVIDIA NVENC (H.265 / HEVC CBR, 低延迟 P1 预设)
  │
  ▼
TCP (127.0.0.1:27183 视频 / 27184 控制)
  └──── USB 数据线 (adb reverse 隧道) ────▶ MediaCodec 硬解 ──▶ SurfaceView (横屏全屏)
```

> **为什么用 ADB 隧道而不是 USB AOA？**
> Android 设备插入 Windows 后会自动绑定 MTP/WPD 驱动（实测 `WUDFWpdMtp`），导致 `WinUsb_Initialize` 返回 `ERROR_NOT_SUPPORTED (50)`。`adb reverse` 隧道直接在 USB 会话内转发本地 TCP，无需替换驱动，也不影响正常 MTP 传文件。历史 AOA 参考代码保留在仓库中但默认未启用。

### 实测延迟（2800×2000 @ 60 fps, H.265 40 Mbps CBR, RTX 4060 Laptop → OPPO Pad 3）

| 分段 | 实测耗时 |
|---|---|
| PC 段（NVENC 编码 + TCP 发送） | 4–7 ms |
| 链路段（心跳回显 RTT / 2） | 3–7 ms |
| Android 解码段（MediaCodec 硬解 + Surface 渲染） | P50: 36–42 ms / P95: 54–63 ms |
| **端到端估计总延迟** | **P50: ~46–56 ms / P95: ~64–77 ms** |

### 能力矩阵

| 能力 | 状态 | 说明 |
|---|---|---|
| 有线扩展显示 (Windows → Android) | ✅ 支持 | 锁定横屏显示 |
| 硬件编解码 | ✅ 支持 | NVIDIA NVENC H.265/HEVC → Android MediaCodec |
| 鼠标指针同帧合成 | ✅ 支持 | Per-Monitor V2 DPI 对齐，拖动/跨屏无残留，反色光标白心黑边 |
| 自适应码率与端到端延迟观测 | ✅ 支持 | 基于 `VIDEO_STATS` 与心跳 RTT 回显自动调节 |
| 平板端实时设置面板 | ✅ 支持 | 查看流信息、目标码率与当前生效码率（10–80 Mbps）、IDR 刷新、断开（Hz 在 PC 端配置） |
| 断线自动重连 & 多设备指定 | ✅ 支持 | 自动重建隧道与握手；支持 `-Serial` |
| 音频 / 键盘 / 手写笔转发 | ❌ 不支持 | — |
| 竖屏 / 自动旋转 / Intel QSV / AMD AMF | ❌ 不支持 | — |

---

## 四、从源码构建（开发者）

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
.\gradlew.bat assembleDebug --console=plain "-Dorg.gradle.java.home=C:\path\to\jdk-21"
# 产物: android/app/build/outputs/apk/debug/app-debug.apk
```

---

## 五、常见问题 (FAQ)

- **提示「未找到虚拟显示器 (副屏)」**：
  检查设备管理器 → 显示适配器中 Virtual Display Driver 是否被禁用；或用 `-MonitorName DISPLAYx` 显式指定。
- **端口占用 / bind 失败 (`127.0.0.1:27183` / `27184`)**：
  先运行 `.\tools\stop.ps1` 清理残留进程和 `adb reverse` 规则，再重试。
- **一直卡在「连接中」/ 超时**：
  执行 `adb reverse --list` 确认输出包含 `tcp:27183` 与 `tcp:27184`；确保平板未开启省电杀后台。
- **`adb devices` 显示 `unauthorized` 或超时僵死**：
  - `unauthorized`：解锁平板并点击「允许 USB 调试」。
  - `adb` 无响应/超时：通常是 Windows 下 `%TEMP%\adb.log` 损坏导致 daemon 无法启动，`start.ps1` 已自动执行清理 `adb.exe` + 删除日志 + 重启。
- **NVENC 初始化报错误码 `14` 或 `15` (`NV_ENC_ERR_INVALID_VERSION`)**：
  `third_party/nvenc12` 对应 SDK 12.x（实测兼容驱动 566.36+）。如遇版本不匹配请升级 NVIDIA 显卡驱动，或编译时传入 `-DUSS_NVENC_SDK_DIR`。
- **启动即报错退出或黑屏（HDR 相关）**：
  目前管线要求 `B8G8R8A8_UNORM`，请在 **Windows 设置 → 系统 → 显示** 中关闭虚拟屏的 HDR。

---

## 依赖与开源许可

| 组件 | 许可证 | 用途 |
|---|---|---|
| [Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) | MIT | 外部虚拟显示器驱动（不随仓库分发） |
| [nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) | MIT | 内置 NVENC 头文件（`third_party/nvenc12`） |
| Windows SDK | — | D3D11、DXGI、D3DCompiler、Winsock2（参考实现还链接了 WinUSB/SetupAPI） |
