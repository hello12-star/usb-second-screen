# USB Second Screen — 协议一致性与跨模块接口审查报告

- **审查人**: reviewer (代码审查子代理)
- **审查日期**: 2026-11-15
- **审查范围**: 协议一致性（`uss_protocol.h` ↔ Windows `protocol_codec` ↔ Android `ProtocolCodec.kt`）、Windows 端头文件/实现接口、Android 端跨模块回调与数据格式
- **原则**: 只做审查, 未修改任何代码

---

## 1. 协议一致性逐结构体核对

以 `protocol/uss_protocol.h` 为权威定义, 对照 `windows/transport/protocol_codec.cpp`（C++ 序列化）与
`android/.../usb/ProtocolCodec.kt`（Kotlin 序列化）逐字段核对。三端均采用**显式逐字节小端编解码**,
不依赖 `#pragma pack` 内存布局, 与平台字节序无关。

| 结构体 | 权威定义（字段顺序 / 大小） | 负载长度 | C++ codec | Kotlin codec | 结论 |
|---|---|---|---|---|---|
| `CtrlHeader` | type u8, length u16 LE | 3B（帧头） | putU8+putU16LE `protocol_codec.cpp:178-194` | `ProtocolCodec.kt:250-260` | ✅ 一致 |
| `HandshakeRequest` | protoMajor u8, protoMinor u8, screenWidth u32, screenHeight u32, refreshRate u32, codec u8, maxBitrate u32 | 19B | `kHandshakeRequestLen=19`, 编解码顺序一致 `protocol_codec.cpp:210-237` | 常量 19, 顺序一致 `ProtocolCodec.kt:290-302` | ✅ 一致 |
| `HandshakeResponse` | protoMajor u8, protoMinor u8, status u8, screenWidth u32, screenHeight u32, density f32, supportsH265 u8, supportsAV1 u8 | 17B | `kHandshakeResponseLen=17`, float 走 `putF32LE` `protocol_codec.cpp:241-270` | 常量 17, `buf.float` `ProtocolCodec.kt:305-332` | ✅ 一致 |
| `Heartbeat` | timestamp u64, direction u8 | 9B | 9B `protocol_codec.cpp:274-291` | 9B `ProtocolCodec.kt:337-349` | ✅ 一致 |
| `VideoConfig` | width u32, height u32, bitrate u32, fps u32, codec u8, lowLatency u8 | 18B | 18B `protocol_codec.cpp:295-320` | 18B `ProtocolCodec.kt:354-377` | ✅ 一致 |
| `OrientationChange` | rotation u16, screenWidth u32, screenHeight u32 | 10B | `putU16LE(rotation)` `protocol_codec.cpp:324-343` | `putShort` / `buf.short and 0xFFFF` `ProtocolCodec.kt:380-397` | ✅ 一致 |
| `TouchContact` | id u32, x f32, y f32, pressure f32, size f32 | 20B/触点 | `kTouchContactLen=20` | `TOUCH_CONTACT_PAYLOAD=20` | ✅ 一致 |
| `TouchEvent` | timestamp u64, action u8, pointerCount u8, contacts[10] | 10 + 20·n | `protocol_codec.cpp:347-404`, 严格校验 `10+20n` | `ProtocolCodec.kt:405-445`, 同样校验 | ✅ 一致（语义缺口见 M3） |
| `StylusEvent` | timestamp u64, action u8, x/y/pressure/tiltX/tiltY/orientation f32×6, buttons u8 | 34B | 34B `protocol_codec.cpp:408-439` | 34B `ProtocolCodec.kt:450-479` | ✅ 一致 |
| `ScrollEvent` | timestamp u64, x/y/hScroll/vScroll f32×4 | 24B | 24B `protocol_codec.cpp:443-466` | 24B `ProtocolCodec.kt:484-505` | ✅ 一致 |
| `VideoFrameHeader` | pts u64, flags u8, size u32 | 13B | `VIDEO_HEADER_SIZE=13` `protocol_codec.cpp:139-174` | `VIDEO_HEADER_SIZE=13` `ProtocolCodec.kt:268-285` | ✅ 一致 |

补充核对：

- **字节序**：所有多字节字段（含 float 位模式）在 C++ 端逐字节 LE 写出（`putU16LE/32/64/F32LE`），
  Kotlin 端统一 `ByteOrder.LITTLE_ENDIAN`，与协议"小端序"约定完全一致。
