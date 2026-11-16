# USB Second Screen — Phase 2 新增代码审查报告（接口对齐专项）

**审查日期**: 2026-11-15
**审查基准**: 以下文件的最后修改时间为准（审查期间代码曾被并发修改，本报告以该时点内容为唯一基准）
**审查对象**: Phase 2 新增的会话编排层与输入注入层
**审查方法**: 以既有模块头文件/实现为**权威基准**逐调用点比对；对控制通道做**三端**（Windows 发送 / Windows 接收 / Android 实现）编码方向闭环追踪

### ⚠️ 关于审查基准与作者归属的重要说明

审查过程中，被审文件被**并发修改**。经 lead 确认：`app-dev` 与 `input-dev` 均已 inactive 结束工作，**这些改动全部由 lead 本人完成**，与两个 dev 子代理无关。

| 文件 | 审查开始时 | 最终基准 | 最后修改时刻 |
|---|---|---|---|
| `windows/app/session.cpp` | 40370 B | 45295 B | 15:37:51 |
| `windows/app/session.h` | 8141 B | 9015 B | 15:35:02 |
| `windows/input/input_injector.h` | 10428 B | 12166 B | 15:43:44 |
| `windows/input/input_injector.cpp` | 38855 B | 39454 B | 15:44:21 |
| `windows/app/CMakeLists.txt` | 5121 B | 5613 B | 15:37:21 |

**本报告所有结论以最终基准为准（最后一次写入 15:44:21，本报告出具时 15:46 已复核文件未再变动）。**

lead 在此期间完成的两项改动：
1. **补入输入注入接线**：原 `session.cpp` 收到 `TOUCH_EVENT` 却只计数不注入（原注释"该模块尚未接入本层"）。lead 补了跨线程队列 `inputEventQueued`/`drainInputQueue`，并把注入器初始化放进主线程 —— 初版审查中判定的 Critical「输入注入模块完全未接入」**因此已修复**，详见 §5 C-1 状态变更记录；
2. **修 input 模块在旧工具链下的编译降级**：MinGW 8.1 缺 `HSYNTHETICPOINTERDEVICE` 时，通过 `USS_INPUT_HAS_SYNTHETIC_POINTER` 能力探测降级为 `Unsupported` 而非编译失败（`input_injector.h:55-71`）。

若后续仍有改动，不在本次覆盖范围内。

### 已确认排除的初判误报

初版审查曾判定"Major：握手等待与断线回调的锁竞争，会造成最长 5 秒停顿"。**复核后确认该问题不存在**：`session.cpp:547-552` 使用的是 `std::condition_variable::wait_for`，它在等待期间会**释放**持有的 `handshakeMutex_`，因此 worker 线程在 `session.cpp:1096-1099` 抢同一把锁不会被阻塞，`notify_all()` 能正常送达。**初判有误，已从问题清单中排除。**

---

## 0. 审查范围

### 被审查的新增代码（当前行数）

| 文件 | 行数 | 说明 |
|---|---|---|
| `windows/app/session.h` | 218 | 会话编排层声明 |
| `windows/app/session.cpp` | 1217 | 会话编排层实现 |
| `windows/app/main.cpp` | 381 | 可执行程序入口 |
| `windows/app/CMakeLists.txt` | 149 | 构建脚本 |
| `windows/input/input_injector.h` | 288 | 输入注入模块声明 |
| `windows/input/input_injector.cpp` | 979 | 输入注入模块实现 |
| `windows/input/CMakeLists.txt` | 86 | 构建脚本 |

### 作为权威基准的既有模块（未修改）

`protocol/uss_protocol.h`、`windows/capture/dxgi_capture.{h,cpp}`、`windows/encoder/nvenc_encoder.{h,cpp}`、`windows/transport/usb_transport.{h,cpp}`、`windows/transport/protocol_codec.{h,cpp}`、`windows/transport/aoa_host.{h,cpp}`，以及 Android 侧 `usb/ProtocolCodec.kt`、`usb/AoaConnection.kt`、`service/ScreenService.kt`、`input/TouchCollector.kt`。

---

## 1. A. session.cpp 对既有模块的调用核对

### A1. `DxgiCapture` 方法调用 — 全部匹配 ✅

| 调用点 | session 侧写法 | 头文件声明 (`dxgi_capture.h`) | 判定 |
|---|---|---|---|
| `session.cpp:361` | `capture_.Initialize(captureConfig_)` → `HRESULT` + `FAILED(hr)` | `HRESULT Initialize(const CaptureConfig&)` :93 | ✅ |
| `session.cpp:783` | `capture_.AcquireFrame(kAcquireTimeoutMs, frame)` | `CaptureStatus AcquireFrame(uint32_t, CapturedFrame&)` :97 | ✅ `kAcquireTimeoutMs` 为 `constexpr uint32_t`，类型精确 |
| `session.cpp:791,829,840,859,1209` | `capture_.ReleaseFrame()` → `void` | `void ReleaseFrame()` :100 | ✅ |
| `session.cpp:454` | `capture_.GetDevice()` → `ID3D11Device*` | `ID3D11Device* GetDevice() const` :111 | ✅ |
| `session.cpp:377-378` | `capture_.GetWidth()/GetHeight()` → `uint32_t` | :114-115 | ✅ |
| `session.cpp:388` | `capture_.GetTargetFps()` | :116 | ✅ |
| `session.cpp:1210` | `capture_.Shutdown()` | :106 | ✅ |

`CaptureStatus` 的**全部 6 个枚举值**均被显式处理（`session.cpp:785-820`）：`NoFrame`/`FrameUnchanged`/`AccessLost`/`NotInitialized`/`Error`/`Ok`，无遗漏分支。✅

### A2. `NvencEncoder` 方法调用 — 全部匹配 ✅

| 调用点 | session 侧写法 | 头文件声明 (`nvenc_encoder.h`) | 判定 |
|---|---|---|---|
| `session.cpp:463` | `encoder_.Initialize(config, device)` | `bool Initialize(const NvencConfig&, ID3D11Device*)` :103 | ✅ 参数顺序正确 |
| `session.cpp:837-838` | `encoder_.Encode(frame.texture, (uint64_t)frame.ptsUs, wantIdr, packet)` | `bool Encode(ID3D11Texture2D*, uint64_t, bool, EncodedPacket&)` :108 | ✅ |
| `session.cpp:651` | `encoder_.GetConfigPacket(configPacket)` | `bool GetConfigPacket(EncodedPacket&) const` :114 | ✅ |
| `session.cpp:1170` | `encoder_.Flush(tail)` | `bool Flush(std::vector<EncodedPacket>&)` :111 | ✅ |
| `session.cpp:433` | `NvencEncoder::IsRuntimeAvailable()` | `static bool` :125 | ✅ |
| `session.cpp:431,533,1208` | `encoder_.Destroy()` | `void Destroy()` :117 | ✅ 幂等 |
| `session.cpp:468,843,1187` | `encoder_.GetLastStatus()` | `NVENCSTATUS GetLastStatus() const` :122 | ✅ |
| `session.cpp:920,1168` | `encoder_.IsInitialized()` | `bool IsInitialized() const` :119 | ✅ |

