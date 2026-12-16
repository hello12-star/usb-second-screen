# USB Second Screen — 开发改进方案

- **制定日期**: 2026-11-29
- **依据**: 《技术与架构评估报告》（基于 commit `077c5e9` 全量代码审查 + 同类方案调研）
- **目标路线**: Phase A 自用收尾 → Phase B GitHub 开源 → Phase C 普用增强（按需）

---

## 0. 决策记录（已确认，后续变更需回改本节）

| # | 决策 | 结论 | 影响 |
|---|---|---|---|
| D1 | 编码后端范围 | **先仅 NVIDIA (NVENC)**，QSV/AMF 列入 Phase C | 开源受众受限于 N 卡用户，README 明确标注 |
| D2 | USB 调试依赖 | **接受「开 USB 调试 + adb」**，优化引导脚本（scrcpy 同款路线） | 零驱动开发成本；AOA 代码保留为参考实现，不承诺维护，文档标注"未启用" |
| D3 | 分发形态 | **GitHub Release 二进制 + 一键脚本**（CI 自动构建 exe + APK） | 需建 GitHub Actions 双流水线 |
| D4 | 文档语言 | **中英双语**（README.md 英文为主 + README.zh-CN.md） | 文档改动需双份同步 |
| D5 | IddCx 自研虚拟屏驱动 | **不做**。继续依赖第三方 Virtual-Display-Driver (MIT)。重评条件：VDD 停止维护，或需要"虚拟屏随 App 启停/自动跟随平板分辨率"深度定制 | 无 |
| D6 | 横竖屏 | **不支持，锁定横屏**（当前方向为正）。删除旋转相关的活跃代码；协议保留 ORIENTATION_CHANGE 消息以维持线格式兼容 | 简化 Android 端 A10 清理项 |
| D7 | 触摸输入定位（2026-11-29 新增） | **用户实际用法为纯显示 + 鼠标，平板触摸非核心**。已完成的 A2 修复保留（零成本防御），但取消实机验收；A8 降为可选；Phase C 的手写笔/键盘转发取消 | 影响验收范围与 Phase C 内容，见对应小节标注 |
| D8 | NVENC 热重配（2026-12-12 补档，结论于 v0.3.0–v0.3.1 期间确认） | **否决"运行期不重建编码器直接改 NVENC 参数"**。码率/帧率变更继续走既有"重建编码器 + 强制 IDR"路径（Android 端 `handleVideoConfig` 已避免仅参数变化时 teardown MediaCodec，体感无断流）。理由：NVENC 热重配涉及会话参数校验、缓冲区重分配与 IDR 时序的回归风险，收益仅省一次约几十毫秒的重建，不值得投入 | 码率自适应闭环与平板设置 UI 均按重建路径实现，不再考虑热重配方案 |

---

## 1. Phase A — 自用收尾（全部为定位明确的小改动）

> 原则：每项独立可验收；先修正确性（A1–A5），再做标定与体验（A6–A8），最后清理（A9–A10）。

### A1. HDR / 非 BGRA 桌面静默黑屏（P0，评估报告 2.2-1）

- **根因**: `windows/capture/dxgi_capture.cpp` 中 `m_copyTexture` 直接继承源纹理格式（`D3D11_TEXTURE2D_DESC td = srcDesc`），HDR 桌面下为 `R16G16B16A16_FLOAT`；而 NVENC 输入纹理固定 `B8G8R8A8_UNORM`。`CopyResource` 格式不一致时静默失败（仅 debug layer 报告），产出黑屏帧且日志无异常。`session.cpp` 只比对宽高、从不校验 `frame.format`。
- **改法**（两处，约 10 行）:
  1. `dxgi_capture.cpp` 创建 `m_copyTexture` 时校验 `srcDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM`，不匹配返回明确 HRESULT；
  2. `session.cpp` 主循环拿到首个 `Ok` 帧时断言 `frame.format`，不匹配 `LogError`（提示"请关闭 HDR 或改用 SDR 显示器"）并置 `fatalError_` 退出。
- **验收**: 开启 HDR → 启动即报错退出并给出可读原因；关闭 HDR → 正常推流。

