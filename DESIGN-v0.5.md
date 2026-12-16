# USB Second Screen v0.5 可用性 / 整合 / 效率 — 设计与实施记录

日期: 2026-12-16
前置: v0.4.0（`DESIGN-v0.4.md`）。本轮为增量完善, 不重写既有架构。

## 0. 范围（三方向）

| 方向 | 内容 | 结论 |
|---|---|---|
| A 用户高可使用性 | 安装引导、错误文案、GUI 易用性、平板端体验、打包分发 | 已完成 |
| B 代码整合 | AOA 死代码、UssModeLib 单源、大文件拆分评估、tools 文档 | 已完成（拆分评估后不做）|
| C 运行效率 | 延迟已到物理下限, 本轮只测 CPU/内存/启动耗时/帧率稳定性 | 测量完成, 无改动 |

## 1. 关键决策（新增）

| 编号 | 决策 | 日期 | 理由 |
|---|---|---|---|
| E-D1 | **取消控制面板的 VDD / ADB 下载/安装按钮** | 2026-12-16 | 实测在受限环境下反复失败（工作区 ACL/路径权限问题）, 维护成本高。改为手动安装 + 引导文档 |
| E-D2 | **VDD / ADB 安装改为文档引导** | 2026-12-16 | 两份文档：`docs/安装与配置指南.txt`（人读）、`docs/AGENT-SETUP.md`（Agent 读） |
| E-D3 | **AOA 代码移出默认编译** | 2026-12-16 | 当前主力是 ADB 隧道；AOA 保留作参考（Windows `USS_BUILD_AOA=OFF`；Android `android/legacy/`）|
| E-D4 | **大文件不拆分** | 2026-12-16 | `session.cpp` / `ScreenService.kt` 稳定且并发敏感, 拆分收益/风险不对称 |
| E-D5 | **效率优化不做** | 2026-12-16 | 测量无瓶颈（见 §3）|

## 2. 实施记录与验证状态

### 2.1 控制面板（windows/ControlPanel）
- 移除 `_btnVdd` / `_btnAdb` 及 `OnInstallVddClick` / `OnDownloadAdbClick`；`VddManager`、`AdbBridge` 回到原版（去掉新增下载逻辑）；`build.ps1` 去掉 `System.Windows.Forms` 引用。
- 错误文案操作级化：无副屏 / 无 adb / 无授权设备 / 检测异常 / 隧道超时 / VDD 下载失败。
- 编码器预检失败统一弹 `HumanText` 指引（原仅双卡 NVENC 类失败弹）；uss_app 秒退时 `ReadLogErrorTail` 附日志尾部 ERROR/WARN。
- `MonitorPicker`：UAC 取消 vs 模式未注册（退出码 3）vs 切换失败；取消文案补「可继续用当前分辨率」。
- 记忆上次显示器（`Settings.MonitorName`）；启动中按钮显示「正在启动…」并在所有恢复路径还原。
- `build.ps1` 自动重嵌 `UssModeLib` base64 到 out 的 `UssModeSet.ps1`（单源 `tools/UssModeLib.cs`）。

### 2.2 文档
- `docs/安装与配置指南.txt`（人读，ADB / VDD / 平板 App 手动安装、配置、FAQ），release.yml 打包入发布包。
- `docs/AGENT-SETUP.md`（Agent 读：环境检查清单表、阻塞项、验证命令、解码失败处理、已知限制）。
- README 双语同步（安装步骤、能力矩阵、FAQ、依赖表、tools/ 开发者工具表、快捷方式提示）。
- CHANGELOG / IMPROVEMENT-PLAN Phase E 回填。

### 2.3 代码整合
- Windows: `windows/transport/CMakeLists.txt` 加 `option(USS_BUILD_AOA OFF)`，AOA 源与 WinUSB 链接库仅 ON 时编译/链接。验证：默认构建只编译 adb_bridge/tcp_transport/protocol_codec，`uss_app.exe` 链接成功。
- Android: `AoaConnection.kt` 移至 `android/legacy/`（AGP 8.2 的 `AndroidSourceDirectorySet` 无 exclude 方法，不能靠 sourceSet 排除单文件），APK 已确认无 `AoaConnection` 类。附 `android/legacy/README.md`。
- `session.cpp` / `ScreenService.kt` 头部加分段索引注释（拆分评估结论：不拆）。

### 2.4 平板端
- `strings.xml` 新增 `status_reconnecting` / `status_reconnect_failed`。
- `ScreenService.onDisconnected` 按 reason 区分主动关闭 / 意外断线：意外断线显示「连接已断开，正在自动重连…」；`postDelayed` 在重试用尽（`MAX_RECONNECT_ATTEMPTS × RECONNECT_DELAY_MS`）后改文案为「自动重连失败，请点「启动副屏」重新连接」。

### 2.5 打包分发
- `tools/install-shortcuts.ps1` 主快捷方式优先指向 `UssControlPanel.exe`（回退 `start.ps1`）；加入 release.yml 发布包；README 双语加可选提示。

## 3. 运行效率测量（无改动）

采样条件: NVENC + 2800×2000@60, H.265 ~25 Mbps, 动态画面 (fps_test_window), 35s+。

| 指标 | 实测 |
|---|---|
| 帧率 | 54–58 fps |
| 端到端 P50 | 33–49 ms |
| 端到端 P95 | 52–74 ms |
| PC 段（编码+发送）| 5.1–8.1 ms |
| 对端队列 | 0–1 |
| 对端累计丢帧 | 0 |
| ERROR / WARN | 0 / 0 |
| uss_app CPU / 内存 | ~10% 单核 / ~83 MB 稳定 |
| 预检耗时 | ~1 s（编码器深探测 ~0.6 s 为主）|
| 启动链 | ~3.5 s（含 1.5 s 二次确认）|

结论: 基线健康, 无瓶颈, 不做优化。

## 4. 真机复测（UI Automation）
- UI 树无 VDD/ADB 按钮（只剩 启动投屏 / 停止 / 重新检测）。
- 三盏灯: 虚拟显示器已安装(1 块副屏) / 平板已连接 / 编码器可用 NVENC(自动)。
- 「正在启动…」状态生效；记忆分辨率（恢复 2560x1600）生效；启动链推流正常（丢帧 0、队列 0）。

## 5. 遗留
- 错误分类三套体系收敛（PC CATEGORY ↔ GUI HumanText ↔ Android ErrorCategory）—— 跨端改动、无明确缺陷，延后。
- mime ↔ VideoCodec 映射（ScreenService 一处 when + VideoDecoder 候选）—— 重复点少，未动。
- 工作区 ACL 限制导致的日志 fallback 是环境问题（非代码），记录不修。