`NvencConfig` 每个字段赋值（`session.cpp:441-451`）与定义（`nvenc_encoder.h:73-83`）逐一对应。`NvencCodec` 与 `protocol::VideoCodec` 数值一致（H264=0x00/H265=0x01），`session.cpp:449-450` 三元映射正确。✅

### A3. `UsbTransport` 方法调用 — 全部匹配 ✅

| 调用点 | session 侧写法 | 头文件声明 (`usb_transport.h`) | 判定 |
|---|---|---|---|
| `session.cpp:306` | `transport_.connect(transportConfig, &connectError)` | `bool connect(const Config&, std::string* = nullptr)` :87 | ✅ |
| `session.cpp:855-856` | `sendVideoFrame(pts, flags, data, size)` | `bool sendVideoFrame(uint64_t, uint8_t, const uint8_t*, uint32_t)` :92 | ✅ 4 参精确 |
| `session.cpp:617`（经 `sendCtrlFrame`） | `sendControlMessage(type, payload, length)` | `bool sendControlMessage(CtrlMsgType, const uint8_t*, uint16_t)` :95 | ✅ |
| `session.cpp:295,299` | `setControlHandler`/`setStateHandler`（lambda 捕获 `this`） | :97-98 | ✅ 形参类型与 `ControlHandler`/`StateHandler` 完全一致 |
| `session.cpp:314,1168,1192` | `transport_.isConnected()` | :101 | ✅ |
| `session.cpp:1201` | `transport_.disconnect()` | :89 | ✅ |

`UsbTransport::Config` 字段（`session.cpp:283-290`）与定义（`usb_transport.h:62-77`）匹配；`AoaAccessoryInfo` 字段名与 `aoa_host.h:60-63` 一致。✅

> `waitConnected()`（`usb_transport.h:103`）未被使用 —— 这是**有意且更优**的：session 用 `onLinkState` 回调 + `linkUp_` 原子标志 + `linkCv_` 自行等待（`session.cpp:697-709`），同时覆盖首次连接与重连，比 `waitConnected` 更完整。不算缺陷。

### A4. `CapturedFrame.texture` → `NvencEncoder::Encode` 类型匹配 ✅

`CapturedFrame::texture` 是 `ID3D11Texture2D*`（`dxgi_capture.h:73`），`Encode` 首参同为 `ID3D11Texture2D*`（`nvenc_encoder.h:108`）——**完全一致，无隐式转换**。

生命周期正确：`texture` 在 `ReleaseFrame()` 前有效（`dxgi_capture.h:73` 注释），session 保证 `Encode`（`:837`）在 `ReleaseFrame`（`:859`）之前。✅

### A5. `EncodedPacket.flags` → `sendVideoFrame` 正确 ✅

`EncodedPacket::flags` 即 `uss::protocol::FrameFlag`（`nvenc_encoder.h:89`），`LockPacket` 写 `kFlagKeyFrame`（`nvenc_encoder.cpp:327`）、`GetConfigPacket` 写 `kFlagConfigFrame`（`:441`）、`Flush` 叠加 `kFlagEndOfStream`（`:427`），`sendVideoFrame` 形参是 `uint8_t` —— **同一套位域，直接透传正确**。

**跨端验证**：Android `AoaConnection.kt:210` 有 `FLAGS_RESERVED_MASK = 0x0F` 校验（低 4 位必须为 0）。`KEY_FRAME=0x80 / CONFIG_FRAME=0x40 / END_OF_STREAM=0x20 / ORIENTATION=0x10`（`uss_protocol.h:92-97`）全部满足，**不会触发对端 IOException**。✅

**A 部分结论：接口签名层面 100% 对齐，零签名/类型/枚举不匹配。**

---

## 2. B. 控制消息通道的编码方向（重点核实）

### B1. 三端权威证据链

| 环节 | 证据 | 行为 |
|---|---|---|
| 发送端编码 | `usb_transport.cpp:199` `codec::encodeCtrlFrame(type, payload, length)` | `sendControlMessage` **自己补 3 字节头**，入参是**裸 payload** |
| 接收端分发 | `usb_transport.cpp:335-337` `handler(header.type, rx.data()+offset, total)`；`total = sizeof(CtrlHeader)+header.length` | 回调收到**完整帧**，`length` = 完整帧长度（3+payload），**不是** payload 长度 |
| codec 约定 | `protocol_codec.h:75` "encode* 输出完整帧, decode* 输入完整帧"；`protocol_codec.cpp:35-51` `beginCtrlFrame` 从 offset 0 读头 | `decode*` 吃完整帧，`encode*` 吐完整帧 |

### B2. session 的适配 — ✅ 正确，无 bug

`session.cpp:102-118` `stripCtrlHeader()`：

```cpp
if (fullFrame.size() < sizeof(protocol::CtrlHeader)) return false;                     // 长度下界
if (!codec::decodeCtrlHeader(fullFrame.data(), fullFrame.size(), header)) return false;
if (fullFrame.size() != sizeof(protocol::CtrlHeader) + header.length) return false;     // 严格相等
*payload = fullFrame.data() + sizeof(protocol::CtrlHeader);
*length  = header.length;
```

逐项核实任务书列出的三个潜在 bug：

| 潜在 bug | 核实结果 |
|---|---|
| **长度校验不足** | ✅ 已覆盖。`decodeCtrlHeader` 内置 `length <= CTRL_MSG_MAX_SIZE-3`（`protocol_codec.cpp:205`），再叠加 `fullFrame.size() == 3+header.length` 的**双向严格相等**，多/少字节均拒绝 |
| **空指针** | ✅ 安全。`fullFrame` 是 `const std::vector&`，`size>=3` 故 `.data()` 有效；空负载时 `payload = data()+3`（one-past-end，合法）且 `length=0`，下游 `encodeCtrlFrame` 的 `if (length>0 && payload!=nullptr)` 保护使其不被解引用（`protocol_codec.cpp:190`） |
| **payload 生命周期** | ✅ 安全。`payload` 指向 `fullFrame` 内部，`fullFrame` 在 `sendControlMessage` 返回前一直有效；传输层**立即**完成编码（`usb_transport.cpp:199`），不保存指针 |

所有 4 个发送点都经 `sendCtrlFrame`（`session.cpp:527, 630, 643` + shutdown 的 `sendControlMessage(nullptr,0)`），**无绕过 strip 的漏网点**。