### A2. 触摸注入三处状态机缺陷（P0，评估报告 2.2-2）

均在 `windows/input/input_injector.cpp`:

1. **触点矩形越界**（:127 `MakeContactRect`）: 钳制到虚拟桌面范围（`SM_XVIRTUALSCREEN / SM_YVIRTUALSCREEN / SM_CXVIRTUALSCREEN / SM_CYVIRTUALSCREEN`，同文件 :151 已有现成取法）。
2. **笔状态先改后注入**（:762–811）: 对齐触摸路径的正确写法（:653–665）——先把 `DOWN/UPDATE/UP` 标志算到局部变量，`InjectSyntheticPointerInput` 返回成功后再提交 `m_penInContact`。
3. **鼠标状态先改后发送**（:844 `MouseButton`、:891–902 `InjectMouseFromTouch`）: `SendInput` 成功后才更新 `m_mouseButtonDown`，失败不回滚不提交。
- **验收**: ~~屏幕四角/滚动条/任务栏触摸生效~~ **验收取消（D7：用户不使用触摸）**。修复保留：钳制零成本；笔/鼠标路径当前不活跃（后端=Touch），属防御性修复，构建通过即视为完成。

### A3. 协议版本协商（P1，评估报告 2.2-3）

- `android/.../service/ScreenService.kt#handleHandshake`: 校验 `request.protoMajor != ProtocolCodec.PROTOCOL_VERSION_MAJOR` 时回 `status = 1` 并拒绝后续视频流；`session.cpp#performHandshake` 对 `status=1` 输出"协议版本不匹配（本端 vX.Y / 对端 vA.B）"。
- **验收**: 临时改动一端 `PROTOCOL_VERSION_MAJOR` 联调，对端收到明确拒绝而非静默错解。

### A4. 单帧上限统一为 8MB（P1，评估报告 2.2-4）

- `android/.../decoder/VideoDecoder.kt#MAX_INPUT_SIZE` 由 4MB 改为引用 `ProtocolCodec.MAX_VIDEO_PAYLOAD`（8MB），`start()` 内 `KEY_MAX_INPUT_SIZE` 同源；Windows 端 `sendVideoFrame` 增加同值预检（超限拒绝发送并 LogError，防线上触发"丢关键帧→请求 IDR→再丢"循环）。
- **验收**: 三处上限同源；`uss_bench` 高码率压力下无 4–8MB 帧被解码器静默丢弃。

### A5. DISCONNECT 离场帧竞态（P1，评估报告 2.2-5）

- `android/.../usb/AdbConnection.kt` 新增 `close(flush: Boolean = false)`: flush 时在入队 DISCONNECT 帧之后**限时 join 写线程（200ms）**再关 socket；`ScreenService` 的 `ACTION_DISCONNECT` 与 `onDestroy` 改用 `close(flush = true)`。
- **验收**: Android 主动断开时，Windows 日志出现"收到对端 DISCONNECT"（而非只有 control tcp eof）。

### A6. 端到端延迟标定（P2，评估报告 2.2 + 五维-2 的前置条件）— **已实现 2026-11-29**

> 原则：先测出数字，再决定是否优化。跨机时钟不同源，不能直接比绝对时间戳，采用**分段测量求和**。

- **分段**:
  - PC 段（编码→send 返回）: 复用既有 `prof*` 计数（logStats 已输出）；
  - 链路段: 心跳**回显**测 RTT —— Android 收到 PC 心跳后以 `direction=2` 原样回传 timestamp（原实现用本地时钟替换导致无法回环，已修），PC 端以 `GetTickCount64` 差值测 RTT 并做 EMA 平滑，取 RTT/2 估计单程；
  - Android 段（帧到达→`releaseOutputBuffer(render=true)`）: `System.nanoTime` 本地闭环，按 pts 关联到达时刻，最近 300 帧滑窗取 P50/P95。
