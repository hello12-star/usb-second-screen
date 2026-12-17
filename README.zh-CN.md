# USB Second Screen (USB 有线副屏)

[English](README.md) | 简体中文

通过一根 USB 数据线将 Android 平板变为 Windows 电脑的有线扩展显示器——全程只走 USB 数据线，无需 Wi-Fi、无需在同一局域网，2800×2000@60fps 实测零丢帧，支持触摸回传、同帧鼠标指针合成、动态码率调节。

**v0.4 新增图形控制面板**：双击 `UssControlPanel.exe` 即可完成环境检测、分辨率切换、编码器选择与一键投屏，无需命令行。

---

## 一、运行条件（开始前请确认）

| 项目 | 要求 | 说明 |
|---|---|---|
| **Windows 电脑** | Windows 10 / 11 (x64) | 需要管理员权限安装一次虚拟显示器驱动 |
| **电脑显卡** | NVIDIA 独立显卡（GTX 10 系列及以上）**或** Intel 核显（纯核显输出模式） | NVENC + Intel oneVPL 双编码后端；**AMD 不支持** |
| **Android 平板** | Android 8.0+ (API 26+)，支持 H.265 硬解 | 大多数主流平板均支持；H.265 不可用时自动降级 H.264 |
| **USB 线材** | **支持数据传输的 USB 线**（推荐 USB 3.0+） | 仅充电线无法识别设备；建议直插电脑主板/机身接口 |
| **ADB 工具** | `adb.exe` | 来自 [Android SDK Platform Tools](https://developer.android.com/tools/releases/platform-tools)（解压后放到 `UssControlPanel.exe` 同目录旁；控制面板会自动查找，详见《安装与配置指南》） |

### 编码器选择说明

| 显卡场景 | 推荐设置 |
|---|---|
| NVIDIA 独显（含双卡笔记本混合输出） | 「自动」或「独显 NVIDIA」 |
| 纯核显笔记本 / 双卡切换到「集显输出」 | 「核显 Intel」（需较新的 Intel 驱动） |
| 双卡机器强制选核显 | 不可用（画面在 N 卡上，跨卡拷贝未实现），控制面板会给出指引 |
| AMD 显卡 | 不支持 |

---

## 二、普通用户快速上手（图形界面，推荐）

> 从本仓库右侧 **[Releases](https://github.com/hello12-star/usb-second-screen/releases)** 下载最新压缩包 `usb-second-screen-v*.zip` 并解压到任意英文路径。

### 第 1 步：安装虚拟显示器 (VDD)

> 控制面板不自动下载/安装驱动。完整图文指引见压缩包里的 **`安装与配置指南.txt`**。

1. 到 [VDD 官方 Releases](https://github.com/VirtualDrivers/Virtual-Display-Driver/releases) 下载最新 `VirtualDisplayDriver-x64.Driver.Only.zip`（选 x64，不要选 ARM64）。
2. 解压到非系统盘目录（如 `D:\VirtualDisplayDriver`），找到 `.inf` 文件 → 右键 → **安装**，UAC 点「是」。
3. 在 **显示设置** 中把虚拟屏设为 **「扩展这些显示器」**，并关闭其 HDR。
   - *进阶（90/120 Hz 高刷）*：编辑 `C:\VirtualDisplayDriver\vdd_settings.xml` 添加对应分辨率与刷新率，设备管理器禁用再启用 VDD 驱动。

### 第 2 步：安装 ADB + 平板开启 USB 调试并安装 App

1. **安装 ADB**：到 [Android SDK Platform Tools](https://developer.android.com/tools/releases/platform-tools) 下载 platform-tools（或直链 `https://dl.google.com/android/repository/platform-tools-latest-windows.zip`），解压后把 `platform-tools` 文件夹放到 `UssControlPanel.exe` 同目录旁。
2. **开启 USB 调试**：设置 → 关于本机 → 连点「版本号」7 次 → 开发者选项 → 打开「USB 调试」。
3. **授权电脑**：USB 线连接后，平板弹窗勾选「始终允许」并点「允许」。
4. **关闭后台限制**：设置 → 电池 / 应用管理 → USB Second Screen → 允许后台运行 / 自启动。
5. **安装 APK**：把压缩包里的 `USBSecondScreen.apk` 传到平板安装（或首次投屏时按第 3 步自动安装）。

装好后双击 **`UssControlPanel.exe`**（首次运行若弹 SmartScreen：先运行解压目录里的 `unblock-files.ps1`；仍弹就点「更多信息」→「仍要运行」），确认三个状态灯全绿。

### 第 3 步：一键投屏

在控制面板中：

1. 确认三个状态灯（虚拟显示器 / 平板 / 编码器）全绿；
2. 参数区选择显示器与分辨率（**「填充屏幕」** = 自动切到平板物理分辨率，画面无黑边）、编码器、码率（高分辨率建议 40m 起步）；
3. 点 **「启动投屏」**——分辨率切换会弹一次 UAC 确认，之后画面自动出现在平板上。
4. 停止：点「停止」，或平板端设置面板选「断开连接」。

### 第 4 步：平板端设置

投屏中点击屏幕右上角「设置」按钮：查看流信息、开关实时帧率角标、应急「请求刷新画面」、断开连接。

> 可选：想从桌面一键启动，可在解压目录运行 `powershell -ExecutionPolicy Bypass -File .\install-shortcuts.ps1` 创建桌面快捷方式。

---

## 三、命令行入口（调试用）

`tools/start.ps1` 保留为调试入口（GUI 已覆盖其全部功能）：

```powershell
.\tools\start.ps1 -ApkPath .\USBSecondScreen.apk   # 首次（自动装 APK）
.\tools\start.ps1                                   # 日常启动
.\tools\stop.ps1                                    # 停止并清理
```

常用参数：`-Fps 0`（跟随虚拟屏刷新率）、`-Bitrate 40m`、`-Width/-Height`（切分辨率）、`-Serial`（多设备指定）、`-MonitorName`（显式指定虚拟屏）。完整参数见 `tools/start.ps1` 头部注释。

---

## 四、技术架构与实测性能

```
Windows 端                                                   Android 端
──────────                                                   ──────────
Virtual Display Driver (VDD 虚拟显示器)
  │
  ▼
DXGI Desktop Duplication 采集 (GPU 光标合成)
  │  ID3D11Texture2D (零拷贝)
  ▼
编码后端: NVIDIA NVENC / Intel oneVPL (H.265 CBR, 低延迟)
  │         (H.265 不可用自动降级 H.264)
  ▼
TCP (127.0.0.1:27183 视频 / 27184 控制)
  └──── USB 数据线 (adb reverse 隧道) ────▶ MediaCodec 硬解 ──▶ SurfaceView (横屏全屏)
```

### 实测延迟（RTX 4060 Laptop → OPPO Pad 3, 2800×2000 @ 60 fps, H.265 40 Mbps CBR）

| 分段 | 实测耗时 |
|---|---|
| PC 段（NVENC 编码 + TCP 发送） | 4–7 ms |
| 链路段（心跳回显 RTT / 2） | 3–7 ms |
| Android 解码段（MediaCodec 硬解 + Surface 渲染） | P50: 36–42 ms / P95: 54–63 ms |
| **端到端估计总延迟** | **P50: ~46–56 ms / P95: ~64–77 ms** |

Intel 核显（oneVPL，纯核显输出模式）端到端 P50 ~61 ms，与 NVENC 基线处于同一量级。

### 能力矩阵

| 能力 | 状态 | 说明 |
|---|---|---|
| 有线扩展显示 (Windows → Android) | ✅ 支持 | 锁定横屏显示 |
| 图形控制面板 | ✅ 支持 | 环境预检 / 分辨率切换 / 编码器选择 / 一键投屏 |
| 硬件编解码 | ✅ 支持 | NVENC + Intel oneVPL 双后端，H.265 → H.264 自动降级 |
| 鼠标指针同帧合成 | ✅ 支持 | 拖动/跨屏无残留 |
| 画面填充模式 | ✅ 支持 | PC 端下发 FILL（铺满，GUI 固定）；FIT（letterbox）仅 `--fill-mode fit` 调试参数 |
| 自适应码率与延迟观测 | ✅ 支持 | 基于 VIDEO_STATS 与心跳 RTT 自动调节 |
| 不兼容设备提示 | ✅ 支持 | 解码失败分类提示 + 一键复制诊断信息 |
| 平板端实时设置 | ✅ 支持 | 流信息 / 帧率角标 / IDR 刷新 / 断开 |
| 触摸回传（平板 → PC） | ✅ 支持 | 单点触摸映射为鼠标事件；手写笔/多点/键盘 ❌ 不支持 |
| 音频转发 | ❌ 不支持 | — |
| 竖屏 / 自动旋转 / AMD | ❌ 不支持 | — |

---

## 五、从源码构建（开发者）

### Windows 端 (`uss_app.exe`)

需要 CMake 3.20+ 与 C++17 工具链（MSVC 或 MinGW-w64 x64）。仓库已内置 NVENC 头文件与 oneVPL API 头（`third_party/`）。

```powershell
cmake -B windows/build -S windows
cmake --build windows/build --config Release
# 产物: windows/build/bin/uss_app.exe
```

### 控制面板 (`UssControlPanel.exe`)

零依赖构建（系统自带 .NET Framework 4.8 csc 直编，无 VS 要求）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows\ControlPanel\build.ps1
# 产物: windows/ControlPanel/out/UssControlPanel.exe + UssModeSet.ps1
```

### Android 端

需要 Android SDK 与 **JDK 17 或 JDK 21**。Release 签名经 `KEYSTORE_FILE/KEYSTORE_PASS` 环境变量注入（keystore 不进仓库）：

```powershell
cd android
.\gradlew.bat assembleDebug   # 调试 APK
# release: 先设置 KEYSTORE_* 环境变量, 再 .\gradlew.bat assembleRelease
```

### 开发者工具（`tools/`）

调试/测量用脚本与探针（发布包只带 `start.ps1`/`stop.ps1`）：

| 脚本 | 用途 |
|---|---|
| `start.ps1` / `stop.ps1` | 命令行一键启动 / 停止（GUI 已覆盖全部功能） |
| `install-shortcuts.ps1` | 创建桌面/开始菜单快捷方式 |
| `unblock-files.ps1` | 去除下载标记（SmartScreen 提示时用） |
| `fps_test_window.ps1` | 在虚拟屏上开一个动态重绘窗口（测帧率用） |
| `ibeam_test.ps1` | 文本光标 (I-beam) 渲染验证窗口 |
| `dxgi_probe.cpp` | DXGI 采集链路探针 |
| `uss_bench.cpp` | 采集/编码压测台 |

---

## 六、常见问题 (FAQ)

- **双击 `UssControlPanel.exe` 弹「Windows 已保护你的电脑」(SmartScreen)**：
  程序未做代码签名（个人项目）。
  - 先试：解压目录里右键 `unblock-files.ps1` → **使用 PowerShell 运行**（或命令行 `powershell -ExecutionPolicy Bypass -File .\unblock-files.ps1`）——它去掉「来自下载」标记，可消除从 zip 解压带标记触发的提示；
  - 仍弹出：点 **「更多信息」→「仍要运行」**；校验来源请认准本仓库官方 Releases 页，并可用 Release 附带的 **`SHA256SUMS.txt`** 校验下载的 zip（PowerShell：`Get-FileHash .\usb-second-screen-vX.Y.Z.zip -Algorithm SHA256`）。
- **提示「未找到虚拟显示器 (副屏)」**：
  按《安装与配置指南》第 1 步安装 VDD；或设备管理器 → 显示适配器检查 VDD 是否被禁用。
- **分辨率切换弹 UAC**：正常行为。VDD 26.12.x + Win11 25H2 下模式切换需要管理员权限，每次实际切换分辨率弹一次；同分辨率不弹。
- **编码器状态灯红色**：
  - 「NVENC 不可用」→ 更新 NVIDIA 驱动；
  - 双卡机器 + 核显 → 看弹窗指引（更新 N 卡驱动或切「集显输出」模式）；
  - **AMD 显卡不支持，无可用编码后端**。
- **平板黑屏 / 提示「暂未兼容此设备」**：
  平板缺少可用的视频硬解码器（H.265/H.264 均不可用）。弹窗内可一键复制诊断信息，连同设备型号发至反馈邮箱 **3155662422@qq.com**。
- **端口占用 / bind 失败 (`127.0.0.1:27183`/`27184`)**：
  运行 `.\tools\stop.ps1` 清理残留，再重试。
- **一直卡在「连接中」/ 超时**：
  执行 `adb reverse --list` 确认含 `tcp:27183` 与 `tcp:27184`；确保平板未开启省电杀后台。
- **`adb` 无响应/超时僵死**：
  任务管理器结束 `adb.exe`、删除 `%TEMP%\adb.log`，再重试（GUI 重新检测会自动重启 daemon）。
- **启动即报错或黑屏（HDR 相关）**：
  管线要求 `B8G8R8A8_UNORM`，请在显示设置中关闭虚拟屏的 HDR。

---

## 反馈

问题与建议请发邮件至 **3155662422@qq.com**（附控制面板「运行日志」或平板端诊断信息）。

## 依赖与开源许可

| 组件 | 许可证 | 用途 |
|---|---|---|
| [Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) | MIT | 外部虚拟显示器驱动（不随仓库分发，按《安装与配置指南》手动安装） |
| [nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) | MIT | 内置 NVENC 头文件（`third_party/nvenc12`） |
| [oneVPL API headers](https://github.com/oneapi-src/oneVPL) | MIT | 内置 Intel oneVPL 头文件（`third_party/onevpl`） |
| Windows SDK | — | D3D11、DXGI、MF、Winsock2 |