- **固定负载长度常量**：C++ `kHandshakeRequestLen=19 / kHandshakeResponseLen=17 / kHeartbeatLen=9 /
  kVideoConfigLen=18 / kOrientationChangeLen=10 / kStylusEventLen=34 / kScrollEventLen=24` 与 Kotlin 同名常量、
  以及 `#pragma pack(1)` 结构体实际大小逐一相符。
- **控制帧长度上限**：C++ `decodeCtrlHeader` 校验 `length ≤ 1024-3`（`protocol_codec.cpp:205`），
  Kotlin `decodeCtrlHeader` 同一校验（`ProtocolCodec.kt:245`）；`encodeCtrlFrame` 超限行为不同（见 I1）。
- **枚举值**：`CtrlMsgType / VideoCodec / TouchAction / StylusAction / FrameFlag` 的数值三端逐一相符。
- **AOA 常量**：`usb_device_filter.xml` 的十进制 VID/PID（6353 / 11520–11525）与 `uss_protocol.h`
  十六进制常量换算一致；`<usb-accessory>` 身份字符串与 `aoa_host.h` `AoaAccessoryInfo` 默认值一致。
- **`KEY_EVENT` 宏冲突**：`uss_protocol.h:17-19` 及两个编解码头均防御性 `#undef KEY_EVENT`，处理正确。

**结论：线格式（字段顺序、大小、字节序、负载长度计算）三端完全一致，无协议不一致问题。**
以下问题均为跨模块接口/语义层面。

---

## 2. 问题清单

严重程度定义：**Critical** = 必现的互通/崩溃/数据损坏；**Major** = 明显缺陷或集成陷阱，需修复后集成；
**Minor** = 健壮性/一致性缺陷，不阻塞集成；**Info** = 提示与设计说明。

### Major

#### M1 — Windows 控制回调的 payload-only 数据与 `codec::decode*` 的完整帧输入约定不匹配
- **位置**：`windows/transport/usb_transport.cpp:328-337`（`sessionLoop` 回调，剥离 3 字节帧头）↔
  `windows/transport/protocol_codec.cpp:223-466`（所有 `decode*` 从 `decodeCtrlHeader(data, size, ...)` 起步，要求完整帧）；
  头文件声明见 `usb_transport.h:56-58` 与 `protocol_codec.h:75-77`。
- **描述**：`UsbTransport::ControlHandler` 回调签名
  `void(CtrlMsgType, const uint8_t* payload, uint16_t length)`，`sessionLoop` 传入的是**剥离帧头后的负载**；
  而 `protocol_codec` 的 `decodeTouchEvent / decodeHandshakeResponse / ...` 全部以**含 3 字节帧头的完整帧**为输入
  （内部先调 `decodeCtrlHeader` 并校验 type）。消费方若把回调缓冲直接喂给 `decode*`，首字节（负载内容）会被当作
  type 解析，**校验必然失败、静默返回 false**（例如 TOUCH_EVENT 将永远解不出来）。Android 端没有这个问题：
  `ProtocolCodec.kt` 的 `decode*` 明确以负载为输入（`ProtocolCodec.kt:12-16` 注释），与 `AoaConnection` 的剥离行为对称。
- **建议修复**（任选其一）：
  1. 为 C++ 增加 payload 级解码入口（如 `decodeTouchEventPayload(const uint8_t*, uint16_t, ...)`），`decode*` 保留完整帧语义；
  2. 或将 `ControlHandler` 回调改为传递完整帧（`const uint8_t* frame, uint16_t total`），与 `decode*` 对齐；
  3. 至少在 `protocol_codec.h` 与 `usb_transport.h` 注释中交叉标明该不对称, 并给出推荐用法。

#### M2 — 单字节流解复用依赖启发式规则，存在周期性误判（约每 19 小时一次）与 `BITRATE_ADAPT` 死角
- **位置**：`android/.../usb/AoaConnection.kt:28-38`（设计注释）、`AoaConnection.kt:85-90`（`PC_CTRL_PAYLOAD_LENGTHS` 表）、
  `AoaConnection.kt:191-217`（`readLoop` 解复用）；协议侧 `protocol/uss_protocol.h:99-102`（帧格式无通道标记）。