- **协议**: 启用 `VIDEO_STATS (0x31)`，负载定长 13B: `[decodeDelayP50Us u32][decodeDelayP95Us u32][queueDepth u8][droppedFrames u32]`；Android 每 5s 经 `sendFrame` 回传；Windows 解码后存原子量，`logStats` 每 5s 打印「PC 段 + 链路 + 解码段 => 端到端估计 P50/P95」。
- **状态**: ✅ **已完成并实测（2026-11-29）**。三端代码落地，Windows 端构建通过，APK 经 JBR 21 构建（`-Dorg.gradle.java.home=C:\Users\ll\.jdks\jbr-21.0.11`，本机 JDK 25 无法运行 Gradle）并实机安装。
- **实测结果（2800x2000@60fps, H.265, 40M CBR）**: PC 段 4-7ms + 链路(RTT/2) 3-7ms + 解码段 P50 36-42ms / P95 54-63ms => **端到端估计 P50 ≈ 46-56ms / P95 ≈ 64-77ms**；对端队列 0-1、累计丢帧 0。
- **关键结论**: 解码段占端到端 ~80%，但实测期间队列深度仅 0-1（近空），说明 42ms 主要是 MediaCodec 硬解+Surface 渲染+vsync 对齐的**固有成本**而非排队——原预判的"解码队列 8→4"优化**无收益**，端到端 ~50ms 已接近该管线（MediaCodec 低延迟路径）的物理下限。**延迟优化（第三梯队）收益有限，建议不再投入**；体验短板应转向音频等新功能。
- **附带修复**: 本机 adb 僵死根因为 `%TEMP%\adb.log` 损坏导致 daemon 无法启动（删除即愈）；该自愈逻辑已列入 B3。

### A7. 画面拉伸修复 — 两方案，优先评估方案 B（P2，评估报告 2.2-10）

- **方案 A（端侧 letterbox）**: `VideoSurfaceView` 重写 `onMeasure` 按 `contentAspect` 计算显示区域；`CursorOverlayView` 坐标映射改为"等比 + 偏移"；**TouchCollector 归一化必须先减去 letterbox 偏移再除以内容区域尺寸**（否则触摸系统性偏移）。三处联动，工作量约 60 行 + 实测。
- **方案 B（源头消除，推荐先评估）**: 虚拟屏分辨率直接设为平板物理分辨率（`HandshakeResponse.screenWidth/Height` 已回传），拉伸不存在，触摸映射零改动。改动点: `tools/start.ps1` 去掉 2560×1440 硬编码（其分辨率校正逻辑已具备，只改目标值来源）；Windows 端启动顺序调整为"先连接握手 → 按平板分辨率设定虚拟屏 → 再 initCapture"（需要把 initCapture 移到 performHandshake 之后，注意处理该窗口期）。工作量约 80 行 + 启动时序回归测试。
- **验收**: 16:9 内容在 16:10 平板无变形；画面四角与中心触摸命中准确。
- **备注**: 若方案 B 的启动顺序重构回归风险过大，退回方案 A。
- **2026-11-29 实况更新**: 用户实际运行的虚拟屏已手动设为 **2800x2000**（与平板物理分辨率一致，平板上报可用区 2800x1960），拉伸问题事实上已消除。剩余动作仅为把"虚拟屏分辨率跟随平板握手上报值"固化进 start.ps1（可选，方案 B 的收尾），不再需要端侧 letterbox（方案 A 整体搁置）。
- **状态**: ✅ **已完成（2026-11-30）**。start.ps1 新增 -Width/-Height 参数，不带参数时保持当前分辨率不变（不再硬编码 2560x1440）；带参数时按指定值切换。方案 A（letterbox）搁置。

### A8. 投屏中触摸吞掉 UI 按钮（D7：降为可选，暂不实施）

- 用户不使用触摸时此问题无感知；仅当未来恢复触摸使用或对外开源收到反馈时再实施。
- 改法（备用）: `MainActivity.dispatchTouchEvent` 仅当事件落在 `videoSurface` 边界内才转发 `TouchCollector`，其余走 `super`。

### A9. 死代码清理 + 文档归真（P3，评估报告 2.2-14/16）

