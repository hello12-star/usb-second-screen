# AGENT-SETUP — USB Second Screen 环境配置指导（给 Agent 读）

> 面向：阅读本仓库的 AI Agent。
> 目标：在**不修改用户系统、不替用户安装**的前提下，检查本机/平板环境，并**准确告诉用户还缺什么、按什么顺序配、每一步怎么验证**。
> 人读版：`docs/安装与配置指南.txt`；项目背景：`README.zh-CN.md`。

---

## 0. 先记住这几条硬规则

1. **控制面板不会下载/安装任何东西**：`UssControlPanel.exe` 只做检测、启动、切分辨率。VDD 驱动、ADB、APK 都需要用户事先装好。不要告诉用户「点某个按钮自动安装」——该功能已移除（2026-12-16）。
2. **ADB 是必需依赖，不是可选**：传输层是 `adb reverse` 隧道（`windows/transport/adb_bridge.cpp`）。没有 adb 就无法连接平板。
3. **VDD 是必需依赖**：没有虚拟显示器就没有副屏采集目标。
4. **项目不支持 AMD 显卡**（后端只有 NVIDIA NVENC 与 Intel oneVPL）。检测到 AMD 且无 NVENC/Intel 时，直接告知不支持，不要试图改后端。
5. **不要硬编码显示器名**（`\\.\DISPLAY17` 之类随驱动重载会变）；需要显示器时用枚举。
6. **协议/端口**：视频 `127.0.0.1:27183`，控制 `127.0.0.1:27184`，经 `adb reverse` 转发。

---

## 1. 环境检查清单（按顺序，逐项给用户结论）

Agent 应按下面顺序检查，并在回答里**逐项标注 ✅/❌/⚠️ + 用户下一步动作**。

### 1.1 Windows 电脑
| 检查 | 怎么查 | 通过标准 | 不通过时告诉用户 |
|---|---|---|---|
| 系统 | Windows 10/11 x64 | 是 | 不支持其他系统 |
| 显卡/编码器 | 设备管理器 GPU；或运行 `uss_app.exe --probe-encoder` | NVENC 或 Intel oneVPL 至少一个可用 | 见 §1.5 |
| VDD 虚拟显示器 | 控制面板「虚拟显示器」灯；或 `tools/` 枚举/`pnputil /enum-drivers` 找 `mttvdd` | 有非主屏的虚拟屏、且未被禁用 | 见 §2 |
| ADB | 控制面板「平板 (adb)」灯；或 `where adb` / 检查程序旁 `platform-tools\adb.exe` | 找到 adb | 见 §3 |

### 1.2 Android 平板
| 检查 | 怎么查 | 通过标准 | 不通过时告诉用户 |
|---|---|---|---|
| 系统版本 | 设置→关于本机 | Android 8.0+ (API 26+) | 不支持更旧系统 |
| USB 调试 | `adb devices` | 状态为 `device`（非 `unauthorized`/`offline`） | 见 §3.2 |
| 硬件解码 | 启动投屏后平板是否出画面；或平板端诊断 | H.265 或 H.264 硬解至少一个可用（自动降级） | 见 §5 |
| 后台限制 | 设置→电池/应用管理 | 允许后台运行/不被省电杀 | 提醒关闭省电限制 |

### 1.3 USB 线
| 检查 | 通过标准 | 不通过时 |
|---|---|---|
| `adb devices` 是否能看到平板 | 能看到 | 换支持数据传输的线（仅充电线无效），直插主板接口 |

### 1.4 平板 App
| 检查 | 怎么查 | 通过标准 | 不通过时 |
|---|---|---|---|
| 是否已安装 | `adb shell pm list packages \| grep com.usbsecondscreen` | 有该包 | 安装发布包里的 `USBSecondScreen.apk`（或 `adb install -r`，或 `tools/start.ps1 -ApkPath`） |

### 1.5 编码器不可用时的提示
- 看到 `CATEGORY=nvenc-unavailable` → 让用户更新 NVIDIA 驱动；无 NVIDIA 显卡则看下一行。
- 看到 `CATEGORY=vpl-unavailable` / `no-intel-gpu` → Windows 10 需 21H2+，更新 Intel 驱动。
- 看到 `CATEGORY=cross-gpu`（双卡机器强制选核显）→ 让用户把编码器选「自动」（双卡会自动用 NVENC），或 BIOS/厂商软件切「集显输出」。
- **AMD 显卡无可用后端** → 直接说明不支持。

---

## 2. VDD（虚拟显示器驱动）配置指引

**是什么**：第三方开源驱动 Virtual-Display-Driver (MIT)，提供虚拟显示适配器作为副屏目标。

