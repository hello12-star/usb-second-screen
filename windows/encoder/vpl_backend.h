/**
 * USB Second Screen - Intel 核显硬编码后端 (oneVPL / libvpl.dll, H.265 / H.264)
 *
 * v0.4 阶段一第三次迭代 (2026-12-12): 从 Media Foundation MFT 路线改为
 * oneVPL 直接编码路线。
 *
 * ## 改路线的原因 (真机实测, 详见 DESIGN-v0.4.md §10)
 * 本机 Intel 编码 MFT (mfx_mft_h265ve_64.dll 等) 在 IClassFactory::CreateInstance
 * 阶段返回 E_FAIL, 且驱动新旧版本行为一致; 交叉排查确认其构造期依赖本机缺失的
 * Intel Media Session Service, 属于 MF 适配层问题, 代码层无法绕过。
 * 同机 oneVPL (libvpl.dll) 直接编码完全可用 (HEVC 2560x1440@60 实测出帧),
 * FFmpeg hevc_qsv 同款路线, 故放弃 MFT 改用 oneVPL。
 *
 * ## 实现要点 (全部经探针最小验证, 见 dist/explore/vpl/)
 *   - libvpl.dll 是 Win11 自带系统组件 (oneVPL dispatcher), 运行时 LoadLibrary,
 *     无需额外 SDK 依赖。头文件: third_party/onevpl/api/vpl (Intel 官方仓库)
 *   - 过滤: MFX_IMPL_HARDWARE -> 选中 mfx-gen runtime (Intel 新栈, API 2.15)
 *   - D3D11 绑定: MFXVideoCORE_SetHandle(MFX_HANDLE_D3D11_DEVICE, device),
 *     设备上下文需 ID3D10Multithread::SetMultithreadProtected(TRUE)
 *   - 输入为显存 NV12: 内部分配模型 (oneVPL 2.x 正道):
 *       MFXMemory_GetSurfaceForEncode -> FrameInterface->GetNativeHandle
 *       得 ID3D11Texture2D (MFX_RESOURCE_DX11_TEXTURE) -> VideoProcessor
 *       BGRA->NV12 写入独立中转纹理 -> CopyResource 进编码器表面 -> 提交。
 *       注意: mfx-gen 编码器 **不调用**外部 mfxFrameAllocator (探针实测),
 *       不要走 legacy SetFrameAllocator 路线
 *   - BGRA->NV12: D3D11 VideoProcessor。两个实测陷阱:
 *       (1) CreateVideoProcessorEnumerator 必须给 D3D11_VIDEO_PROCESSOR_CONTENT_DESC
 *           (传 NULL 返回 E_INVALIDARG)
 *       (2) BGRA 输入纹理必须 MipLevels=1 且含 BIND_RENDER_TARGET, 否则
 *           CreateVideoProcessorInputView 返回 E_INVALIDARG
 *   - 无 B 帧 (GopRefDist=1), CBR, TargetKbps, GOP 对齐 NVENC 语义
 *   - EncodeFrameAsync 可能返回 MFX_WRN_DEVICE_BUSY: Sleep(1) 重试同一表面
 *   - 输出 Annex-B (gen runtime 已做 start-code 前缀), 时序: 提交即 SyncOperation
 *     (AsyncDepth=1, 与 NVENC 低延迟路径一致)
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

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include "third_party_onevpl.h"

#include <cstdint>
#include <string>

#ifdef KEY_EVENT
#undef KEY_EVENT
#endif

namespace uss {
namespace encoder {

using Microsoft::WRL::ComPtr;

// libvpl.dll 运行时加载的 API 表 (全部函数指针; 缺导出即初始化失败)
struct VplApi {
    HMODULE h = nullptr;

    mfxLoader (*MFXLoad)();
    mfxConfig (*MFXCreateConfig)(mfxLoader);
    mfxStatus (*MFXSetConfigFilterProperty)(mfxConfig, const mfxU8*, mfxVariant);
    mfxStatus (*MFXCreateSession)(mfxLoader, mfxU32, mfxSession*);
    mfxStatus (*MFXUnload)(mfxLoader);

    // legacy session API (gen runtime 经 dispatcher 导出)
    mfxStatus (*MFXQueryVersion)(mfxSession, mfxVersion*);
    mfxStatus (*MFXVideoCORE_SetHandle)(mfxSession, mfxHandleType, mfxHDL);
    mfxStatus (*MFXVideoENCODE_Query)(mfxSession, const mfxVideoParam*, mfxVideoParam*);
    mfxStatus (*MFXVideoENCODE_Init)(mfxSession, const mfxVideoParam*);
    mfxStatus (*MFXVideoENCODE_Close)(mfxSession);
    mfxStatus (*MFXVideoENCODE_EncodeFrameAsync)(mfxSession, mfxEncodeCtrl*,
                                                 mfxFrameSurface1*, mfxBitstream*,
                                                 mfxSyncPoint*);
    mfxStatus (*MFXVideoCORE_SyncOperation)(mfxSession, mfxSyncPoint, mfxU32);
    mfxStatus (*MFXClose)(mfxSession);
    // 内部分配 (oneVPL 2.x 显存输入模型)
    mfxStatus (*MFXMemory_GetSurfaceForEncode)(mfxSession, mfxFrameSurface1**);
    // 一次性加载; false = 缺关键导出
    bool Load();
};

class VplBackend : public IEncoder {
public:
    VplBackend();
    ~VplBackend();

    VplBackend(const VplBackend&) = delete;
    VplBackend& operator=(const VplBackend&) = delete;

    bool Initialize(const EncoderConfig& config, ID3D11Device* device) override;
    bool Encode(ID3D11Texture2D* input, uint64_t ptsUs, bool forceIdr,
                EncodedPacket& out) override;
    bool Flush(std::vector<EncodedPacket>& tailPackets) override;
    bool GetConfigPacket(EncodedPacket& out) const override;
    void Destroy() override;
    bool IsInitialized() const override;
    const char* GetLastErrorText() const override;

    // 运行时探测: libvpl.dll 是否存在且导出齐全。
    // probeError: 不可用时的可读原因。
    static bool IsRuntimeAvailable(std::string* probeError = nullptr);

private:
    // ---- 内部步骤 (Initialize 依序调用) ----
    bool CreateSession();       // MFXLoad -> 过滤 HARDWARE -> CreateSession -> SetHandle
    bool ConfigureEncode();     // mfxVideoParam 构造 + Query + Init
    bool CreateVideoProcessor();// BGRA->NV12 转换器 (content desc 必须给!)
    bool ReadSequenceParams();  // 首帧前从输出码流解析 VPS/SPS/PPS (oneVPL 无独立序列头查询;
                                // 用 GetVideoParam 拿 buffer 需求, 序列头从首个 I 帧取)

    // BGRA -> 中转 NV12 纹理 (VideoProcessor, GPU 内零 CPU 参与)
    bool ConvertToNv12(ID3D11Texture2D* input);

    void RecordError(const char* step, mfxStatus s);
    void RecordErrorText(const char* text);

    // ---- 状态 ----
    EncoderConfig m_config;
    bool m_initialized = false;

    VplApi m_api;
    mfxLoader m_loader = nullptr;
    mfxSession m_session = nullptr;

    ComPtr<ID3D11Device> m_device;               // 采集侧设备 (绑给 oneVPL)
    ComPtr<ID3D11DeviceContext> m_context;

    // BGRA -> NV12 转换 (VideoProcessor, 在采集设备上)
    ComPtr<ID3D11VideoDevice> m_videoDevice;
    ComPtr<ID3D11VideoProcessor> m_videoProcessor;
    ComPtr<ID3D11VideoProcessorEnumerator> m_vpEnum;
    ComPtr<ID3D11Texture2D> m_vpOutTexture;      // VP 输出 (中转 NV12)
    ComPtr<ID3D11VideoProcessorInputView> m_inputView;    // BGRA 输入视图 (按帧换)
    ComPtr<ID3D11VideoProcessorOutputView> m_outputView;  // NV12 输出视图 (常驻)

    // 序列参数: oneVPL 无 MF 那样的独立序列头查询, 首帧 I 帧自带 (会话层已兜底)
    std::vector<uint8_t> m_seqData;

    // 输出缓冲 (bitstream 复用)
    std::vector<mfxU8> m_bitstreamBuf;
    mfxBitstream m_bitstream{};

    // GetSurfaceForEncode 的待同步表面 (EncodeFrameAsync 成功后立即 Sync,
    // AsyncDepth=1 下同一时刻只有 1 个)
    mfxFrameSurface1* m_pendingSurface = nullptr;

    // 强制关键帧标记 (下一帧生效)
    bool m_forceIdr = false;

    std::string m_lastError;
};

} // namespace encoder
} // namespace uss