- **删除**: `VideoDecoder.checkStreamDiag` 及全部 diag 计数器（:238–340）；`Session::sendCursorPos`/`lastCursorSendUs_`（已被帧头指针方案取代）；`dxgi_capture` 的 `m_throttleDrops`/`GetThrottleDropCount`（恒零，限速已上移 session）；`uss_protocol.h` 视频帧头处 13B/18B 矛盾注释（保留 18B 段）。
- **配合 D5/D6**: 删除 Android 旋转检测链路（`VideoSurfaceView.notifyRotationIfChanged`/`onRotationChanged`、`ScreenService.onRotationChanged`、`VideoDecoder.rotationDegrees` 空参数）；README 依赖表修正（核实 `aoa_host.cpp` 实际使用 WinUSB API 而非 libusb，删除不准确的 libusb 声明）。
- **README 重写要点**: 实际架构图（ADB 隧道版）；前置条件清单（USB 调试、adb、NVIDIA GPU、VDD 安装）；能力矩阵（支持: 横屏/触摸/压感/指针/断线重连；不支持: 音频/键盘/竖屏/旋转/AOA）；性能数据填入 A6 实测值。现有 `上手指南.md`/`使用说明.md`/`ANDROID-安装指南.md` 内容合并进 README，旧文件删除或移 `docs/`。
- **状态**: ✅ **已完成（2026-11-30）**。已清理 VideoDecoder.checkStreamDiag 及死计数器、Session::sendCursorPos/lastCursorSendUs_、DxgiCapture::m_throttleDrops/GetThrottleDropCount（含 uss_bench.cpp）及 uss_protocol.h 13B 残留注释；重写 README.md 与 README.zh-CN.md 并删除旧指南文件。
- **v0.3.2 收尾（2026-12-09）**: 补清 DxgiCapture 剩余未使用成员 `m_cursorShapeBuf` / `m_drawPosX` / `m_drawPosY` / `m_hasDrawPos`（最后一个仅在 `ReleaseCursorPipeline` 中被赋值、从未读取）。

### A10. 横竖屏简化（配合 D6）

- 见 A9 清单中旋转相关删除项；Windows 端 `ORIENTATION_CHANGE` 处理分支保留（协议兼容 + 虚拟屏被动变化时仍有益），代码注释标注"Android 端已锁定横屏，此消息默认不会到达"。
- **状态**: ✅ **已完成（2026-11-30）**。已移除 VideoSurfaceView 旋转检测链路、ScreenService.onRotationChanged/currentRotation/sendOrientationChange 及 VideoDecoder.start() 的 rotationDegrees 空参数；Windows 端 ORIENTATION_CHANGE 分支保留并补充说明注释。

---

## 2. Phase B — GitHub 开源准备

### B1. 许可证与第三方合规

- 主许可选 **MIT**（与 VDD、nv-codec-headers 兼容）；添加 `LICENSE` 与 `NOTICE`（声明 Virtual-Display-Driver、nv-codec-headers 来源与许可）。
- 核实并修正 README 依赖表：`aoa_host.cpp` 实际走 WinUSB（`windows/transport/CMakeLists.txt` 未链接 libusb），libusb 声明应删除或标注"未使用"。
- VDD 驱动二进制**不随仓库分发**，README 给官方下载链接 + 安装步骤（或 git submodule 指向上游）。
- **状态**: ✅ **已完成（2026-11-30）**。已新增 `LICENSE`（MIT）与 `NOTICE`；README 已删除不准确的 libusb 声明并附上 VDD 官方链接。

### B2. GitHub Actions 双流水线

- `windows-build.yml`: `windows-latest` + `cmake -B build -S windows` + `cmake --build build --config Release`（NVENC 头已 bundled 于 `third_party/nvenc12`，无外部 SDK 依赖，可直接 CI）；产物上传 artifact `uss_app.exe`。
- `android-build.yml`: `ubuntu-latest` + `setup-java@17` + `gradle assembleDebug`；产物 `USBSecondScreen-debug.apk`。
- `release.yml`: tag（`v*`）触发，打包 `uss_app.exe + APK + start.ps1/stop.ps1 + 快速开始.txt` 为 zip 附到 Release。
- 风险预案: CI 的 MSVC 版本较新，`/W4` 可能暴露新警告——先观察不加 `-Werror`。
- **状态**: ✅ **已完成（2026-11-30）**。已创建 `.github/workflows/windows-build.yml`、`android-build.yml`、`release.yml`。

