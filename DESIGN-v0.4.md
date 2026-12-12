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

### 阶段一（2026-12-12）— 进行中：接口抽象完成，QSV 后端未打通

**已完成（构建 0 error / 4 warning，基线无新增）：**

- `windows/encoder/encoder.h`：`IEncoder` 接口 + `EncoderConfig` / `EncodedPacket` + 工厂 `CreateEncoder(Backend, ...)`。
- NVENC 迁移：`NvencEncoder` → `NvencBackend : public IEncoder`；`NvencConfig.presetLevel` → `EncoderConfig.qualityLevel`；`NvencCodec` → `protocol::VideoCodec`。
- `session.h` 成员改 `std::unique_ptr<IEncoder> encoder_`；`main.cpp` 新增 `--encoder auto|nvenc|qsv`；`uss_bench.cpp` 同步改名。
- **与 §2.1 草图的差异**（以代码为准）：接口用 `GetLastErrorText()` 提供错误文本，**没有** `ReconfigureBitrate()`（D8 已定走重建路径）；`CreateResult.backendName` 是 `const char*`。
- `DxgiCapture::CreateDevice` 新增 `D3D11_CREATE_DEVICE_VIDEO_SUPPORT` 标志（NVENC 路径同样经过此处，见下方回归项）。

**QSV 后端现状（`qsv_backend.cpp`，能编译，初始化在最后一步失败）：**

| 步骤 | 状态 |
|---|---|
| 枚举 Intel H.265/H.264 编码 MFT | ✅ 通过。必须用输出类型过滤（HEVC/H264），否则会选中 VP9 编码器 |
| 异步 MFT 解锁 | ✅ 通过。方式是属性包设 `MF_TRANSFORM_ASYNC_UNLOCK=TRUE`（**不是**接口方法 `UnlockAsync`，该方法不存在） |
| MediaType 协商 | ✅ 通过。**必须先 `SetOutputType` 再 `SetInputType`**（异步编码 MFT 约定） |
| `ICodecAPI`（CBR/码率/缓冲/低延迟/GOP） | ✅ 通过（GUID 修正后告警全部消失） |
| `MFT_MESSAGE_SET_D3D_MANAGER` | ❌ `E_INVALIDARG`。**该 MFT 未声明 `MF_SA_D3D_AWARE`（属性不存在）**，只接受系统内存输入。GPU 直通路径在本机 MFT 上走不通 |
| `MFT_MESSAGE_NOTIFY_BEGIN_STREAMING` | ❌ `E_FAIL`。**当前卡点** |
| 输入表面池 / Encode / Flush | ⚠️ 未验证（按 D3D 表面写的，需改为系统内存 NV12 缓冲） |

**下一步方向（有依据，未实现验证）：** Intel 编码 MFT 是异步 MFT，不应向其发 `NOTIFY_BEGIN_STREAMING` 等同步流消息，而应通过 `IMFMediaEventGenerator` 订阅 `METransformNeedInput` / `METransformHaveOutput` 事件驱动编解码。同时输入路径需改为：D3D11 VideoProcessor BGRA→NV12 → 拷到 staging 纹理 → CPU 读出 → 写入 MFT 分配的系统内存缓冲。

**踩过的坑（勿重复）：**

1. **`CODECAPI_*` GUID 曾被凭记忆写错**（MinGW 8.1 的 `codecapi.h` 缺编码侧定义），导致 `ICodecAPI` 全部 `E_NOTIMPL`，一度被误判为「MFT 不支持这些设置」。正确值取自上游 mingw-w64 `codecapi.h`，已订正。**同类常量没有可靠来源时必须查证，不得凭记忆填写。**
2. `kRateControlCBR` 曾误写为 `3`（实为 LowDelayVBR），正确值是 `0`。
3. VBV 缓冲的键名是 `CODECAPI_AVEncCommonBufferSize`，不存在 `...VBVBufferInBytes`。
4. MinGW 8.1 导入库缺 `IID_ID3D11Multithread`，已在 .cpp 内 `__declspec(selectany)` 定义（值取自本机 `d3d11_4.h`）。
5. `<evr.h>` 会触发 COM 布局未验证警告，不要包含；建 sample 用 `MFCreateDXGISurfaceBuffer`（`mfapi.h`）。
6. `MFT_ENUM_FLAG` / `MFTEnumEx` 受 `WINVER >= 0x0601` 门控，宏必须定义在所有 include 之前。
7. `ICodecAPI` 的接口在 `<icodecapi.h>`，IID 需链接 `strmiids`。

**回归验证状态：**

- NVENC 路径在本次重构后**尚未做真机回归**（仅编译通过 + `--list-monitors` 正常）。需按既有 10 分钟稳定性采样口径验证不退化。
- `--encoder qsv` 在当前状态下会初始化失败并给出可读错误；`auto` 模式因 NVENC 优先不受影响。