`shutdown()` 的 DISCONNECT 走 `sendControlMessage(type, nullptr, 0)`（`session.cpp:1193`），线格式为 3 字节纯头，与 Android `PC_CTRL_PAYLOAD_LENGTHS[DISCONNECT]==0`（`AoaConnection.kt:87`）匹配，**能被正确解复用**。✅

### B3. 额外发现的 B 类隐患

**B-1（Minor）双重编解码的脆弱间接。** 路径是 `encodeXxx → stripCtrlHeader → sendControlMessage → encodeCtrlFrame` 的"编码→拆头→再编码"。当前**完全正确**，但靠 `session.cpp:8-13` 的注释契约维持：若日后有人把 `codec::encodeXxx()` 结果直接丢给 `sendControlMessage()`，会产生 `[Type][Len][Type][Len][payload]` 双头帧且**不报错**（`decodeCtrlHeader` 仍能解出长度）。建议传输层新增 `sendControlRaw(type, fullFrame)` 消除误用面。

**B-2（Minor）`sendCtrlFrame` 未校验头部 type 与传入 type 一致。** `session.cpp:527-539` 的 `type` 形参与 `fullFrame` 头部 type 独立，不一致时被静默接受（`stripCtrlHeader` 只提取 payload）。当前所有调用点一致，建议加断言。

**B 部分结论：编码方向完全正确，`stripCtrlHeader()` 无误，无长度校验/空指针缺陷。** 任务书担心的"最容易出错"的点，实现是干净的。

---

## 3. C. 输入模块审查

### C-1 状态变更记录（重要）

| 时点 | 状态 |
|---|---|
| 审查开始（15:22） | ❌ **完全未接入**：session 不 include、CMake 不链接、`onControlMessage` 仅计数 |
| 审查结束时（15:44） | ✅ **已接入**：`session.h:59` include；`session.cpp:122-166` 跨线程队列；`app/CMakeLists.txt:48-56,76` 链接 `uss_input` |

当前接入设计（`session.h:200-214`、`session.cpp:122-166`）**正确满足**了 `input_injector.h:16-17` 的"Initialize 与 Inject 必须同线程"约束：

- worker 线程：`onControlMessage` 只 `codec::decodeXxx` 后 `inputEventQueued()` 入队（`session.cpp:1015-1060`），**不做注入**；
- 主线程：`run()` 每轮开头 `drainInputQueue()`（`session.cpp:694`），批量 swap 取出后注入；
- 队列有 256 上限且超限丢最旧（`session.cpp:127-132`），防内存无界增长；
- `inputInjector_.Initialize()` 在 `initCapture()` 内主线程执行（`session.cpp:392-426`），`shutdown()` 里 `CancelAllTouches()` + `Shutdown()`（`session.cpp:1201-1204`）。

**这是一个设计正确的接入**，线程亲和性这个最难的坑处理对了。

### C1. 公开接口可用性 — ✅ 良好

```cpp
InjectStatus Initialize(const InjectorConfig&);
InjectStatus Initialize(InjectorBackend, const InjectorConfig&);
bool         UpdateTargetRect(const RECT&);
InjectStatus InjectTouch(const protocol::TouchEvent&);
InjectStatus InjectStylus(const protocol::StylusEvent&);
InjectStatus InjectScroll(const protocol::ScrollEvent&);
InjectStatus CancelAllTouches();
InjectStatus EnableMouseFallback();
```

- 入参直接用已解码的 `protocol::*Event`，**与 `codec::decodeXxx` 的产出天然对接**，调用方无需关心字节布局。✅
- `InjectStatus` 带 `operator bool`（`input_injector.h:141`），两种判断写法均可用。✅
- `Backend()` 让调用方感知是否降级到鼠标。✅
- 新增工具链能力探测（`input_injector.h:55-71`）：缺合成指针 API 时降级为 `Unsupported` 而非编译失败，提升了可移植性。✅

### C2. 坐标映射（归一化 → 目标 RECT，含多显示器偏移）— ✅ 正确

`CoordinateMapper::ToPixel`（`input_injector.cpp:192-215`）：

```cpp
int px = m_rect.left + lroundf(nx * (width - 1));   // 偏移 + 归一化
if (px < m_rect.left)      px = m_rect.left;
if (px > m_rect.right - 1) px = m_rect.right - 1;   // 双重钳制
```

- **多显示器偏移处理正确**：用 `*(width-1)` 而非 `*width`，结果叠加 `rect.left/top`，`(0,0)→left/top`、`(1,1)→right-1/bottom-1`，与头文件契约（`input_injector.h:90`）一致。✅
- `SetTargetRect` 拒绝退化矩形（`:183-186`）。✅
- `ClampFloat` 处理 NaN（`!(v==v)→lo`，`:82`），避免 `lroundf(NaN)` 的 UB。✅
- `ToAbsolute65535`（`:217-239`）正确区分 `MOUSEEVENTF_ABSOLUTE` 的 0..65535 **虚拟桌面**语义，配套 `MOUSEEVENTF_VIRTUALDESK`（`:159`）—— 多显示器鼠标降级的经典坑，实现正确。✅

### C3. `actionIndex` 语义 — ✅ 正确

对照 Android 生产端：`TouchCollector.kt:100` 送 `actionIndex = event.actionIndex`，`pointerCount = contacts.size()`（即**全部**指针）。消费端（`input_injector.cpp:536-540`）：

```cpp
const bool isUp       = actUp || actCancel || (actPUp && i == actionIndex);
const bool isDownIntent = actDown || (actPDown && i == actionIndex);
```

语义映射正确：`POINTER_DOWN` 时只有 `actionIndex` 那个触点走 DOWN（新触点 `FindSlot` 失败 → `!wasActive` → `DOWN|NEW`，`:609-613`），其余走 UPDATE；`POINTER_UP` 时只有该触点 UP，其余 UPDATE。✅

- `actionIndex` 越界校验存在（`:518-520`，用的是截断后 `count`，一致）。✅
- `count==0` 且 `UP/CANCEL` → `CancelAllTouches()`。✅

### C4. pressure 0-1024 换算 — ✅ 正确

```cpp
inline UINT32 PressureToWin32(float normPressure) {       // :90-93
    const float clamped = ClampFloat(normPressure, 0.0f, 1.0f);
    return static_cast<UINT32>(lroundf(clamped * 1024.0f));
}
```

- 量程 **0-1024 正确**（不是 0-65535），`POINTER_TOUCH_INFO.pressure` 与 `POINTER_PEN_INFO.pressure` 官方均如此（`:14-24` 引证准确）。✅
- NaN/越界先钳制再乘，无 UB。✅
- 触摸路径"压感为 0 时用默认 512"（`:598`）与官方默认值一致，避免 Android 不报压感时触摸被判无效。✅
- 笔路径 `pen.penMask` 声明 `PRESSURE|TILT_X|TILT_Y|ROTATION`（`:793`），字段才生效，配套正确。✅
- `rotation` 走 `AngleToWin32`（0-359 回绕，`:110-118`）、`tiltX/Y` 走 `TiltToWin32`（-90..+90，`:121-124`），量程均正确。✅

