# USB Second Screen v0.4 泛化改造设计

- **日期**: 2026-12-12
- **目标**: 从「作者自用（N 卡 + OPPO Pad 3）」泛化为「广大笔记本 + 平板」可用
- **决策依据**: 本文档 §9 的决策记录 + `IMPROVEMENT-PLAN.md` D1–D8

---

## 0. 总体范围（已与用户确认）

| 项 | 决定 |
|---|---|
| 编码后端 | NVENC（现有）+ Intel QSV（新增，Media Foundation）。**AMD 不做**（无真机） |
| Intel 编码格式 | 默认 H.265；无 H.265 解码能力时回退 H.264；AV1 暂不做 |
| 后端选择 | `--encoder auto\|nvenc\|qsv`；auto 默认先探 NVENC，失败探 QSV |
| Windows 控制软件 | WPF（依赖系统自带 .NET Framework 4.8，无需用户安装），作为普通用户入口；`start.ps1` 保留为调试入口 |
| 控制软件功能 | 显示器选择、VDD 分辨率切换、**VDD 一键安装**、编码器选择、帧率、码率档位、启动/停止投屏 |
| 平板端新增 | 实时帧率**常驻角标**（设置弹窗内可开关，状态持久化） |
| 兼容报错 | 不兼容平板弹出「暂未兼容」提示 + 反馈邮箱 `3155662422@qq.com` + 一键复制诊断信息 |
| adb 定位 | 保持调试用途，不作为用户前置（控制软件负责自动下载/检测） |
| 代码签名 | Windows exe 不签名（FAQ 说明 SmartScreen 警告）；APK 用固定 release keystore 签名 |
| VDD 分发 | 不随仓库/安装包分发驱动二进制；一键安装从 VDD 官方 GitHub Release 下载（用户需联网），保留手动下载入口 |
| 无线模式 | 本版不做 |

---

## 1. 阶段划分

| 阶段 | 内容 | 验收标准 |
|---|---|---|
| **零、流程验证** | ①平板端实时帧率角标 + 设置开关；②VDD 静默安装命令试验（脚本 PoC，不进控制软件） | 真机看到角标且开关生效；VDD 试验有结论（成功→二阶段做成按钮，失败→改「打开下载页+图文步骤」） |
| **一、编码器抽象** | `IEncoder` 接口；NVENC 迁移为实现之一；新增 QSV 后端；`--encoder` 参数 | 真机两后端各跑 10 分钟稳定性采样（P50≤55ms、超限 0、丢帧 0、零 ERROR/WARN）；NVENC 路径不退化 |
| **二、控制软件** | WPF 主程序（功能见 §0） | 真机走 GUI 完成「安装 VDD（如需）→ 选屏 → 启动 → 调参 → 停止」全流程 |
| **三、兼容报错** | Android 端不兼容检测 + 提示 UI + 反馈复制；H.264 回退逻辑 | 构造的失败场景（临时禁用 HEVC 解码器）能触发提示；正常路径不受影响 |
| **四、发布整理** | release keystore、release 构建、安装引导、双语文档、FAQ（SmartScreen/USB 调试/不支持 AMD） | CI 绿、Release 资产完整、`IMPROVEMENT-PLAN.md` 全部条目回填 |

每阶段独立 commit + 可发布。阶段零最小、先行，用于验证「改码 → 构建 → adb 安装 → 真机确认」链路。

---

## 2. 阶段一：编码器抽象（核心设计）

### 2.1 IEncoder 接口

`windows/encoder/` 新增 `encoder.h`：