### B3. 一键引导增强（配合 D2）

`tools/start.ps1` 增强:
- 检测 APK 未安装（`adb shell pm list packages com.usbsecondscreen`）时提示/可选自动 `adb install`（新增 `-ApkPath` 参数）；
- 设备 `unauthorized` 时输出平板端授权弹窗操作指引（现有提示已较好，补充截图链接）；
- VDD 未检测到时输出官方仓库下载链接与安装步骤；
- **状态**: ✅ **已完成（2026-11-30）**。`start.ps1` 已实现超时自动清理 `adb.exe` 与 `%TEMP%\adb.log` 重试、`-ApkPath` 自动安装、VDD 官方下载指引；`stop.ps1` 已核对。
- **adb 僵死自愈（2026-11-29 事故沉淀）**: `adb devices` 超时分支当前只提示手动处理，应升级为自动 `taskkill /IM adb.exe /F` 后重启 server 再试一次（当晚旧 server 僵死导致整条启动链失败，实测手动清除后立即恢复）；`stop.ps1` 同步核对。

### B4. 双语文档（配合 D4）

- `README.md`（英文为主）: 项目简介、架构图、Demo GIF、三步安装（装 VDD → 开 USB 调试 → 运行脚本）、构建指南、FAQ、限制说明；
- `README.zh-CN.md`: 同构中文版，顶部互链；
- FAQ 覆盖高频故障: bind 失败（端口占用）、连接超时（reverse 未生效）、unauthorized、NVENC 缺失（错误码 14/15 与驱动版本关系，`windows/CMakeLists.txt:88-96` 已有实测结论可直接引用）、HDR 黑屏（A1 修复后仍保留说明）；
- Demo GIF: 一次 `start.ps1` 启动 + 拖窗口到副屏 + 触摸操作录屏（留待用户按需录制）。
- **状态**: ✅ **已完成（2026-11-30）**。`README.md` 与 `README.zh-CN.md` 已互链并补全全部 FAQ。

### B5. 仓库卫生

- 已核实: `.gitignore` 完善（`dist/`、`local.properties`、日志、构建产物均忽略），当前仅 61 个跟踪文件，干净；
- 补充: `CHANGELOG.md`、issue/PR 模板（bug 报告要求附 `dist/uss_app.log` 与 adb devices 输出）、`SECURITY.md`（说明控制通道仅监听 127.0.0.1、无认证的本机威胁模型）。
- **状态**: ✅ **已完成（2026-11-30）**。已新增 `CHANGELOG.md`、`.github/ISSUE_TEMPLATE/bug_report.md`、`.github/pull_request_template.md`、`SECURITY.md`。

### B6. 首个 Release

- 版本 `v0.2.0`（Android `versionName` 同步 0.1.0 → 0.2.0）；Release Notes 列功能、实测性能（A6 数据）、已知限制（音频/键盘/竖屏/非 N 卡）。
- **状态**: ✅ **准备就绪（2026-11-30）**。Android `versionName` 已升至 `0.2.0`（`versionCode = 2`），`CHANGELOG.md` 已填入完整 Release Notes；待用户确认后 commit 并打 `v0.2.0` tag。

---

## 3. Phase C — 普用增强（候选池，按需求排期，不承诺时间点）