### C5. `InitializeTouchInjection` 只能成功一次 — ✅ 已处理

```cpp
bool g_touchInjectionReady = false;      // :167
if (!g_touchInjectionReady) {            // :315
    if (!::InitializeTouchInjection(maxCount, config.touchFeedbackMode)) { ... }
    g_touchInjectionReady = true;        // 仅成功才置位
}
```

进程级静态标志 + 仅成功后置位，`Shutdown()` 不重置（与"进程级配置、无反初始化 API"语义一致，`input_injector.h:196` 注释准确）。`maxCount` 两级钳制到 `[1,256]` 且不超 `kMaxSlots=64`（`:279-284` + `:316-318`）。✅

---

## 4. D. 潜在运行时问题

### D1. 线程安全 / 数据竞争

**正确的部分 ✅**

- `stopRequested_`/`linkUp_`/`needsHandshake_`/`forceIdr_`/`pendingEncoderRebuild_`/`pendingPipelineRebuild_`/`pendingBitrateBps_`/`inputEventCount_` 全为 `std::atomic`（`session.h:161-167, 198`）。✅
- `inputQueue_` 由 `inputQueueMutex_` 保护（`session.cpp:126, 142`）。✅
- `handshakeResponse_`+`handshakeReceived_` 在 `handshakeMutex_` 下读写。✅
- `capture_`/`encoder_` 只在主线程访问；worker 线程**未触碰**，守住两模块"非线程安全"约束（`dxgi_capture.h:11`、`nvenc_encoder.h:21`）。✅
- worker 回调里 `sendHeartbeat()` → `sendControlMessage()` 的**重入安全**：`sessionLoop` 在调 handler 前已释放 `handlerMutex_`（`usb_transport.cpp:328-332` 嵌套作用域），`sendControlMessage` 只取 `sendMutex_`，无锁嵌套死锁。✅
- `setControlHandler([this]{...})` 的 `this` 生命周期安全：`~Session()` → `shutdown()` → `transport_.disconnect()` join worker，先于成员析构。✅

**问题项见 M-1、M-3。**

### D2. 帧释放：`ReleaseFrame()` 是否覆盖所有分支 — ✅ **完全覆盖，无泄漏**

对 `AcquireFrame` 返回 `Ok`（已持有帧）之后的**每一条**路径逐一穷举：

| 路径 | 位置 | ReleaseFrame |
|---|---|---|
| `FrameUnchanged`（静态帧） | `session.cpp:788-794` | ✅ `:791` |
| `AccessLost` | `:795-806` | ✅ 无需（`AcquireFrame` 在置 `m_frameAcquired=true` **之前**返回，`dxgi_capture.cpp:296-301`；入口另有防御 `:276-279`） |
| `NoFrame` / `NotInitialized` | `:785-787, 807-811` | ✅ 无帧持有 |
| `Error` | `:812-820` | ✅ 无帧持有 |
| 分辨率变化 → 重建 | `:824-832` | ✅ `:829` |
| 编码失败 | `:837-850` | ✅ `:840`（先释放再重建） |
| 发送成功/失败 | `:854-867` | ✅ `:859` 在 `if (!sent)` **之前**，两条路都释放 |
| 重建管线前 | `rebuildPipeline` `:541` | ✅ 额外防御 |
| 退出 | `shutdown` `:1209` | ✅ |

`ReleaseFrame()` 本身幂等（`dxgi_capture.cpp:364-366` `if (!m_frameAcquired) return;`）。**此项实现质量高于预期。**

### D3. 资源泄漏（COM / 句柄）

- **D3D11 释放顺序正确**：`shutdown()` 先 `encoder_.Destroy()`（`:1208`）再 `capture_.Shutdown()`（`:1210`）—— 编码器持有设备引用与 NVENC 会话，必须先于采集设备销毁。`rebuildPipeline()` 同样先 `encoder_.Destroy()`（`:544`）再 `initCapture`（`:549`）。✅
- `initEncoder` 入口 `encoder_.Destroy()`（`:431`），`Initialize` 内部也 `Destroy()`（`nvenc_encoder.cpp:264`），双重幂等保护。✅
- `main.cpp` 的 `CommandLineToArgvW` 在**全部 12 条** `return` 路径上都有 `::LocalFree(wargv)`（逐条核对无遗漏）。✅
- 未发现新增裸句柄/裸 COM 指针；`m_penDevice` 在 `Shutdown()` 中释放并置空（`input_injector.cpp:375-381`）。✅

### D4. 重连路径：断线重连后握手是否完整 — ✅ **完整**

链路：`onLinkState(Reconnecting/Disconnected)` → `linkUp_=false` + 清 `handshakeReceived_` + `notify`（`session.cpp:1093-1109`）→ 主循环条件等待（`:697-709`）→ 传输层 worker 重新 `tryConnectOnce`（含**重新执行 AOA 握手**，`usb_transport.cpp:271-286`）→ `setState(Connected)` → `linkUp_=true; needsHandshake_=true`（`session.cpp:1084-1091`）→ 主循环重新 `performHandshake`（`:718-730`）→ `pendingEncoderRebuild_` → `rebuildPipeline(false)` → `sendVideoConfig()`+`sendEncoderConfigFrame()`+`forceIdr_`（`:772-778`）。

**握手四要素齐全**：请求/响应往返 ✅、按新 `supportsH265` 重选格式 ✅、重发 VPS/SPS/PPS ✅、强制 IDR 首帧 ✅、`firstFrameSent_` 复位 ✅。**这是实现得相当扎实的一段。**

---

## 5. 问题清单

严重程度：**Critical** = 必现功能缺失/互通故障/失控行为，阻断联调；**Major** = 明显缺陷或集成陷阱，需修复后交付；**Minor** = 局部瑕疵，不阻断；**Info** = 提示。

> **修复状态跟踪**：本报告出具后，lead 已确认**即刻修复**其中 5 项 —— **C-2**（心跳回环，改为只记录不回发）、**M-1**（补 `/utf-8`）、**M-2**（补 `add_subdirectory`）、**M-3**（`bitrateBps_` 改 `std::atomic`）、**M-4**（校验采集纹理格式）。下列问题描述保留修复前的代码定位与推演，供复核比对。M-5 ~ M-9 与全部 Minor/Info 项待后续处理。

### Critical

#### C-1 ✅【已修复 — lead 于审查期间补入】输入注入模块未接入

**变更前**：`session.cpp` 仅对输入事件计数（`inputEventCount_.fetch_add(1)`），`app/CMakeLists.txt:62-66` 只链接 `uss_codec`+`uss_transport`，`windows/CMakeLists.txt` 无 `add_subdirectory(input)` —— 触摸事件 100% 静默丢弃。原代码注释即写"该模块尚未接入本层"。