```cpp
namespace uss::encoder {

struct EncoderConfig {
    uint32_t width = 0, height = 0;
    uint32_t fpsNum = 60, fpsDen = 1;
    uint32_t bitrateBps = 8000000;
    uint32_t gopLength = 120;
    uint32_t qualityLevel = 2;      // 1..4, 语义映射到各后端 preset
    protocol::VideoCodec codec = protocol::VideoCodec::H265;
    uint32_t vbvFrameCount = 2;
};

// 编码输出包: 与现 NvencEncoder::EncodedPacket 字段一致 (Annex-B 码流)
struct EncodedPacket { std::vector<uint8_t> data; uint64_t ptsUs; uint8_t flags; bool keyFrame; };

class IEncoder {
public:
    virtual ~IEncoder() = default;
    // device: DXGI 采集所在 D3D11 设备。返回 false = 本后端不可用/初始化失败
    virtual bool Initialize(const EncoderConfig& cfg, ID3D11Device* device) = 0;
    virtual bool Encode(ID3D11Texture2D* input, uint64_t ptsUs, bool forceIdr, EncodedPacket& out) = 0;
    virtual bool Flush(std::vector<EncodedPacket>& tail) = 0;
    virtual bool GetConfigPacket(EncodedPacket& out) const = 0;
    virtual void Destroy() = 0;
    virtual bool IsInitialized() const = 0;
    // 重配码率: 默认实现返回 false (调用方走"销毁重建"路径, D8 已定)
    virtual bool ReconfigureBitrate(uint32_t bps) { return false; }
};

// 工厂: 按选择枚举探测可用后端; 失败时给出可读原因 (供日志/GUI 显示)
enum class Backend { Auto, Nvenc, Qsv };
struct CreateResult { std::unique_ptr<IEncoder> encoder; std::string backendName; std::string failReason; };
CreateResult CreateEncoder(Backend choice, const EncoderConfig& cfg, ID3D11Device* device);

} // namespace
```

- 现有 `NvencEncoder` 改名为 `NvencBackend : public IEncoder`，`NvencConfig` 字段并入 `EncoderConfig`；公开接口签名不变，`session.cpp` 调用点改动最小化。
- `EncodedPacket` 保持 POD 结构不变，避免波及 `session.cpp` 之外的代码。

### 2.2 QSV 后端（`qsv_backend.cpp`，Media Foundation）

- 选型：直接用 **IMFTransform（硬件编码 MFT）+ D3D11 纹理输入（DXVA manager）**，不包 Media Foundation 拓扑（拓扑层延迟高、控制粒度差）。
- 输入：NV12。DXGI 采集是 BGRA → 后端内部做 **BGRA→NV12 转换**：
  - 优先 GPU shader 转换（VideoProcessor / 自写 compute），实测超预算再评估 CPU 路径（CPU 路径大概率不达标，仅兜底）。
- 跨显卡问题：虚拟屏在 N 卡 → 采集纹理在 N 卡设备上；核显编码 MFT 属于 Intel 适配器。需 `IDXGIResource` 共享句柄 + Intel 设备 `OpenSharedResource1` 跨卡拷贝，再做 NV12 转换与编码。
  - **实测门槛**：PC 段耗时增量 >10ms 时停下向用户汇报再定方向。
- 探测：`MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, HARDWARE|SORTANDFILTER, NV12 输入类型)`，从友好名匹配 Intel；`NvencBackend::IsRuntimeAvailable()` 同法保留。
- 配置：`CODECAPI_AVEncCommonRateControlMode = CBR`、`CODECAPI_AVEncCommonLowLatency = TRUE`、无 B 帧、VBV 对齐 1–2 帧——与 NVENC 路径参数语义一致，保证 A6 延迟测量方法可复用。
- 注意：MinGW 头需 `_WIN32_WINNT >= 0x0601` 且 `WINVER` 在所有 include 之前（探针已验证）；`MFT_ENUM_FLAG_HARDWARE` 用数值 0x04 兼容旧头（或工程内自行定义）。

### 2.3 会话层改动