- **描述**：AOA 配件模式只提供一条双工字节流（1 个 Bulk IN + 1 个 Bulk OUT），
  `UsbTransport::resolvePipes` 在只有 1 个 Bulk OUT 时会让视频与控制共用同一管道（`usb_transport.cpp:140-144` 的 fallback），
  因此 Android 端**必须**从同一条流里区分视频帧（以 PTS 低 3 字节起头）与控制帧（以 `[Type][Length]` 起头）。
  当前判定规则为"Type 属于 PC→Android 类型且 Length 精确等于固定负载长度 → 控制帧，否则按视频帧"：
  1. **PTS 碰撞**：视频帧 PTS 低 3 字节恰好命中 `(0x01,0x13,0x00)/(0x03,0x09,0x00)/(0x04,0x00,0x00)/(0x10,0x12,0x00)`
     四个三元组之一时被误判为控制帧。概率 4/2²⁴ ≈ 2.4e-7/帧，60fps 连续推流约 **每 19 小时发生一次**；
     其中 `(0x04,0x00,0x00)`（1/4 概率）会被误判为 **DISCONNECT** → `aoa.close() + stopSelf()`（`ScreenService.kt:245-248`），
     即服务直接停止；其余碰撞导致字节流失步 → `IOException` → 断连重连。
  2. **`BITRATE_ADAPT` (0x32) 死角**：协议定义为"双向"（`uss_protocol.h:81`），但解复用表只收录了
     HANDSHAKE_REQUEST/HEARTBEAT/DISCONNECT/CONFIG_VIDEO。Windows 端 `UsbTransport::sendControlMessage` 对消息类型
     不做任何限制（`usb_transport.cpp:192-217`），一旦发送 BITRATE_ADAPT 或任何未来新增的 PC→Android 消息，
     Android 将按视频帧解析 → 失步断连。AoaConnection 注释已自知此限制（`AoaConnection.kt:82-84`），但协议两端未闭环。
- **建议修复**：
  1. 协议层：为帧起始增加 1 字节通道/帧类型标记（协议版本升级），或规定视频 PTS 必须置高位模式（如 bit 63 恒 0/1）与控制 type 命名空间隔离；
  2. 或在实现层约定：PC→Android 控制消息**禁止**使用与视频头歧义的编码（当前启发式下 BITRATE_ADAPT 必须补进
     `PC_CTRL_PAYLOAD_LENGTHS` 并固定负载长度）；
  3. DISCONNECT 采用两次确认（收到 0x04 后仍需与上层会话状态核对），避免单次误判即杀死服务；
  4. 误判恢复：失步时优先尝试按视频帧头重同步，而非直接断连。

#### M3 — `TouchEvent` 缺少 actionIndex，POINTER_DOWN/POINTER_UP 无法确定变化的触点
- **位置**：`protocol/uss_protocol.h:183-189`（`TouchEvent` 结构体）；`android/.../input/TouchCollector.kt:117-125`
  （`mapAction` 映射 ACTION_POINTER_DOWN/POINTER_UP）与 `TouchCollector.kt:78-93`（contacts 全量上报）。
- **描述**：Android `MotionEvent` 的 POINTER_DOWN/POINTER_UP 事件中，**抬起/按下的那个触点是 `getActionIndex()` 指定的
  单个触点**，但 `TouchEvent` 只携带 action + 全量 contacts，没有字段告诉 Windows 端"哪个 id 变化了"。
  Windows 侧（消费方）收到 POINTER_UP 时无法确定应移除哪个触点，多指手势（捏合/双指拖动）的触点生命周期跟踪会出错。
  单指场景（DOWN/UP）无歧义。
- **建议修复**：
  1. 协议 `TouchEvent` 增加 `uint8_t actionIndex`（协议版本升级，Windows/Android codec 同步修改）；
  2. 或约定语义：POINTER_DOWN/POINTER_UP 时把变化触点放在 `contacts[0]`（Windows 取首触点）；
  3. 或 Windows 端用"与上一状态 diff、消失即抬起"的推断（可行但滞后一拍，且对丢包敏感，不推荐）。

### Minor

#### m1 — 视频单帧大小限制三处不一致（wire u32 / 8MB / 4MB）
- **位置**：`protocol/uss_protocol.h:227-231`（size u32，无上限）；`ProtocolCodec.kt:213`（`MAX_VIDEO_PAYLOAD = 8MB`，
  `AoaConnection` 解复用拒收 >8MB）；`VideoDecoder.kt:60`（`MAX_INPUT_SIZE = 4MB`）与 `VideoDecoder.kt:259`
  （`frame.data.size > buffer.capacity()` 丢帧）。
- **描述**：4~8MB 的帧可被 `AoaConnection` 正常交付 `feedFrame`，但被解码器容量检查丢弃；
  Windows `encodeVideoFrame` 又接受任意 u32。大码率 4K IDR 帧（NVENC CBR 8Mbps 理论上不易超 4MB，但突发 I 帧可能）
  会触发"丢关键帧 → REQUEST_IDR → 再丢"的循环。