**变更后（当前基准，由 lead 补入）**：`session.h:59` include `input_injector.h`；`session.h:200-214` 增加跨线程输入队列；`session.cpp:122-166` 实现 `inputEventQueued`/`drainInputQueue`；`session.cpp:392-426` 在主线程初始化注入器；`session.cpp:1015-1060` 四类事件解析入队；`session.cpp:694` 主循环每轮 drain；`app/CMakeLists.txt:48-56,76` 链接 `uss_input`。

**状态：已修复，且线程模型设计正确**（见 §3 C-1 详解）。**遗留**：`windows/CMakeLists.txt` 仍无 `add_subdirectory`，靠 `app/CMakeLists.txt:48-56` 回退路径引入，见 M-2。

#### C-2 HEARTBEAT 必现无限回环（控制通道消息风暴）

**位置**：`session.cpp:962-973`（Windows）+ `android/.../service/ScreenService.kt:292-300`（Android）

Windows 接**任何** HEARTBEAT 都无条件回发：

```cpp
// session.cpp:962-973
case protocol::CtrlMsgType::HEARTBEAT: {
    protocol::Heartbeat peerHeartbeat{};
    if (codec::decodeHeartbeat(data, length, peerHeartbeat)) {
        static_cast<void>(peerHeartbeat);   // 解析了但完全没看 direction
    }
    if (!sendHeartbeat()) { LogWarn("回复心跳失败"); }
    break;
}
```

Android 侧同样无条件回复：

```kotlin
// ScreenService.kt:292-300
private fun handleHeartbeat(payload: ByteArray) {
    ProtocolCodec.decodeHeartbeat(payload) ?: return
    aoa.sendFrame(ProtocolCodec.encodeHeartbeat(Heartbeat(timestamp=..., direction = 1)))
}
```

**推演**：W 发 HB(0) → A 回 HB(1) → W 收到后回 HB(0) → A 再回 HB(1) → …… **两端互为"回执的回执"，形成不衰减的无限回声**，仅受 USB 往返时间节流。叠加 `heartbeatLoop` 每 2 秒的定时心跳（`session.cpp:1120-1136`），控制通道被心跳帧持续占满，独占 `sendMutex_`（与视频帧发送互斥，`usb_transport.cpp:170, 204`），造成吞吐抖动与日志刷屏；若设备只有单个 Bulk OUT，还会与视频帧争抢同一端点。

`Heartbeat.direction` 字段（`uss_protocol.h:140`）存在正是为打断此回声，但两端都没用它判定。

**修复（只改 Windows，符合"既有模块不可改"）**：Windows 侧**不再无条件回发**。最稳妥是"收到仅记录、不回发"（两端本就各有周期性心跳：W 2s / A 5s）；或"仅当 `peerHeartbeat.direction==0` 才回发"。**仅修 Windows 一侧即可打断环路**（Android 对 W 心跳的单次回复不会自持）。

### Major

#### M-1 `app` 构建缺 `/utf-8`，MSVC 中文代码页下会编译失败

**位置**：`windows/app/CMakeLists.txt:105-112`（无 `target_compile_options`）

`session.cpp`/`main.cpp` 是**无 BOM UTF-8**（已实测首字节 `47 42 42`），含大量中文字面量（如 `main.cpp:334`、`session.cpp:366-369`）。MSVC 对无 BOM 源文件默认按**系统 ANSI 代码页**（中文 Windows=CP936）解析，UTF-8 中文被误读，典型后果 `C2001: 常量中有换行符`/`C2143` 编译失败，或 `C4819` 警告 + 字符串乱码。

对比 `windows/input/CMakeLists.txt:78-80` **已正确处理**：

```cmake
if(MSVC)
    target_compile_options(uss_input PRIVATE /utf-8 /W4)
endif()
```

**修复**：`app/CMakeLists.txt` 补同样三行（建议 `capture`/`encoder`/`transport` 一并补齐，属既有工程共性问题）。

#### M-2 无聚合构建入口，`uss_app.exe` 不会由顶层构建产出

**位置**：`windows/CMakeLists.txt`（全文无任何 `add_subdirectory`）、`app/CMakeLists.txt:8`、`input/CMakeLists.txt:10-11`

- `app/CMakeLists.txt:8` 注释声称"由 windows/CMakeLists.txt 通过 add_subdirectory(app) 引入"，但顶层**没有任何 `add_subdirectory`**（已 grep 确认）；
- `input/CMakeLists.txt:10-11` 同样声称"由上层引入"，上层同样没有。

结果：`cmake -B build -S windows && cmake --build build` 只产出 `uss_codec.lib`+`uss_transport.lib`，**不产出 `uss_app.exe`**。单独 `cmake -S windows/app` 会走 `app/CMakeLists.txt:30-56` 回退路径补 `add_subdirectory(..)`，而该路径会**重复进入 `windows/CMakeLists.txt:19` 的 `project()`**，CMake 告警且 `USS_NVENC_SDK_DIR`/`USS_ENABLE_NVENC` 缓存变量在嵌套 `project()` 作用域易踩坑。

**修复**：`windows/CMakeLists.txt` 末尾加 `add_subdirectory(input)` + `add_subdirectory(app)`；两个子目录 CMake 的"独立构建"回退分支加 `if(NOT TARGET ...)` 守卫。

#### M-3 `bitrateBps_` 跨线程数据竞争

**位置**：写 `session.cpp:735`（主线程 `run()`）、读 `session.cpp:1000`（worker 线程 `onControlMessage` 的 BITRATE_ADAPT 日志）

```cpp
// session.h:184
uint32_t bitrateBps_ = 0;    // 普通 uint32_t，非原子、无互斥
```

`onControlMessage` 在 transport worker 线程执行（`session.h:27` 明确），其中 `session.cpp:1000` 读 `bitrateBps_` 拼日志，与主线程 `:735` 的写构成无同步并发读写 —— 按 C++ 内存模型是 **UB**。实际危害目前限于日志数值可能撕裂/陈旧，但这是真实 data race，且是"未来一旦有人在回调里用该值做控制决策就会出事"的隐患。

**修复**：改 `std::atomic<uint32_t>`，或该处改读 `pendingBitrateBps_.load()`。

#### M-4 未校验采集纹理格式，HDR/非 BGRA 桌面会静默黑屏

**位置**：`session.cpp:782-859`（`frame.format` 从未被读取）

`NvencEncoder::CreateInputTexture()` 固定创建 `DXGI_FORMAT_B8G8R8A8_UNORM`（`nvenc_encoder.cpp:212`），`Encode()` 用 `CopyResource` 拷贝（`:360`）。D3D11 的 `CopyResource` **要求源/目的格式完全一致**，不一致时失败且**不返回错误给调用方**（仅 debug layer 报）。而 `Encode()` 只校验宽高（`:354-357`），**不校验格式**。