| 项 | 说明 | 前置 |
|---|---|---|
| QSV 编码后端 | Media Foundation，覆盖 Intel 核显（受众扩大最明显） | `encoder/` 接口已抽象，可并列实现 |
| AMF 编码后端 | 覆盖 AMD | 同上 |
| AOA 免调试 | 复活 AOA 栈 + INF 驱动替换引导；摆脱 USB 调试依赖 | 参考 session.h 中 MTP 驱动绑定问题的记载，需真机验证 |
| 音频转发 | 虚拟屏无声是当前体验短板之一 | 协议预留位已定 |
| 键盘转发 | ~~`KEY_EVENT (0x23)` 协议定义负载结构 + Android 采集 + Windows 注入~~ **取消（D7：用户不使用平板侧输入）** | - |
| 完整手写笔 | ~~Android 端按 `toolType` 采集产生 `STYLUS_EVENT`~~ **取消（D7）** | - |
| 码率自适应闭环 | ✅ **已完成（2026-11-30）**。基于 `VIDEO_STATS` 丢帧/队列深度阶梯降码率、连续 3 周期健康后回升至 `baseBitrateBps_`。**v0.3.1 修复自激振荡**：变更后静默期（降 20s / 升 15s）、连续 2 周期拥塞才下调、下调后 60s 内禁止回升、低于目标 70% 持续 60s 输出一次告警 | A6 |
| AV1 编码 | 更低带宽（需平板 AV1 硬解，握手已上报 supportsAV1） | 无 |
| 平板端设置 UI | ✅ **已完成（2026-11-30）**。新增原生设置弹窗：流参数/解码延迟展示、10–80 Mbps 动态切码率（`BITRATE_ADAPT`）、手动请求 IDR 与断开。**v0.3.2（2026-12-09）细化**：区分显示"目标码率 / 当前生效码率"（生效值仍由 `CONFIG_VIDEO` 同步，目标值本地记录，零协议改动）；下拉默认选中目标值；`HANDSHAKE_REQUEST.maxBitrate` 改传 PC 当前目标码率，使重连后目标不被启动参数冲掉 | 无 |
| 多设备支持 | ✅ **已完成（2026-11-30）**。`SessionOptions`/`main.cpp --serial` 及 `start.ps1`/`stop.ps1 -Serial` 全链路打通 | 无 |
| 重连可观测性 | ✅ **已完成（2026-12-10）**。断线重连关键事件（开始重连 / 失败原因含退出码与 adb stderr / 重连成功 + 尝试次数）额外写 stdout 进 `dist/uss_app.log`；原 `logLine` 走 `OutputDebugStringA`，用户现场不可见，导致稳定性体检 4a 无法从日志定位。失败日志限频（首次 + 每 10 次）避免刷屏；不改动重连逻辑。**验收**：注入 adb kill 后日志完整给出"开始重连 → 失败原因 → 第 19 次成功"时间线，150s 内仅 3 行未刷屏；10 分钟采样 P50 46.2ms（最大 52）/ P95 62.3ms（最大 69）、超限 0/124、丢帧 0、队列 ≤2、零 ERROR/WARN、内存 -22.7%。**附带定位到 4a 根因**：`%TEMP%\adb.log` Permission denied 导致 adb daemon 无法启动，`adb reverse` 每次返回退出码 1（start.ps1 的自愈只覆盖启动期，运行期重连没有） | 稳定性体检 4a FAIL |
| 运行期 adb daemon 自愈 | ✅ **已完成（2026-12-10）**。`AdbBridge::addReverse` 失败时先执行 `adb start-server`（阻塞到 daemon 就绪）再重试一次 `adb reverse`。根因：adb 客户端在 daemon 冷启动时不等待就绪，`adb reverse` 直接以退出码 1 失败（实测 kill adb 后每次重试都是该原因；删除 `adb.log` 只能把 19 次改善到 5 次，仍不达标）。正常路径零额外开销，仅失败时多一次命令；不删除任何文件，不改 `setup`/`teardown`/重连时序。**验收**：注入 adb kill 后 **第 1 次尝试即成功，耗时 8 秒**（原 19 次 / 78–189 秒且需人工干预），全程未执行任何 adb 命令；10 分钟采样 P50 45.0ms（最大 52）/ P95 61.4ms（最大 71）、超限 0/123、丢帧 0、队列 ≤2、零 ERROR/WARN、内存 -42%；窗口全屏 + 锁屏解锁：重建/错误/断开/重连均为 0 | 稳定性体检 4a FAIL |

---

## 4. 执行顺序与依赖