- **建议修复**：统一上限（建议 8MB），`VideoDecoder` 按 `MAX_VIDEO_PAYLOAD` 校验并把 `KEY_MAX_INPUT_SIZE` 提到同一值；
  Windows 端 `sendVideoFrame` 加同样的上限检查并在超限时强制插入分片或降码率。

#### m2 — `VideoDecoder` 静默降级 H.264 与实际码流 codec 可能不一致
- **位置**：`VideoDecoder.kt:114-128`（HEVC 失败自动改用 AVC 解码器）；`ScreenService.kt:319-332`（`maybeStartDecoder` 按
  `videoCodec` 选 MIME）。
- **描述**：若设备无 HEVC 解码器而 Windows 仍按 CONFIG_VIDEO/HANDSHAKE_REQUEST 声明的 H.265 推流，
  Android 会创建 AVC 解码器去解 H.265 Annex-B → 持续解码错误。`HandshakeResponse.supportsH265` 已正确上报能力，
  依赖 Windows 端自觉切换，但 Android 侧没有兜底校验（如 `decoder.activeMime` 与 `videoCodec` 不符时拒绝启动/上报）。
- **建议修复**：降级发生时回发 `CONFIG_RESPONSE`（status=error）或 `BITRATE_ADAPT` 协商改用 H.264；
  `maybeStartDecoder` 在 `decoder.activeMime` 与请求 MIME 不符时记录并通知 Windows。

#### m3 — DISCONNECT 帧与连接关闭存在竞态，离场帧可能发不出去
- **位置**：`ScreenService.kt:144-149`（ACTION_DISCONNECT：`sendFrame(encodeDisconnect())` 后立即 `aoa.close()`）、
  `ScreenService.kt:157-168`（onDestroy 同样模式）；`AoaConnection.kt:180-183, 246-260`（`close()` 直接关闭流并清空队列）。
- **描述**：`sendFrame` 只是入队，写线程异步发送；`close()` 立刻 `closeQuietly()` 关闭 `FileOutputStream`/`pfd`，
  写线程可能尚未取出该帧，DISCONNECT 丢失（Windows 端只能靠 EOF/超时发现断开）。
- **建议修复**：`AoaConnection` 提供带排空语义的关闭（如 `close(flush=true)`：入队毒丸**在**待发帧之后并 join 写线程限时等待），
  或 ScreenService 先等待写队列清空再 `close()`。

#### m4 — `NvencEncoder::Flush` 在队列已排空时不产生 END_OF_STREAM 帧
- **位置**：`windows/encoder/nvenc_encoder.cpp:400-430`（`tailPackets.back().flags |= kFlagEndOfStream` 仅在非空时执行）。
- **描述**：若 EOS 时无残留码流，`tailPackets` 为空，END_OF_STREAM 标志无处安放，Android 端 `VideoDecoder`
  永远收不到 `BUFFER_FLAG_END_OF_STREAM`（`VideoDecoder.kt:274-276, 306-308`），流结束只能靠断连感知。
- **建议修复**：队列为空时构造一个 `flags = END_OF_STREAM`、`data` 为空的尾包（协议允许 size=0）；
  或由调用方在 Flush 后统一发 END_OF_STREAM 帧。

#### m5 — `AoaHost::bulkWrite` 同步完成路径未校验 `transferred == length`
- **位置**：`windows/transport/aoa_host.cpp:578-609`（仅异步路径 `transferred != length` → Error；同步成功路径直接 Ok）。
- **描述**：`WinUsb_WritePipe` 同步返回 TRUE 时同样存在短写可能，当前不校验会把短写当成功，破坏"字节流与协议逐字节一致"的前提。
- **建议修复**：同步路径补充 `transferred != length → AoaIoResult::Error`。

#### m6 — `MainActivity.dispatchTouchEvent` 在服务连接期间吞掉全部触摸，UI 按钮不可用
- **位置**：`MainActivity.kt:240-247`；`TouchCollector.kt:64-106`（`onTouchEvent` 对映射成功的动作恒返回 true）。
- **描述**：service 非空时所有 MotionEvent（包括落在"断开副屏"按钮/状态栏上的）都被 TouchCollector 消费并钳制归一化后
  回传 Windows，子 View 收不到任何触摸 → 连接后按钮无法点击；对 Windows 而言还会收到落在 UI 装饰区的伪触点。