session 拿到 `CapturedFrame.format`（`dxgi_capture.h:76`，填充于 `dxgi_capture.cpp:353`）却完全没用。启用 HDR 的桌面可能返回 `R16G16B16A16_FLOAT`，此时 CopyResource 失效 → 编码器产出全黑或花屏，**而日志一切正常、无任何错误码**，是最难排查的一类故障。

**修复**：在首次 `Ok` 帧处断言 `frame.format == DXGI_FORMAT_B8G8R8A8_UNORM`，不满足则明确报错退出（或走色彩转换路径）。

#### M-5 输入模块 `targetRect` 来源脆弱：`EnumDisplaySettingsW` 失败时静默退化为原点矩形

**位置**：`session.cpp:392-426`

```cpp
RECT target{};
target.left = 0; target.top = 0;
target.right  = (LONG)videoWidth_;
target.bottom = (LONG)videoHeight_;
if (!opts_.monitorName.empty()) {
    DEVMODEW dm{};
    if (EnumDisplaySettingsW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm)) {
        target.left = dm.dmPosition.x;  ...          // 成功: 用真实桌面偏移
    }
    // 失败: 不报错, 静默保留 (0,0)-(w,h)
}
```

问题：当 `--monitor` 指定的是**非主显示器**且 `EnumDisplaySettingsW` 失败时，`target` 会静默变成 `(0,0)-(w,h)` —— 归一化坐标会被映射到**主显示器左上角区域**，而采集的却是副屏。表现为"触摸能生效但打在主屏上"，极难排查。

另外，未指定 `--monitor`（主显示器）时也走 `(0,0)-(w,h)`，这在主显示器确实位于虚拟桌面原点时正确，但若用户把主显示器放在非原点（Windows 允许），也会错位。

**修复**：`EnumDisplaySettingsW` 失败时应 `LogWarn` 并置 `inputInjectorReady_=false`（宁可不注入，也不要注入到错误位置）；未指定显示器时也应从 `DxgiCapture::EnumMonitors()` 取 `primary` 的 `desktopRect`（`dxgi_capture.h:47` 已提供该字段）。

#### M-6 `rcContact` 未钳制到虚拟桌面边界，屏幕边缘触摸可能整帧被拒

**位置**：`input_injector.cpp:127-134`（`MakeContactRect`）、`:592-602`、`:627-628`

```cpp
inline RECT MakeContactRect(POINT center, int halfSize) {   // :127-134
    rc.left   = center.x - halfSize;    // 可能为负（触摸左/上边缘）
    rc.top    = center.y - halfSize;
    rc.right  = center.x + halfSize;    // 可能超出桌面右下角
    rc.bottom = center.y + halfSize;
}
```

坐标点本身做了双重钳制（`ToPixel:207-210`），但 `rcContact` 由 `MakeContactRect(px, half)` 直接生成，`half` 最小为 1（`:593`），**触点矩形会越出目标显示器/虚拟桌面边界**。`InjectTouchInput` 对 `rcContact` 越界的处理文档未明确保证；一旦整帧被拒（`ERROR_INVALID_PARAMETER`），`PushTouchFrame` 返回失败、槽位不更新（`:653-656`），用户会感到**屏幕边缘（滚动条、任务栏、四角）触摸"失灵"**。

**修复**：`MakeContactRect` 内钳制到 `SM_XVIRTUALSCREEN..SM_CXVIRTUALSCREEN` 范围（与 `FillAbsoluteMove:151-154` 已有取法一致）。

> 注：越界是否真被系统拒绝需硬件实测确认；若实测通过可降级为 Info，但钳制代价为零，建议直接加。

#### M-7 笔注入在 API 成功前就改写 `m_penInContact`，失败后状态机错乱

**位置**：`input_injector.cpp:762-780`（改状态）、`:807-811`（才注入）

```cpp
if (isDown || (isMove && m_penInContact) || ...) {
    if (!m_penInContact) { flags |= DOWN|NEW; } else { flags |= UPDATE; }
    m_penInContact = true;          // :770 ← 注入之前就置位
} else if (isUp || isCancel) {
    m_penInContact = false;         // :775
}
...
if (!::InjectSyntheticPointerInput(m_penDevice, &typeInfo, 1)) {   // :808
    return InjectStatus{ ApiFailure, ... };   // :810 失败，但状态已改
}
```

一旦注入失败，`m_penInContact` 已变，下一帧会据此发出**没有前序 DOWN 的 UPDATE** 或**重复 DOWN**，被 API 连续拒绝 → 笔输入失效，直到外部重置。

对比触摸路径处理**是正确的**：`InjectTouchEvent` 明确"注入成功后才释放抬起触点的槽位"（`:660-665`），失败时不改状态（`:653-656`）。笔路径应照此对齐：先算标志到局部变量，注入成功后再提交 `m_penInContact`。

#### M-8 `MouseButton`/`InjectMouseFromTouch` 先改状态再发送

**位置**：`input_injector.cpp:842-845`、`:896-907`

```cpp
InjectStatus InputInjector::MouseButton(bool down) {
    m_mouseButtonDown = down;   // :844 先改
    ...
    return SendMouseInputs(&in, 1);   // 失败也不回滚
}
```

`SendInput` 失败（UIPI 拦截等）后状态与系统真实状态不一致，后续 `wantDown/wantUp` 判断全部偏移。与 M-7 同类问题，修复方式一致：成功后提交状态。

> 说明：该缺陷影响面小于 M-7（鼠标后端只是降级路径），故与 M-7 分列但仍归 Major。

#### M-9 `rebuildPipeline` 与 `shutdown` 之外，编码器被重复重建的逻辑瑕疵

**位置**：`session.cpp:741-779`

`pendingPipelineRebuild_` 与 `pendingEncoderRebuild_` 同时为真时，先处理管线重建（`exchange(false)` 清一个）后 `continue`，下一轮再处理编码器重建 → **编码器被连建两次**（管线重建内部 `rebuildPipeline(true)` 已含 `initEncoder`）。虽功能正确（多花几十毫秒），但会在日志中出现莫名其妙的二次"正在重建编码器"。

**修复**：管线重建分支里顺带 `pendingEncoderRebuild_.store(false)`。

### Minor

