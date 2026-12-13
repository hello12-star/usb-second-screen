/**
 * USB Second Screen - 编码器抽象接口
 *
 * v0.4 阶段一: 把 NVENC 从"具体类"抽象为可替换后端, 以支持
 * Intel QSV (Media Foundation) 等其他硬件编码路径。
 *
 * 设计约束 (与既有 NvencEncoder 行为一致, 见 nvenc_encoder.h):
 *   - 输入: D3D11 纹理 (DXGI_FORMAT_B8G8R8A8_UNORM), 与 DXGI 采集共用同一设备
 *   - 输出: Annex-B H.265/H.264 码流, 直接放入协议 VideoFrameHeader.payload
 *   - 单线程使用 (非线程安全); 会话主循环独占调用
 *   - Encode 返回 false = 会话状态不可靠, 调用方应 Destroy 后重新 Initialize
 *   - 码率/帧率重配统一走"销毁重建"路径 (D8: 否决 NVENC 热重配), 接口不设 Reconfigure
 *
 * 工厂 CreateEncoder 负责后端探测与选择:
 *   Backend::Auto  -> 先探 NVENC (独显优先), 失败再探 QSV
 *   Backend::Nvenc -> 仅 NVENC, 不可用时报错
 *   Backend::Qsv   -> 仅 QSV, 不可用时报错
 */

#pragma once

// 协议常量: 帧标志 (KEY_FRAME / CONFIG_FRAME / END_OF_STREAM)
// 注意: wincon.h 的 KEY_EVENT 宏会与 uss::protocol::CtrlMsgType::KEY_EVENT
// 枚举名冲突 —— 包含协议头前先清理宏, 无论本头文件与 <Windows.h> 谁先被包含
#ifdef KEY_EVENT
#undef KEY_EVENT
#endif
#include "../../protocol/uss_protocol.h"

#include <Windows.h>
#include <d3d11.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// 清理 wincon.h 的 KEY_EVENT 宏, 保证下游代码可继续使用协议枚举名
#ifdef KEY_EVENT
#undef KEY_EVENT
#endif

namespace uss {
namespace encoder {

// 编码配置 (各后端按需映射; 语义与原 NvencConfig 一致)
struct EncoderConfig {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fpsNum = 60;
    uint32_t fpsDen = 1;
    uint32_t bitrateBps = 8000000;   // CBR 目标码率 (bps)
    uint32_t gopLength = 120;        // IDR 间隔 (帧数)
    uint32_t qualityLevel = 2;       // 1..4: 1 最快 ... 4 最清晰 (后端自行映射预设)
    protocol::VideoCodec codec = protocol::VideoCodec::H265;
    uint32_t vbvFrameCount = 2;      // VBV 缓冲 = N 帧
};

// 编码输出包 (Annex-B 码流, 可直接放入协议 VideoFrameHeader.payload)
struct EncodedPacket {
    std::vector<uint8_t> data;   // Annex-B H.265/H.264 数据
    uint64_t ptsUs = 0;          // 微秒时间戳 (与协议一致)
    uint8_t flags = 0;           // uss::protocol::FrameFlag
    bool keyFrame = false;       // IDR/I 帧
};

class IEncoder {
public:
    virtual ~IEncoder() = default;

    // 初始化并配置编码器。
    // device: DXGI 采集创建的 D3D11 设备 (同 GPU); QSV 跨卡场景下仅作
    // 共享句柄的来源, 内部可在其他适配器上打开。
    // 返回 false 表示本后端不可用或初始化失败 (详情走 GetLastErrorText)。
    virtual bool Initialize(const EncoderConfig& config, ID3D11Device* device) = 0;

    // 编码一帧, 同步取回一包码流。
    // forceIdr: 强制关键帧 (对应协议 REQUEST_IDR)
    // 返回 false 表示会话状态已不可靠, 应 Destroy() 后重新 Initialize()
    virtual bool Encode(ID3D11Texture2D* input, uint64_t ptsUs, bool forceIdr,
                        EncodedPacket& out) = 0;

    // 冲刷编码器: 输出队列中剩余码流, 末包带 END_OF_STREAM 标志
    virtual bool Flush(std::vector<EncodedPacket>& tailPackets) = 0;

    // 取 VPS/SPS/PPS 配置数据 (flags = CONFIG_FRAME), 初始化后即可取得
    virtual bool GetConfigPacket(EncodedPacket& out) const = 0;

    // 释放编码会话与所有缓冲 (幂等)
    virtual void Destroy() = 0;

    virtual bool IsInitialized() const = 0;

    // 最近一次调用的人读错误描述 (失败时; 成功时内容未定义)
    virtual const char* GetLastErrorText() const { return ""; }
};

// 后端选择
enum class Backend { Auto, Nvenc, Qsv };

// 后端名 (日志/诊断用)
const char* BackendName(Backend b);

// 轻量探测: 该后端在此机器上是否可用 (只查运行时, 不创建编码会话, 零开销)。
//   Nvenc -> NvEncodeAPI64.dll 是否存在
//   Qsv   -> libvpl.dll 是否存在且导出齐全
//   Auto  -> NVENC 或 QSV 任一可用即 true
// reason: 不可用时输出可读原因; Auto 失败时汇总两路原因。
// 用途: 会话层在初始化编码器前按"实际会选中的后端"取默认参数 (如 GOP);
//       阶段二 GUI 启动前预检也复用此函数。
bool IsBackendAvailable(Backend b, std::string* reason = nullptr);

// 工厂: 探测并创建所选后端。
//   - config/device 透传给所选后端的 Initialize
//   - 失败时 encoder 为空, failReason 给出可读原因 (探测结果/初始化失败),
//     Auto 模式会依次报告各后端的失败原因
struct CreateResult {
    std::unique_ptr<IEncoder> encoder;
    const char* backendName = "";   // 成功时: 所用后端名
    std::string failReason;         // 失败时: 可读原因
};
CreateResult CreateEncoder(Backend choice, const EncoderConfig& config, ID3D11Device* device);

} // namespace encoder
} // namespace uss