- **建议修复**：仅当事件命中 `videoSurface` 区域（或经 `videoSurface.dispatchTouchEvent` 未消费）时才转发；
  或把触摸转发下沉到 `VideoSurfaceView.onTouchEvent`。

#### m7 — 版本协商未实现：`HandshakeResponse.status` 恒为 0
- **位置**：`ScreenService.kt:256-276`（`handleHandshake` 不校验 `request.protoMajor`，status 硬编码 0）。
- **描述**：协议定义 `status: 1 = version mismatch`（`uss_protocol.h:128`），但实现永不产出；
  Windows 端（仓库内无会话层代码）也无处核对版本。主版本不匹配时会静默按 v1 解析。
- **建议修复**：`handleHandshake` 比较 `request.protoMajor != PROTOCOL_VERSION_MAJOR` 时回 `status=1` 并拒绝后续视频流。

#### m8 — `VideoDecoder.stop()` 与解码线程存在限时 join 竞态
- **位置**：`VideoDecoder.kt:197-217`（`join(1000)` 超时后仍 `decoder.stop()/release()`）；
  并发调用点：`ScreenService.onDisconnected`（USB I/O 线程）与 `detachDisplay`（主线程）。
- **描述**：join 超时（解码线程阻塞在 10ms 的 dequeue 上通常不会, 但 onDecoderError 回调链较长时可能）后释放 codec,
  解码线程仍持有局部 `decoder` 引用继续 dequeue → IllegalStateException 兜底捕获但会触发虚假 `onDecoderError`；
  两个线程并发调用 `stop()` 也未互斥。
- **建议修复**：`stop()` 加互斥锁；join 超时后先置 `codec = null` 并让解码线程自行释放（或二次 join）。

### Info

#### I1 — encode 超限行为不对称
`ProtocolCodec.encodeCtrlFrame`（Kotlin）用 `require` 抛 `IllegalArgumentException`（`ProtocolCodec.kt:251-253`）；
C++ `encodeCtrlFrame` 返回空 vector 由调用方判定（`protocol_codec.cpp:184-186`）。两端调用方均已防护
（`AoaConnection.sendControl` 预检、`UsbTransport::sendControlMessage` 判空），不构成缺陷，但移植代码时需注意。

#### I2 — NVENC PTS 一进一出假设
`nvenc_encoder.cpp:329-337` 用 `m_pending` 队列按提交顺序回填 PTS，依赖"同步 + frameIntervalP=1 → 一进一出"；
若驱动内部缓冲导致输出滞后于输入，`m_pending` 为空时 `out.ptsUs` 保持 0。低延迟预设下通常成立，建议在
`LockPacket` 中检测 `m_pending.empty()` 并记日志/计数，以便线上回归。

#### I3 — 各消息时间基准不同（协议如此定义，集成需注意）
`VideoFrameHeader.pts` = DXGI LastPresentTime 换算的 **QPC 微秒**（非墙钟，`dxgi_capture.cpp:27-31`）；
`Heartbeat.timestamp` = **epoch 毫秒**（`ScreenService.kt:297`）；`TouchEvent.timestamp` = **uptime 纳秒**
（`TouchCollector.kt:96`，由 eventTime 毫秒 ×1e6, 亚毫秒精度丢失）。协议注释各自定义无矛盾，
但跨消息做延迟统计时需换算。Android 送 MediaCodec 的 presentationTimeUs 用 QPC 微秒对渲染节拍无碍。

#### I4 — `AoaHost::findBulkPipe` 返回内部容器指针
`aoa_host.h:139` + `aoa_host.cpp:494-502`：锁仅保护调用期间，返回的 `&pipe` 在 `pipes_` 被 `close()/open()` 清空后悬空。
头注释已要求"立即拷贝所需字段"，当前仓库内无调用方；建议改为返回值拷贝（`std::optional<AoaPipe>`）。

#### I5 — 部分消息类型无结构体/编解码辅助，实现覆盖不完整
- `REQUEST_IDR / VIDEO_STATS / CONFIG_RESPONSE / KEY_EVENT / TOUCH_CANCEL / BITRATE_ADAPT` 在 `uss_protocol.h`
  中只有类型枚举、无负载结构体；Kotlin 提供 `encodeRequestIdr/encodeDisconnect`（`ProtocolCodec.kt:509-515`），
  C++ 侧无对称辅助（需 `sendControlMessage(type, nullptr, 0)` 手工构造）。