- `session.h:187` `encoder::NvencEncoder encoder_;` → `std::unique_ptr<IEncoder> encoder_;` + `std::string encoderBackendName_`（日志用）。
- `main.cpp` 新增 `--encoder auto|nvenc|qsv`（默认 auto）；`SessionOptions` 透传。
- 启动日志输出所选后端与探测失败原因（GUI 后续直接读该行）。
- 码率自适应（BITRATE_ADAPT）：保持「重建编码器」路径不变（D8）；`ReconfigureBitrate` 默认 false，各后端不实现。

### 2.4 兼容矩阵与标注

| 组合 | 验证状态 |
|---|---|
| NVENC + H.265 + OPPO Pad 3 | ✅ 真机回归（本机 40 系） |
| QSV + H.265 + OPPO Pad 3 | ✅ 真机（本机核显，需驱动够新） |
| QSV 老核显（Gen9/10 等） | ⚠️ 未验证，FAQ 列最低驱动要求 |
| AMD | ❌ 不支持，启动时明确报错文案 |
| 其他品牌平板 | ⚠️ 依赖阶段三的报错/回退机制 |

---

## 3. 阶段二：WPF 控制软件（`windows/ControlPanel/`）

- 目标框架：**.NET Framework 4.8 WPF**（Win10/11 自带，零运行时安装）；单 exe + `uss_app.exe` 同目录分发。
- 模块：
  - `MonitorPicker`：复用 `start.ps1` 的 EnumDisplayMonitors 逻辑（C# 原生更顺），列出副屏及桌面位置；
  - `VddManager`：检测（EnumDisplaySettings 枚举 VDD 设备名）、分辨率切换（`ChangeDisplaySettingsExW`，搬运 `start.ps1` 的 `UssMode`）、**一键安装**（下载 VDD Release zip → 校验 → `pnputil /add-driver ... /install` 提权，系统弹一次确认框；失败/无网络 → 打开下载页 + 图文步骤）；
  - `Launcher`：进程托管 `uss_app.exe`（参数拼装、stdout 重定向到 `dist/`、崩溃检测与重启提示），替代 start.ps1 的启动链；
  - `SettingsPage`：编码器（自动/独显/核显）、帧率（跟随刷新率/固定）、码率档位（10–80Mbps）。
- 主流程状态机：检测 VDD →（缺失则引导安装）→ 检测 adb & 设备 →（未装 App 则 `-ApkPath` 自动装）→ 启动。
- adb 处理：控制软件内检测常见路径 + 内置「下载 platform-tools」指引；不捆绑 adb 二进制（许可条款核对后如允许，再评估改为捆绑）。

**编码器场景与提示文案（2026-12-12 用户补充需求，阶段二实现）**

三种硬件场景的已实现行为（阶段一真机验证过）：

| 场景 | auto 行为 | 强制核显 (`--encoder qsv`) |
|---|---|---|
| 纯独显机器（台式机+N卡） | NVENC | 报错：无可用核显（提示正常） |
| 双卡笔记本（混合输出，出厂默认） | NVENC ✅ | 报引导性错误（见下） |
| 纯核显笔记本 / 双卡切到「集显输出」 | 核显 VPL ✅ | 核显 VPL ✅ |

阶段二需做丰富的提示（用户要求）：

1. **双卡 + N 卡异常（驱动缺失/过旧）+ 强制核显**：当前 uss_app 错误文本已含「纯核显笔记本正常走本后端」，但对「N 卡驱动坏了的双卡用户」引导不够。GUI 需检测双卡环境 + N 卡状态（`Win32_VideoController` 驱动版本 / NVENC 探测失败原因），给出操作级指引：①优先修复 N 卡驱动；②或引导切换显示输出模式到「集显输出」（厂商控制中心/BIOS，注明需重启），切换后核显编码可用。文案参考实测报错：`MFX_ERR_INVALID_HANDLE`（采集设备在 N 卡适配器上）。
2. **启动前预检**：GUI 在启动前按所选编码器做探测（复用 `CreateEncoder` 探测逻辑），把失败原因显示在 UI 而非启动后日志；探测应区分「无 Intel 核显」「核显 MFT/VPL 不可用」「采集设备与所选后端不同适配器（跨卡）」三类并分别给文案。
3. **显示输出模式检测**（可选增强）：检测当前是否纯核显输出（Intel 适配器是否驱动主屏/VDD），用于核显编码可用性预判与上述提示。
4. 纯独显机器无需特殊文案（NVENC 失败时沿用既有「NVENC 不可用：未找到 NvEncodeAPI64.dll」类文案）。