**用户要做的事**（Agent 输出给用户的步骤）：
1. 打开发布页：`https://github.com/VirtualDrivers/Virtual-Display-Driver/releases`
2. 下载最新 `VirtualDisplayDriver-x64.Driver.Only.zip`（x64 包，**不要选 ARM64**）。
3. 解压到非系统盘目录（如 `D:\VirtualDisplayDriver`）。
4. 在解压目录找 `*.inf`（如 `MttVDD.inf`），**右键 → 安装**，UAC 点「是」。
5. 回到控制面板点「重新检测」。
6. 显示设置 → 选中虚拟屏 → 「扩展这些显示器」；关闭 HDR；分辨率可设平板物理分辨率（或在控制面板选「填充屏幕」）。

**Agent 侧验证命令**：
```powershell
# 驱动是否在驱动库
pnputil /enum-drivers | Select-String -Pattern "mttvdd|virtual display"
# 是否有非主屏
# 控制面板「虚拟显示器」灯为绿 / 日志「副屏: \\.\DISPLAYxx WxH@Hz」
```

**不通过时**：设备管理器 → 显示适配器 → 确认 Virtual Display 未被禁用（禁用则右键启用）；确认没有 HDR。

---

## 3. ADB 与 USB 调试指引

### 3.1 安装 ADB（电脑端）
1. 下载 `https://dl.google.com/android/repository/platform-tools-latest-windows.zip`（或 developer.android.com 页面）。
2. 解压，把 `platform-tools\` 目录放在 `UssControlPanel.exe` / `uss_app.exe` 同目录旁。
3. 程序查找顺序：`<程序目录>\platform-tools\adb.exe` → `<程序目录>\platform-tools\platform-tools\adb.exe` → PATH → `%LOCALAPPDATA%\Android\Sdk\platform-tools\adb.exe` 等常见位置。

### 3.2 平板开启 USB 调试
1. 设置 → 关于本机 → 连点「版本号」7 次，打开开发者选项。
2. 开发者选项 → 打开「USB 调试」。
3. USB 线连电脑（数据线）。
4. 平板弹窗「允许 USB 调试吗?」→ 勾选「始终允许」→ 允许。

### 3.3 验证
```powershell
adb devices                 # 应出现 <serial>  device
adb reverse --list          # 启动投屏后应含 tcp:27183 与 tcp:27184
```

### 3.4 常见故障
- **`unauthorized`**：平板授权弹窗没点允许 → 重新插拔并允许；可 `adb kill-server; adb start-server`。
- **`offline` / 无设备**：换数据线/接口；重新开 USB 调试。
- **adb 僵死/超时**：结束 `adb.exe`，删除 `%TEMP%\adb.log`，再点「重新检测」（或 `adb start-server`）。
- **隧道超时**：`adb reverse --list` 确认端口；关闭平板省电杀后台。

---

## 4. 启动与连接流程（用户配置完成后）

1. 双击 `UssControlPanel.exe`。
2. 用预检确认三盏灯全绿：
   - **虚拟显示器**：VDD 装好且未禁用
   - **平板 (adb)**：adb 可用且有已授权设备
   - **编码器**：NVENC / Intel oneVPL 可用
3. 选：显示器 / 分辨率（「填充屏幕」= 平板物理分辨率）/ 编码器 / 码率（高分辨率建议 40m 起步）。
4. 点「启动投屏」→ 实际切换分辨率时会弹一次 **UAC**（VDD 在 Win11 25H2 需要管理员权限切模式；同分辨率不弹）。
5. 平板端出现画面；右上角「设置」可看流信息、帧率角标、请求刷新画面、断开。
6. 停止：控制面板「停止」，或平板端「断开连接」。

> 命令行替代（调试）：`tools/start.ps1`（首次 `-ApkPath <apk>`）、`tools/stop.ps1`。

---

## 5. 平板端解读码失败 / 不兼容设备

- 平板缺可用硬解码器（H.265 与 H.264 都不可用）→ 平板弹「暂未兼容此设备」Dialog（含设备型号、Android 版本、视频参数、错误、一键复制诊断、反馈邮箱）。
- 降级逻辑：H.265 不可用时自动降级 H.264（握手/运行时 `CODEC_FALLBACK`）。
- 若弹此 Dialog：让用户点「复制诊断」并发邮件到 **3155662422@qq.com**，附设备型号；不要尝试在 PC 端改解码参数绕过。

---

## 6. 已知限制（避免给用户错误建议）

| 限制 | 说明 |
|---|---|
| 不支持 AMD | 编码后端只有 NVENC + Intel oneVPL |
| 不支持音频转发 | — |
| 不支持竖屏/自动旋转 | 锁定横屏 |
| 平板手写笔/多点/键盘 | 不支持；单点触摸→鼠标 ✅ |
| 跨显卡拷贝 | 不实现；双卡 auto→NVENC，强制核显给引导 |
| 90fps @2800×2000 | 超平板解码能力，不做 |
| 无线 | 只走 USB 数据线 |

---

## 7. 反馈
- 邮箱：**3155662422@qq.com**（用户已同意公开）。
- 附：控制面板「运行日志」(`%APPDATA%\UssControlPanel\log.txt`) 或平板端诊断信息。