| 编号 | 位置 | 问题 | 说明 |
|---|---|---|---|
| m-1 | `session.cpp:835` | `forceIdr_` 被 `exchange(false)` 消费后若 `Encode` 失败，该 IDR 请求**丢失**（失败路径 `:837-850` 不重新置位） | 影响：对端请求 IDR 后若恰遇编码失败一次，需再等一次请求。修复：失败分支补 `forceIdr_.store(true)` |
| m-2 | `session.cpp:1166-1170` | `shutdownDone_` 只在 `shutdown()` 置位、`start()` **不重置**。若某次 `start()` 失败（内部已 `shutdown()`）后重试 `start()`，后续 `shutdown()` 全部直接 return，**心跳线程/传输不释放** | 当前 `main.cpp` 不重试故未暴露。修复：`start()` 开头 `shutdownDone_=false;` |
| m-3 | `input_injector.cpp:167, 315-326` | `g_touchInjectionReady` 是**进程级**全局，但 `maxTouchPoints` 是**实例级**。第二个实例要求更大 `maxCount` 时静默沿用首次值，`pointerId` 超出已注册范围 → `ERROR_INVALID_PARAMETER` | 修复：记录首次注册的 `maxCount`，各实例统一收敛 |
| m-4 | `input_injector.cpp:566-570` | UP 帧用 `POINTER_FLAG_UP \| POINTER_FLAG_INRANGE`（停在 hover 态）。触摸结束更宜用**纯 `POINTER_FLAG_UP`** 完全退出 range，否则同 `pointerId` 复用时 range 状态可能与新 DOWN 冲突 | 触摸语义存疑建议实测；`CancelAllTouches` 用 `UP\|CANCELED`（`:683`）是正确的 |
| m-5 | `input_injector.cpp:302-304` | `EnableMouseFallback()` 永不失败（`:366-371` 无条件 Ok），`Initialize` 中"连鼠标都失败"分支是**死代码**，注释亦不成立 | 无害，可简化 |
| m-6 | `input_injector.cpp:536-540, 609-613` | `TouchAction::DOWN` 未清空既有槽位；若上一手势漏了 UP，残留槽位会让新 DOWN 自愈成 UPDATE 而非全新起点 | 自愈方向正确，但 `DOWN` 语义上应视为"全部触点复位"。可考虑 `actDown` 时先 `ResetSlots()` |
| m-7 | `session.cpp:1120-1136` | `heartbeatLoop` 整个循环期间**持有 `heartbeatMutex_`**，包括锁内执行最长 `ioTimeoutMs=1000ms` 的 USB 写 | 未致死锁（`requestStop` 只 notify 不取锁），但持锁做 I/O 是反模式且有 notify 丢失窗口。修复：只在 `wait_for` 期间持锁 |
| m-8 | `session.cpp:797-805` | `AccessLost` 是锁屏/模式切换的**正常事件**（`dxgi_capture.h:66` 注明内部已自动重建），却计入 `captureErrors` 并可能触发整条管线重建（阈值 10） | 建议 AccessLost 独立计数或不计数 |
| m-9 | `session.cpp:917-923` | `logStats` 同时打印"本窗口"值（`statsFrames_`/`statsBytes_`/`statsSkipped_`）与"累计"值（`statsTotalFrames_`/`statsIdr_`），文案未逐项标注 | 长期运行后易误读 |
| m-10 | `input_injector.h:180-181` | `kTouchPressureMax`/`kPenPressureMax` 声明后**从未使用**（`PressureToWin32` 用字面量 `1024.0f`） | 死代码，建议实参化 |
| m-11 | `session.cpp:56` | `std::printf("[%02u:...]", st.wHour, ...)`：`SYSTEMTIME.wHour` 是 `WORD`，整型提升为 **`int`**，而 `%u` 期望 `unsigned int` | MSVC 上无害，严格来说是形参类型不匹配。改 `%02hu` 或强转 `unsigned` |

### Info

| 编号 | 内容 |
|---|---|
| i-1 | `stripCtrlHeader` 的"编码→拆头→再编码"是刻意但脆弱的间接（见 B-1）。当前正确，建议传输层补 `sendControlRaw(type, fullFrame)` |
| i-2 | `BITRATE_ADAPT`（`session.cpp:989-1003`）当前**无生产者**：Android `ScreenService` 只发 HANDSHAKE_RESPONSE/HEARTBEAT/REQUEST_IDR/ORIENTATION_CHANGE → Windows 侧这段是死代码。但负载格式（前 4 字节 u32 LE）与 Android `PC_CTRL_PAYLOAD_LENGTHS[BITRATE_ADAPT]=4`（`AoaConnection.kt:89`）一致，将来启用可对接 |
| i-3 | `CONFIG_RESPONSE`/`VIDEO_STATS`（`session.cpp:1010-1013, 1066-1068`）未实现处理，与注释"Phase 2 用于码率自适应"一致，属预期留空 |
| i-4 | session 采集的是**物理显示器**而非 IddCx 虚拟屏：`SessionOptions::monitorName` 直接喂 `CaptureConfig::outputName`（`session.cpp:355`），仓库中 `windows/driver/` 目录不存在。故 `HANDSHAKE_REQUEST.screenWidth/Height`（`session.cpp:577-578`）送的是"被采集显示器分辨率"，与协议注释"虚拟屏宽度"（`uss_protocol.h:116`）语义不符。Phase 1 的 IddCx 部分尚未落地 |
| i-5 | `HandshakeResponse.screenWidth/Height` 与 `OrientationChange.screenWidth/Height` 收到后**从未使用**（`session.cpp:581、981` 仅日志），未做宽高比适配，Android SurfaceView 会拉伸显示。横竖屏功能实质未实现 |
| i-6 | stats 未计入配置帧字节（`sendEncoderConfigFrame` `:662-664` 不累加 `statsBytes_`），对吞吐统计影响可忽略 |
| i-7 | 已核实**正确**、无需改动：A1-A5 全部签名匹配；B 部分编码方向与 `stripCtrlHeader` 正确；D2 帧释放在 9 条路径上全覆盖；D4 重连握手四要素齐全；输入模块线程亲和性（跨线程队列方案）设计正确 |

---

## 6. Phase 2 集成状态总结

### 分模块状态

| 模块 / 关注点 | 状态 | 依据 |
|---|---|---|
| **session → DxgiCapture 接口** | ✅ 完全对齐 | A1：7 方法签名 + 6 个 `CaptureStatus` 分支全处理 |
| **session → NvencEncoder 接口** | ✅ 完全对齐 | A2：8 方法签名 + `NvencConfig` 全字段 + 枚举数值映射 |
| **session → UsbTransport 接口** | ✅ 完全对齐 | A3：6 方法签名 + `Config` 字段 |
| **纹理类型传递（采集→编码）** | ✅ 对齐 | A4：`ID3D11Texture2D*` 逐位一致，生命周期正确 |
| **帧标志传递（编码→传输）** | ✅ 对齐 | A5：同为 `FrameFlag` 位域；通过 Android `FLAGS_RESERVED_MASK=0x0F` |
| **控制通道编码方向** | ✅ 正确 | B：`stripCtrlHeader` 长度/空指针/生命周期三项均无缺陷 |
| **视频主链路** | ✅ 逻辑闭环 | `run()` 主循环完整，帧释放全覆盖 |
| **断线重连 + 重新握手** | ✅ 完整 | D4：AOA 重切换 → 重新握手 → 重选格式 → 重发配置帧 → 强制 IDR |
| **输入模块接线（session ↔ input）** | ✅ 已接入且线程模型正确 | C-1：跨线程队列 + 主线程注入，满足线程亲和性约束 |
| **输入模块自身实现质量** | 🟡 4 处缺陷 | 坐标映射/pressure/actionIndex/`InitializeTouchInjection` 一次性限制**均正确**；M-5/M-6/M-7/M-8 需修 |
| **HEARTBEAT 收发** | ❌ **必现无限回环** | C-2 |
| **码率自适应** | 🟡 Windows 侧已写，无对端生产者 | i-2：死代码，待 Android 配合 |
| **横竖屏** | 🟡 仅"收到即重建"，rotation 与屏幕尺寸未使用 | i-5：Phase 2 宣称的"横竖屏"实质未实现 |
| **构建可用性** | ❌ 两处阻断 | M-1（`/utf-8` 缺失）+ M-2（无聚合入口，`uss_app.exe` 不产出） |
| **线程安全** | 🟡 1 竞争 | M-3（`bitrateBps_` data race） |