```
A1 → A2 → A3 → A4 → A5        （正确性修复，互相独立，可穿插进行）
      ↓
A6（延迟标定）                  （数字出来后决定是否启动延迟优化项）
      ↓
A7（仅收尾：虚拟屏分辨率跟随平板，固化进 start.ps1；方案 A 搁置）
      ↓
A9 → A10（清理与归真，可与 A6 并行；A8 已按 D7 降为可选暂不实施）
      ↓
B1 → B2 → B3 → B4 → B5 → B6（Release v0.2.0）
```

- 每完成一项：真机联调验证 + 对照本文档验收标准勾销。
- A1–A5 合计改动量约 150 行，建议一个集中批次完成并整体验收。

## 5. 风险与备注

1. **A7 方案 B 的启动顺序重构**（握手先于采集初始化）是 Phase A 中唯一有回归风险的结构改动：需覆盖"握手成功但虚拟屏分辨率设置失败""连接后平板断开再重连"两条新路径；不可控时按预案退回方案 A。
2. **CI 构建与本机差异**: 本机构建产物（`windows/build/`）与 CI 环境编译器版本不同，合并前以 CI 绿为准。
3. **开源后支持成本**: issue 需求日志定位，FAQ 与 issue 模板要先行；控制通道无认证的本地威胁模型在 SECURITY.md 中写明，避免被当漏洞报告。
4. **协议变更纪律**: A3/A4/A6 均涉及线格式或语义，任一改动必须同步 `protocol/uss_protocol.h`、`windows/transport/protocol_codec.{h,cpp}`、`android/.../ProtocolCodec.kt` 三端，并更新 `PC_CTRL_PAYLOAD_LENGTHS`（如启用 VIDEO_STATS 需评估其是否进 AOA 解复用白名单——ADB 双通道下无此约束）。

---

## 6. Phase D — v0.4 泛化改造（2026-12-12 ~ 12-13）

> 目标: 从「作者自用（N 卡 + OPPO Pad 3）」泛化为「广大笔记本 + 平板」。
> 设计与实施记录见 `DESIGN-v0.4.md`（§9 决策记录、§10 阶段实施记录）。

| 项 | 状态 | 说明 |
|---|---|---|
| D1 编码器抽象 IEncoder | ✅ 已完成（2026-12-12） | NVENC 迁移为 `NvencBackend`，新增 Intel oneVPL 后端（MFT 路线放弃，原因见 DESIGN §10）；NVENC 真机回归无退化 |
| D2 WPF 控制软件 | ✅ 已完成（2026-12-13，7ea2e66） | 环境预检 / VDD 一键安装 / 分辨率切换（powershell 提权委托）/ 编码器选择 / 一键投屏；真机验收通过 |
| D3 GPU 环境检测与指引 | ✅ 已完成（2026-12-13，c2ae322） | 双卡 + NVENC 失败给操作级指引（更新驱动 / 切集显输出） |
| D4 填充模式 PC 端下发 | ✅ 已完成（2026-12-13） | CONFIG_VIDEO 18B→19B（fillMode），三端同步，真机验证 |
| D5 平板兼容报错 + H.264 回退 | ✅ 已完成（2026-12-13，c4b6565/f114b15） | CODEC_FALLBACK (0x34) 运行时降级 + 三层分类 + 「暂未兼容」Dialog；4 项验收全过（调试变体模拟解码器缺失） |
| D6 多维稳定性审查修复 | ✅ 已完成（2026-12-13，ec2c0cb/d1763e3） | 4 维度对抗审查确认 7 缺陷全修（含 2 条数据竞争）；审查记录见项目记忆 |
| D7 release keystore | ✅ 已完成（2026-12-13） | `KEYSTORE_FILE/PASS/ALIAS` 环境变量注入 signingConfig，keystore 不进仓库（gitignore）；本机验证 release APK 签名有效 |
| D8 CI 打包 ControlPanel + release 签名 APK | ✅ 已完成并验证（2026-12-14） | release.yml 三 job 全绿 + Release v0.4.0 发布成功；发布包内容已下载核对（APK 签名验签通过）。中途修复：v4 多 path artifact 下载按公共祖先展开导致 mv 失败（76c8a1f） |
| D9 双语文档 + FAQ | ✅ 已完成（2026-12-13） | README/README.zh-CN 重写：GUI 主入口、编码器矩阵（AMD 不支持）、SmartScreen/UAC/兼容报错 FAQ、反馈邮箱 |
| D10 发布 tag | ✅ 已完成（2026-12-14） | tag v0.4.0 → Release 已发布（usb-second-screen-v0.4.0.zip, 3.6MB, 含签名 APK + ControlPanel + uss_app） |

