/**
 * USB Second Screen - Intel QSV 硬件编码后端 (H.265 / H.264, Media Foundation)
 *
 * v0.4 阶段一新增: 覆盖无 NVIDIA 显卡的 Intel 核显笔记本。
 *
 * 实现要点 (与 nvenc_encoder.h 对齐, 保证行为一致):
 *   - 直接用 IMFTransform (硬件编码 MFT), 不走 MF 拓扑 (拓扑层延迟高)
 *   - 输入 D3D11 纹理 (B8G8R8A8_UNORM), 经 MFCreateVideoSampleAllocatorEx
 *     分配 NV12 表面 + VideoProcessor 转 NV12 后送 MFT
 *   - MFT_MESSAGE_SET_D3D_MANAGER: 让 MFT 使用采集侧 D3D11 设备 (同 GPU 零拷贝;
 *     跨卡场景见下)
 *   - MFTEnumEx(HARDWARE) 枚举; 友好名匹配 "Intel" 以避免选中 NVIDIA MFT
 *     (双卡笔记本上 NVENC/QSV MFT 同时注册, auto 顺序已保证先 NVENC)
 *   - 低延迟配置: CODECAPI_AVLowLatencyMode + CBR + 无 B 帧 + GOP 对齐
 *   - 输出 Annex-B 码流 (MFT 已做 start-code 前缀)
 *
 * MinGW 兼容: codecapi.h 缺编码侧 GUID, 本文件内补定义 (值取自 Windows SDK)。
 * _WIN32_WINNT 必须 >= 0x0601 (MFTEnumEx 门控), 见文件尾宏。
 *
 * 线程模型: 单线程使用 (非线程安全), 与 NvencBackend 一致。
 */

#pragma once

#ifndef WINVER
#define WINVER 0x0A00
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include "encoder.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <d3d11.h>
#include <d3d11_4.h>   // ID3D11Multithread (MF 互操作多线程保护)
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>

#ifdef KEY_EVENT
#undef KEY_EVENT
#endif

namespace uss {
namespace encoder {

using Microsoft::WRL::ComPtr;

class QsvBackend : public IEncoder {
public:
    QsvBackend();
    ~QsvBackend();

    QsvBackend(const QsvBackend&) = delete;
    QsvBackend& operator=(const QsvBackend&) = delete;

    bool Initialize(const EncoderConfig& config, ID3D11Device* device) override;
    bool Encode(ID3D11Texture2D* input, uint64_t ptsUs, bool forceIdr,
                EncodedPacket& out) override;
    bool Flush(std::vector<EncodedPacket>& tailPackets) override;
    bool GetConfigPacket(EncodedPacket& out) const override;
    void Destroy() override;
    bool IsInitialized() const override;
    const char* GetLastErrorText() const override;

    // 运行时探测: 是否存在 Intel 硬件编码 MFT (NV12 输入)。
    // probeError: 不可用时的可读原因 (枚举为空/无 Intel MFT)。
    static bool IsRuntimeAvailable(std::string* probeError = nullptr);

private:
    // ---- 内部步骤 (Initialize 依序调用, 任一失败即 Destroy 并记录原因) ----
    bool EnumerateEncoderMFT();      // MFTEnumEx + Intel 匹配 + CoCreateInstance
    bool SetupD3DManager();          // MFCreateDXGIDeviceManager + ResetDevice
    bool SendD3DManagerMessage();    // SET_D3D_MANAGER (须在 SetOutputType 之后)
    bool ConfigureMediaTypes();      // 输入 RGB32 / 输出 H265|H264 + CBR/低延迟
    bool ConfigureLowLatency();      // ICodecAPI: LowLatency/GOP/无B帧
    bool AllocateInputSurfaces();    // NV12 输入表面池 (MFT 要求的最低数量)

    bool CreateVideoProcessor();     // BGRA -> NV12 转换器
    bool ConvertToNv12(ID3D11Texture2D* input, ID3D11VideoProcessorOutputView* ov);
    bool ReadSequenceParams();       // 从 MFT 输出 MediaType 取 SPS/PPS (Annex-B)
    bool LockOutputPacket(EncodedPacket& out);  // ProcessOutput -> 取码流

    void RecordError(const char* step, HRESULT hr);
    static const char* MimeTypeOf(protocol::VideoCodec codec);

    // ---- 状态 ----
    EncoderConfig m_config;
    bool m_initialized = false;

    ComPtr<ID3D11Device> m_device;              // 采集侧设备 (N 卡或核显)
    ComPtr<IMFTransform> m_mft;                 // Intel 硬件编码 MFT
    ComPtr<IMFDXGIDeviceManager> m_deviceManager;
    ComPtr<ICodecAPI> m_codecApi;

    // BGRA -> NV12 转换 (VideoProcessor)
    ComPtr<ID3D11VideoDevice> m_videoDevice;
    ComPtr<ID3D11VideoProcessor> m_videoProcessor;
    ComPtr<ID3D11VideoProcessorEnumerator> m_vpEnum;
    ComPtr<ID3D11Texture2D> m_nv12Texture;      // 转换输出 (MFT 输入源)
    ComPtr<ID3D11VideoProcessorInputView> m_inputView;   // BGRA 输入视图 (按帧换)

    // MFT 输入表面池 (IMFSample, 绑定 D3D11 NV12 纹理)
    struct InputSurface {
        ComPtr<IMFSample> sample;
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11VideoProcessorOutputView> view;
        bool inFlight = false;   // MFT 未吐出对应输出前置 true
    };
    std::vector<InputSurface> m_surfaces;
    size_t m_nextSurface = 0;
    uint32_t m_minSurfaceCount = 4;

    // 序列参数 (VPS/SPS/PPS, Annex-B; H.264 无 VPS)
    std::vector<uint8_t> m_seqData;
    bool m_seqSent = false;      // CONFIG_FRAME 是否已随首帧输出

    // MFT 拒绝 D3D manager 时的降级标志 (系统内存 NV12 输入)
    bool m_useSystemMemoryInput = false;

    // 异步 MFT 标志 (Intel 硬件编码器均为异步): 影响输出取回方式
    // (同步: ProcessOutput 即取; 异步: 需等 METransformNeedOutput 事件,
    //  实测 Intel 编码器解锁后直接 ProcessOutput 也可, 先按同步轮询,
    //  事件驱动为后备)
    bool m_isAsyncMFT = false;

    // 输出积累: MFT 可能一次输出不完整帧 (MFT 不保证 1:1),
    // 低延迟配置下 Intel MFT 逐帧输出, 这里仍按"凑满一帧"处理:
    // 每次拿到的 buffer 直接作为一包输出 (与 NVENC 行为一致)。
    std::string m_lastError;
};

} // namespace encoder
} // namespace uss