### 数量统计

- **Critical 1**（C-2 心跳回环；C-1 审查期间已修复）
- **Major 9**（M-1 ~ M-9）
- **Minor 11**（m-1 ~ m-11）
- **Info 7**（i-1 ~ i-7）

### 与既有 `REVIEW.md` 的关系

`REVIEW.md` 的 **M1**（`ControlHandler` payload-only 与 `codec::decode*` 完整帧输入不匹配）**已被 Phase 2 正确解决**：`usb_transport.cpp:334-337` 已改为传完整帧，`session.cpp:848-852` 也按完整帧解码。该项应从遗留问题中划掉。

`REVIEW.md` 的 **M2**（3 字节启发式解复用）属传输层既有设计，Phase 2 新增的 4 种 PC→Android 控制消息（HANDSHAKE_REQUEST=19 / CONFIG_VIDEO=18 / HEARTBEAT=9 / DISCONNECT=0）**全部**在 Android 白名单 `AoaConnection.kt:84-90` 中，未加剧该风险。

---

## 7. 是否可以进入硬件联调

### 判断：**视频链路可以进入硬件联调；Phase 2 整体尚不能视为完成**

#### ✅ 可以立即联调的范围（前提：先打通构建）

**仅限"采集 → 编码 → USB 传输 → Android 解码显示"这一条视频主链路**，理由：

1. 五个接口契约（A1-A5）经逐一比对**零缺陷**；
2. 帧释放 9 条路径全覆盖（D2），长时间运行不会因 DXGI 帧泄漏卡死；
3. 重连握手四要素齐全（D4），插拔鲁棒性有保障；
4. 控制通道编码方向（B）正确，握手/视频配置/断开消息能被对端正确解复用；
5. 崩溃面小：无悬空指针、无 COM 泄漏、`LocalFree` 全路径覆盖。

**联调前必须先解决两项工程阻断**：
- **M-2**：顶层加 `add_subdirectory(input)` / `add_subdirectory(app)`，否则拿不到 `uss_app.exe`；
- **M-1**：`app/CMakeLists.txt` 补 `/utf-8`，否则 MSVC + 中文代码页编不过。

**联调前建议先修两项低代价高收益**：
- **C-2**：心跳回环连接后第一次心跳即触发，会干扰对视频链路的观测与吞吐评估；
- **M-4**：若测试机开了 HDR，会在"日志全绿但画面全黑"上浪费大量时间。

#### ❌ 不建议以"Phase 2 完成"进入硬件联调的范围

| 项 | 原因 |
|---|---|
| **触摸 / 手写笔 / 滚轮注入** | C-1 虽已接入，但 M-5（`targetRect` 来源脆弱，副屏会静默错位到主屏）、M-6（`rcContact` 越界）、M-7/M-8（失败后状态错乱）未修，联调会得到大量"时而有效时而错位"的噪声结论，污染对坐标映射本身的判断 |
| **码率自适应** | i-2：Android 侧无 BITRATE_ADAPT 生产者，属死代码，无观测对象 |
| **横竖屏** | 只触发管线重建，`rotation` 被丢弃、未做宽高比处理（i-5）。需先明确"谁负责旋转"（Android Surface 旋转 or Windows 端预处理） |

#### 建议推进顺序

1. **修 M-2 + M-1** → 让 `uss_app.exe` 能构建出来（阻塞项）；
2. **修 C-2** → 摘掉心跳回环，保证控制通道干净；
3. **修 M-3 + M-9** → 消除 data race 与重复重建；
4. **修 M-4** → 加格式断言，避免 HDR 陷阱；
5. **视频链路硬件联调**：验证 60/120fps、H.265/H.264 回退、分辨率变化重建、拔插重连、静态画面跳过；
6. **修 M-5 + M-6 + M-7 + M-8** → 输入模块健壮性到位；
7. **输入链路硬件联调**：多点触控、边缘/四角、笔压感与倾斜、滚轮、鼠标降级、断线后不残留悬挂触点；
8. **最后**再碰码率自适应与横竖屏（需 Android 侧配合改协议生产者）。

---

## 附：审查方法说明

- **签名比对**：对每个跨模块调用点，同时打开调用方与被调方头文件，逐参数比对**类型、顺序、const 限定、返回值**；对 `enum class` 额外比对底层数值（如 `NvencCodec` vs `protocol::VideoCodec`）。
- **编码方向追踪**：对控制消息做三端闭环核对 —— Windows 发送（`usb_transport.cpp:192-217`）、Windows 接收（`:291-351`）、Android 生产/消费（`ProtocolCodec.kt`、`AoaConnection.kt:187-224`），并对 4 种控制消息逐一确认 `PC_CTRL_PAYLOAD_LENGTHS` 命中。
- **路径穷举**：帧释放按 `AcquireFrame` 返回值 + 后续 9 条分支逐一列表核对；`LocalFree` 按 12 条 `return` 路径逐一核对。
- **文档核实**：`input_injector.cpp` 顶部引用的 9 条 Win32 文档结论（pressure 0-1024、`PT_PEN` maxCount=1、`ERROR_NOT_READY` 重试、`MOUSEEVENTF_VIRTUALDESK` 等）逐条与实现比对，**均与实现一致**，未发现"注释说一套、代码写另一套"。
- **文件编码实测**：字节级读取确认新代码为无 BOM UTF-8（首三字节 `47 42 42`），作为 M-1 判定依据。
- **并发修改应对**：审查期间被审文件被多次修改，本报告已重新读取全部最终版本并逐条复核；初版结论中被修复项（C-1）已在 §3 记录状态变更，被证伪项（原判"握手等待 5 秒停顿"——实际 `condition_variable::wait_for` 在等待期间释放互斥量，**不构成停顿**）已删除。
- **本报告未修改任何代码**，仅输出审查结论。