遗留可顺带做：核显编码的 GOP/IDR 策略调优（PC 段比 NVENC 慢 ~11ms，主因 GOP=30 的 IDR 密度）可在 GUI 参数页暴露或后端内调优；VPS/SPS/PPS 警告降噪（每会话 2 次，兜底路径提示）。

## 4. 阶段三：平板端兼容报错 + 实时帧率

### 4.1 实时帧率角标（提前至阶段零）

- 挂点：`VideoDecoder.Listener.onFrameRendered`（[VideoDecoder.kt:38](../android/app/src/main/java/com/usbsecondscreen/decoder/VideoDecoder.kt#L38)）——回调在解码线程，角标 View 用 `post {}` 切主线程。
- 统计：1s 滑窗计 rendered 帧数 → fps；显示于 `CursorOverlayView` 之上的小 TextView（右上角，半透明背景）。
- 开关：设置弹窗加 Switch，`SharedPreferences` 持久化，默认开。
- 零协议改动（纯端侧统计）。

### 4.2 不兼容报错

- 触发点（`VideoDecoder` / `ScreenService`）：
  1. `MediaCodec` 找不到任何可用解码器（现有 `onDecoderError` 路径）→ 分类文案；
  2. 解码器初始化失败（configure 抛异常）→ 尝试降级 H.264 重握手（`HANDSHAKE_REQUEST` 带能力位，PC 端 `supportsAV1` 已有同类先例）；
  3. 降级仍失败 → 弹「暂未兼容」Dialog：设备型号 / Android 版本 / 错误码 / 邮箱 `3155662422@qq.com` / 「复制诊断信息」按钮。
- H.264 回退：握手协议加 `preferredCodec` 能力位（**协议变更，三端同步**：`uss_protocol.h` + `protocol_codec.{h,cpp}` + `ProtocolCodec.kt`，检查 `PC_CTRL_PAYLOAD_LENGTHS`；major 版本不升，向后兼容字段）。
- 无真机可复现其他品牌故障：按常见错误分类实现，标注「机制已实现，文案待真实反馈迭代」。

## 5. 阶段四：发布

- keystore：用户本机 `keytool -genkeypair` 生成（命令届时给出），路径口令不进仓库；`build.gradle` 走 `KEYSTORE_*` 环境变量注入 signingConfig。
- CI：`release.yml` 打包新增 `ControlPanel.exe`；`windows-build.yml` 增加 QSV 后端编译验证。
- 文档：README/zh-CN 更新依赖表（Intel/NVIDIA，AMD 不支持）、控制软件截图、SmartScreen 与 USB 调试 FAQ、反馈邮箱。
- `IMPROVEMENT-PLAN.md` 新增 Phase D 小节回填各阶段状态。

## 6. 风险清单

| 风险 | 缓解 |
|---|---|
| IEncoder 重构破坏现有 NVENC 路径 | 迁移后先跑既有 10 分钟稳定性采样做前后对照；QSV 单独分支开发 |
| 跨显卡拷贝延迟 >10ms | 设硬门槛，超限停下汇报用户再定 |
| MinGW 旧头缺 MF GUID/常量 | 工程内补定义（探针已验证主体可用） |
| VDD 静默安装命令未经实测 | 阶段零先做脚本 PoC；失败即回退「打开下载页」方案 |
| CI 无 GPU，QSV 后端只能验证编译 | 运行正确性以真机为准；CI 只挡编译错误 |
| WPF 与 MinGW 双工具链 | 两者完全独立构建，互不影响；CI 分 job |

## 7. 每阶段不变量（执行纪律）

- 构建基线不退化：Windows 0 error / 4 warning；Android 0 error / 3 warning（`--no-build-cache` 核实）。
- 协议变更三端同步（阶段 4.2 是唯一协议改动点）。
- 需要用户物理配合的验证项列清单；未验证项如实标注。
- 邮箱 `3155662422@qq.com` 用于全部用户反馈入口。

## 8. 本设计探针已核实的事实（2026-12-12）

- 本机 MinGW 8.1.0 编译链接 MF 成功；`MFTEnumEx` 枚举出 NVIDIA HEVC/AV1/H.264 与 Intel H.265/H.264/VP9/AV1 硬件编码 MFT（Intel 各两实例）。
- `MFT_ENUM_FLAG` 声明受 `WINVER >= 0x0601` 门控；`WINVER` 必须先于 MF 头定义。
- 平板 `OBZ9EUV4RSEYXWF6` 在线；`onFrameRendered` 回调存在；设置弹窗入口 `MainActivity.kt:214/270`。

## 9. 决策记录（本次新增）

| # | 决策 | 日期 |
|---|---|---|
| D9 | 泛化路线 A+B：先 QSV 后 AMF→AMF 取消（无真机）；无线模式不做 | 2026-12-12 |
| D10 | 控制软件 = WPF/.NET 4.8，含 VDD 一键安装（官方源下载，不分发驱动） | 2026-12-12 |
| D11 | 平板端实时帧率常驻角标，设置可开关 | 2026-12-12 |
| D12 | 不兼容平板 → 报错提示 + H.264 回退 + 反馈邮箱 3155662422@qq.com | 2026-12-12 |
| D13 | exe 不签名；APK 固定 release keystore；adb 保持调试定位 | 2026-12-12 |

---

## 10. 阶段实施记录（随开发回填，如实标注验证状态）

### 阶段零（2026-12-12）— 已完成

- **实时帧率角标**：`FpsOverlayView` + `ScreenService` 1s 滑窗统计 + 设置面板开关（`SharedPreferences` 持久化）。真机 OPPO Pad 3 验证通过（提交 `ff04c4f`）。
- **VDD 安装探测**：`pnputil /enum-drivers` 可定位 VDD（本机 `oem25.inf` / `mttvdd.inf` / MikeTheTech / SignPath 签名）。**未执行安装命令**，用户已装驱动未动；`pnputil /add-driver <inf> /install` 路径可行但未实测。
- **附带实测结论**：2800×2000@90fps 超出 OPPO Pad 3 解码上限（压力下 20s 丢帧 871、码率被自适应压至 10Mbps 仍拥塞）；60fps 为该分辨率甜点。PC 侧编码本身可达 84.5fps，瓶颈在平板解码端。

### 阶段一（2026-12-12）— 大部分完成：接口抽象 + NVENC 回归通过 + Intel 核显后端真机打通

**已完成（构建 0 error / 4 warning，基线无新增）：**

- `windows/encoder/encoder.h`：`IEncoder` 接口 + `EncoderConfig` / `EncodedPacket` + 工厂 `CreateEncoder(Backend, ...)`。
- NVENC 迁移：`NvencEncoder` → `NvencBackend : public IEncoder`；`NvencConfig.presetLevel` → `EncoderConfig.qualityLevel`；`NvencCodec` → `protocol::VideoCodec`。
- `session.h` 成员改 `std::unique_ptr<IEncoder> encoder_`；`main.cpp` 新增 `--encoder auto|nvenc|qsv`；`uss_bench.cpp` 同步改名。
- **与 §2.1 草图的差异**（以代码为准）：接口用 `GetLastErrorText()` 提供错误文本，**没有** `ReconfigureBitrate()`（D8 已定走重建路径）；`CreateResult.backendName` 是 `const char*`。
- `DxgiCapture::CreateDevice` 新增 `D3D11_CREATE_DEVICE_VIDEO_SUPPORT` 标志。

**NVENC 真机回归：✅ 通过（2026-12-12）。** 2800×2000@60fps 采样（约 5 分钟有效窗口）：端到端 P50 53ms / P95 66ms（基线 45-52/61-71，噪声内），PC 段 P50 7.5ms，丢帧 0、队列 ≤2、零告警。重构无退化。

#### Intel 核显后端：路线变更 MFT → oneVPL（决策记录，勿重走弯路）

**MFT 路线（原计划，已放弃）**：按 §2.2 实现 `qsv_backend.cpp`（异步 MFT 事件驱动 + 系统内存输入），初始化推进到 `ICodecAPI` 配置全部成功后，仍在 `IClassFactory::CreateInstance` 内部失败（`E_FAIL 0x80004005`）。用 11 个独立探针逐层隔离后确认：

- 失败点在 Intel MFT DLL 构造期内部自检，与我们的代码/COM 模式/MFStartup 方式/驱动版本均无关（驱动 31.0.101.4034 → 32.0.101.7095 升级 + 重启后行为不变）
- 交叉调查（多探针 + FFmpeg 对照 + oneVPL 直测）共同指向：**MFT 构造依赖本机缺失的 Intel Media Session Service**（`sc query igfxMSM` 不存在），属 MF 适配层问题
- **显示器输出模式是隐性强变量**：混合输出模式下 Intel 媒体栈行为异常；切**纯核显输出**后问题消失（用户发现的关键线索）

**oneVPL 路线（现行，`vpl_backend.cpp/.h`，已真机打通）**：改用 Intel oneVPL 接口直接编码（FFmpeg hevc_qsv 同款），`libvpl.dll` 为 Win11 自带系统组件，运行时 LoadLibrary 无新链接依赖。头文件 `third_party/onevpl/api/vpl/`（官方仓库 sparse checkout，MIT）。

实现要点（全部经探针最小验证后落地，探针存档 `dist/explore/vpl/`）：

| 环节 | 结论 |
|---|---|
| 会话 | `MFX_IMPL_HARDWARE` 过滤 → 选中 `mfx-gen` runtime（API 2.15） |
| 设备绑定 | `MFXVideoCORE_SetHandle(MFX_HANDLE_D3D11_DEVICE, 采集设备)`；上下文需 `ID3D10Multithread::SetMultithreadProtected(TRUE)` |
| 输入 | **内部分配模型**（oneVPL 2.x 正道）：`MFXMemory_GetSurfaceForEncode` → `FrameInterface->GetNativeHandle` 得 `ID3D11Texture2D`（`MFX_RESOURCE_DX11_TEXTURE`）。**mfx-gen 编码器不调用外部 `mfxFrameAllocator`**，勿走 legacy SetFrameAllocator |
| BGRA→NV12 | D3D11 VideoProcessor。陷阱：①`CreateVideoProcessorEnumerator` 必须给 `D3D11_VIDEO_PROCESSOR_CONTENT_DESC`（NULL → E_INVALIDARG）；②BGRA 纹理须 `MipLevels=1` + `BIND_RENDER_TARGET`；③编码器内部表面无 RT bind，VP 输出到独立中转纹理后 `CopyResource` 进编码器表面（GPU 拷贝，零 CPU 参与） |
| 强制 IDR | `mfxEncodeCtrl.FrameType = I\|IDR\|REF` |
| 忙等 | `MFX_WRN_DEVICE_BUSY` 需 `Sleep(1)` 重试同一表面 |
| 序列头 | oneVPL 无独立序列头查询接口，`GetConfigPacket` 返回 false 走会话层既有兜底（首帧 IDR 自带 VPS/SPS/PPS；日志"未能取得编码器配置数据"警告属设计内行为） |

**真机验证（2026-12-12，纯核显输出模式，OPPO Pad 3 有线投屏）**：

- 2800×2000@60fps H.265 40Mbps CBR，约 5 分钟有效窗口：累计 10946 帧，**编码失败 0**，丢帧 2，队列 ≤1，55-57fps
- PC 段 P50 18.3ms / P95 23.2ms（NVENC 基线 7.5ms，差距主要来自 GOP=30 的 IDR 密度 + gen runtime CBR 实现）；端到端 P50 61ms / P95 86ms
- 期间 9 次 USB 断线全部第 1 次重连成功，编码器重建正常
- **产品逻辑（用户拍板）**：双卡机器 `auto` 走 NVENC；纯核显笔记本走 VPL（单卡直连无跨卡拷贝）；双卡机器强制 `--encoder qsv` 时 `SetHandle` 报 `MFX_ERR_INVALID_HANDLE`，错误信息引导改用 auto/nvenc，**不实现跨卡拷贝**（实测跨卡 staging 路径 PC 段 ~23ms，超 10ms 门槛且非目标场景）

**核显路线实现期踩的坑（勿重复）：**

1. `fsRaw->Info` 被 `{}` 清零 → `EncodeFrameAsync(-15 INVALID_VIDEO_PARAM)`。`GetSurfaceForEncode` 预填的 Info 不可覆盖，只能补时间戳字段。
2. bitstream 缓冲整数除法 `40*2/60=1` → 1MB 缓冲，IDR 帧超限 `-5 NOT_ENOUGH_BUFFER`。按单帧均码率×4+余量分配。
3. `libvpl.dll` dispatcher 正确顺序：`MFXLoad → MFXCreateConfig → SetConfigFilterProperty → MFXCreateSession`。绕过 Loader 直接调 `libmfxhw64.dll` 的 `MFXInit` 是未定义用法（进程崩溃而非错误码），不能作为"栈坏了"的证据。
4. 双卡机器上 `SetHandle(采集设备)` 失败是因为采集设备在 N 卡适配器上——预期行为而非 bug（见上产品逻辑）。
5. `EncodeFrameAsync+SyncOperation` 逐帧同步（AsyncDepth=1）与 NVENC 低延迟路径语义一致。

**遗留观察项**：GOP=30 下核显 IDR 密度高（每 5s 约 8-10 个 IDR），PC 段可再优化（对齐 NVENC GOP 策略或加大 GopPicSize）；VPS/SPS/PPS 警告每会话打印 2 次，可降噪。

### 阶段二（2026-12-13）— 已完成，真机验收通过（提交 7ea2e66 + c2ae322）

**WPF 控制软件**（`windows/ControlPanel/`，构建脚本 build.ps1，csc 直编 C# 5 + GAC 引用，无 VS 依赖）：

- 主窗口：环境状态灯（VDD/adb/编码器三行）+ 参数区（显示器|分辨率 / 编码器|码率）+ 启动/停止/重新检测/安装 VDD + 日志区；分辨率下拉第一位「填充屏幕」特殊项；码率/分辨率标签蓝色 ? 弹说明
- 环境预检：VDD 副屏枚举（UI 只列副屏）/ adb 设备列表 / 编码器深探测（`--probe-encoder --encoder X --monitor <名>`，真实初始化一次编码器，精确探出跨卡）
- **分辨率切换（真机排查多日的最终方案）**：VDD 26.12.3 + Win11 25H2 (26200) 下 `ChangeDisplaySettingsExW` 按宿主进程门控——GUI 进程内恒败、csc 子 exe 恒败、powershell.exe 宿主恒成功（10/10）；且普通权限全部被拒，提权（admin）成功。最终链路：GUI → `Verb=runas` powershell 子进程（`UssModeSet.ps1`，弹一次 UAC）→ base64 内嵌 P/Invoke 库 `Assembly.Load(byte[])` 纯内存加载（零文件写入）。排查方法论教训见项目记忆 `vdd-modeswitch-powershell-delegate`
- 启动链：adb 检查 → 杀残留 uss_app（VDD 被活跃采集占用时切换必败）→ 切分辨率 → 启动 uss_app → 等隧道 → 拉平板 App，全链 ~5s
- VDD 一键安装：GitHub API 查 release → WebClient 下载 → pnputil 提权安装，失败兜底打开下载页（**未实测安装**，用户已装 26.12.3）
- **GPU 环境检测接线**（c2ae322）：编码器预检失败且双卡 + NVENC 类失败时弹操作级指引（更新 N 卡驱动 / 切集显输出）；日志记录显示输出模式。UI 弹窗行为未真机验证（需 N 卡异常场景）

**协议 CONFIG_VIDEO 18B→19B（fillMode，三端同步，向后兼容）**：PC→平板 19B 真机验证通过；uss_app 新参数 `--fill-mode fill|fit`，GUI 固定传 fill。**启动黑屏修复**：会话启动后 2s 内静态帧不跳过。

**遗留**：GUI「填充屏幕」项在平板未连接时退化为保持当前模式（先握手取平板分辨率再切 VDD 需重构启动链时序，未做）。

### 阶段三（2026-12-13）— 已完成，真机验收通过（提交 c4b6565 + f114b15）

**协议**：新增 `CODEC_FALLBACK (0x34)`，Android→PC，负载 1B VideoCodec；旧 PC 端未知类型忽略，major 不升。**与 §4.2 原案的偏离**：原案「握手加 preferredCodec 能力位 + 降级重握手」不可行——握手只能由 PC 发起，平板无法触发重握手；改为运行时消息方案，效果等价且少一次握手往返。

**三端实现**：
- PC `session.cpp`：收到降级请求切 `videoCodec_` 重建编码器，CONFIG_VIDEO 自然下发新格式
- 平板 `ScreenService.handleDecoderError` 三层分类：①无任何解码器 → 直接「暂未兼容」Dialog；②HEVC 失败且未降级过 → 本地降级 AVC + 发 CODEC_FALLBACK（会话内只发一次，CONFIG_VIDEO 确认后锁定）；③降级后仍失败 → Dialog（设备型号/Android 版本/视频参数/错误/邮箱/一键复制诊断）
- **验收期发现的真 bug（f114b15 修复）**：`VideoDecoder.start` 内部 HEVC→AVC 候选回退成功时不触发 `onDecoderError`（静默降级），PC 仍发 HEVC 码流而平板 AVC 解码必然花屏。修复：`maybeStartDecoder` 按 `activeMime` 比对请求 mime，不一致时发 CODEC_FALLBACK 并更新 videoCodec

**真机验收（OPPO Pad 3，全部通过）**——用调试变体模拟解码器缺失（真机无法卸载单个硬件解码器；BuildConfig 开关 release 恒为 "none"）：

| 验收项 | 变体 | 结果 |
|---|---|---|
| 正常路径不受影响 | debug 原版 | ✅ 用户双击确认，NVENC+H.265 全链正常 |
| 握手层 H.264 回退 | noHevc（握手报不支持） | ✅ PC 直接以 H.264 初始化，平板 AVC 解码正常 |
| 运行时降级全链 | noHevcLate（握手报支持但初始化失败） | ✅ 平板静默降级 + CODEC_FALLBACK → PC 重建 H.264 → 双端 H.264 出帧 |
| 暂未兼容 Dialog | noDecoder（全不可用） | ✅ 分类文案/邮箱/复制诊断/断开全部工作（uiautomator 验证） |

**遗留**：双实例并发时 uss_app.log 文件占用报「日志文件打开失败」（单实例正常）；GUI 双实例检测未做，不阻塞。