- `TOUCH_CANCEL (0x21)` 与 `TouchAction::CANCEL (0x03)` 语义重叠，实现只使用后者（`TouchCollector.mapAction`），
  前者成为死类型；建议协议注释明确弃用其一。
- `ScreenService.onControlMessage` 的 `when` 无 else 分支（`ScreenService.kt:240-250`），未知类型静默丢弃（可接受，建议加日志）。
- Android 端 `STYLUS_EVENT/SCROLL_EVENT` 有编解码但无产生者（`TouchCollector` 只做触摸）；Windows 端有解码无消费层 —— 与仓库现状一致。

#### I6 — Kotlin 用 `Int` 承载 u32 字段
`HandshakeRequest.maxBitrate`、`VideoConfig.bitrate` 等 u32 字段以 `Int`（有符号）表示（`ProtocolCodec.kt:96-132`），
超过 2³¹ 时溢出为负。当前码率/分辨率量级无碍；`decodeVideoFrameHeader` 对 size 为负的情况已显式拒绝（`ProtocolCodec.kt:273-274`）。

#### I7 — 构建组织与命名
- `windows/CMakeLists.txt` 的目标名 `uss_codec` 实际包含 capture + encoder（不含编解码器），命名有误导；
- `windows/CMakeLists.txt` 与 `windows/transport/CMakeLists.txt` 是两个互不引用的 CMake 工程，无顶层聚合、无可执行 target ——
  Windows 应用层（main、会话编排、DXGI→NVENC→UsbTransport 管线）尚不存在，属于仓库现状而非缺陷；
- `android/app/build.gradle.kts` 头注释写 compileSdk 34，实际 `compileSdk = 35`（`build.gradle.kts:20`），注释过期。

#### I8 — `UsbTransport::waitConnected` 只在 Connected 时唤醒
`usb_transport.cpp:247-251` 谓词仅判断 Connected；若连接最终失败/进入 Reconnecting，等待者将睡满整个超时。
建议谓词同时接受 Disconnected/Reconnecting 终态。

---

## 3. 集成状态总结

| 维度 | 状态 | 说明 |
|---|---|---|
| **线格式（字段顺序/大小/LE/负载长度）** | ✅ 完全一致 | 11 个结构体逐一核对通过；固定负载常量 19/17/9/18/10/34/24/20 与 10+20n、13B 视频头三端相符 |
| **协议常量/枚举** | ✅ 一致 | CtrlMsgType/VideoCodec/TouchAction/StylusAction/FrameFlag 数值一致；AOA VID/PID 十进制换算正确；KEY_EVENT 宏冲突已防御 |
| **Windows 头文件 ↔ 实现** | ✅ 全部匹配 | `aoa_host`、`usb_transport`、`dxgi_capture`、`nvenc_encoder` 四组声明与实现签名/语义一一对应，无缺失/多余符号 |
| **Android 回调接口使用** | ✅ 基本正确 | `ScreenService` 完整实现 `AoaConnection.Listener` 四方法，payload 级解码与 `ProtocolCodec.decode*` 约定对齐；心跳/握手/旋转/REQUEST_IDR 流程闭环 |
| **VideoDecoder ↔ AoaConnection 视频帧** | ✅ 匹配（2 个 Minor 缺口） | `(pts: Long, flags: Int, data: ByteArray)` 签名一致，FrameFlag→MediaCodec 标志映射正确；帧大小上限与 codec 降级存在 m1/m2 缺口 |
| **TouchCollector ↔ 协议 TouchEvent** | ✅ 格式匹配（1 个 Major 语义缺口） | 经 `encodeTouchEvent` 产出完整帧, 字段/长度/字节序正确；POINTER_DOWN/UP 语义缺 actionIndex（M3） |
| **跨模块接口（Windows 内部）** | ⚠️ 1 个 Major | `ControlHandler` payload-only 与 `codec::decode*` 完整帧输入不匹配（M1），Windows 应用层集成前必须解决 |
| **通道/解复用设计** | ⚠️ 1 个 Major | 单流启发式解复用存在 ~19h/次误判与 BITRATE_ADAPT 死角（M2），长会话稳定性风险 |
| **整体** | **有条件可集成** | 线格式质量高、三端对称性好；建议先修复 M1–M3 再进行端到端联调，m1–m8 可在联调中并行收敛 |

**优先修复顺序建议**：M1（Windows 集成必踩）→ M3（协议小改）→ M2（协议/解复用加固）→ m3/m4（离场语义）→ 其余 Minor。