**发布包内容**（release.yml Assemble release zip）：`UssControlPanel.exe` + `UssModeSet.ps1` + `uss_app.exe` + `USBSecondScreen.apk`（签名版）+ start/stop.ps1 + 双语 README。注意 CI 用 MSVC 无 mingw 运行时依赖；若切回 MinGW 构建，发布包需补 `libgcc_s_seh-1/libstdc++-6/libwinpthread-1` DLL（缺了报 0xC0000139）。

**keystore secret 配置（GitHub 仓库 Settings → Secrets）**：
- `KEYSTORE_BASE64` = keystore 文件的 base64（`base64 -w0 uss-release.keystore`）
- `KEYSTORE_PASS` / `KEYSTORE_KEYPASS` / `KEYSTORE_ALIAS`

**遗留（不阻塞发布）**: VDD 一键安装按钮未实测（用户已装驱动）；UssModeLib.cs 与内嵌 base64 库无自动同步机制；错误分类三套体系待收敛；平板诊断信息不含 PC 端日志。

---

## 7. Phase E — v0.5 可用性 / 整合 / 效率（2026-12-16）

> 目标: 普通用户可使用性 + 代码整合 + 运行效率测量。三个 commit 组已合入 main 并推送（`c9c48c3`）。

| 项 | 状态 | 说明 |
|---|---|---|
| E1 安装引导文档 | ✅ 已完成 | `docs/安装与配置指南.txt`（人读，随发布包）+ `docs/AGENT-SETUP.md`（Agent 读环境检查清单） |
| E2 控制面板错误文案操作级化 | ✅ 已完成 | 预检/启动失败分支全部改为「该做什么」；编码器预检失败统一弹指引；uss_app 秒退附日志 ERROR 尾 |
| E3 取消 VDD/ADB 一键安装按钮 | ✅ 已完成 | 实测受限环境下权限/路径问题反复失败，改为手动安装 + 引导文档（决策变更，README 双语同步） |
| E4 GUI 易用性 | ✅ 已完成 | 记忆上次显示器（`Settings.MonitorName`）、启动中「正在启动…」状态、UAC 取消/模式未注册文案区分 |
| E5 平板端重连文案 | ✅ 已完成 | 意外断线显示「正在自动重连…」，重试用尽显示「请点启动副屏」 |
| E6 打包分发 | ✅ 已完成 | install-shortcuts.ps1 GUI 优先 + 入发布包 + README 提示；发布包加指南 txt |
| E7 代码整合 | ✅ 已完成 | AOA 死代码移出默认编译（Windows `USS_BUILD_AOA=OFF`；Android `AoaConnection.kt` → `android/legacy/`）；`build.ps1` 自动重嵌 UssModeLib base64 |
| E8 运行效率 | ✅ 测量完成（无改动） | 2800×2000@60: 54–58 fps, P50 33–49ms / P95 52–74ms, 丢帧 0, 队列 0–1, 零 ERROR/WARN；预检 ~1s、启动链 ~3.5s。无瓶颈，不动刀 |
| E9 大文件拆分评估 | ✅ 评估结论: 不拆 | `session.cpp` / `ScreenService.kt` 稳定且并发敏感，纯拆分风险收益不对称；改为头部加分段索引注释 |
| E10 真机复测 | ✅ 已完成 | UI Automation：无 VDD/ADB 按钮、三盏灯、启动中状态、记忆分辨率、启动推流链路正常 |

**未做（评估后延后）**：错误分类三套体系收敛（跨端改动、无明确缺陷）；mime↔VideoCodec 映射收敛（重复点少）。
