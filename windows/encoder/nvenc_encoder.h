/**
 * USB Second Screen - NVIDIA NVENC 硬件编码 (H.265 / H.264)
 *
 * 功能:
 *   - 运行时动态加载 NvEncodeAPI64.dll (LoadLibrary + GetProcAddress),
 *     不链接 NVENC 导入库, 无 NVIDIA 驱动的机器可正常加载本模块
 *   - NvEncodeAPICreateInstance -> NV_ENCODE_API_FUNCTION_LIST
 *   - nvEncOpenEncodeSessionEx 绑定 D3D11 设备 (与 DXGI 采集共用同一 GPU)
 *   - nvEncGetEncodePresetConfigEx + nvEncInitializeEncoder:
 *       codecGUID      = NV_ENC_CODEC_HEVC_GUID (默认) / NV_ENC_CODEC_H264_GUID
 *       tuningInfo     = NV_ENC_TUNING_INFO_LOW_LATENCY
 *       presetGUID     = P1..P4
 *       frameIntervalP = 1 (无 B 帧)
 *       rateControlMode= NV_ENC_PARAMS_RC_CBR, vbvBufferSize = 1 帧
 *   - 输入: D3D11 纹理 (DXGI_FORMAT_B8G8R8A8_UNORM, 对应 NV_ENC_BUFFER_FORMAT_ARGB)
 *   - 输出: Annex-B H.265/H.264 码流 (nvEncLockBitstream 取码流)
 *
 * 头文件依赖: NVIDIA Video Codec SDK 的 Interface/nvEncodeAPI.h
 *   (由 CMake 选项 USS_NVENC_SDK_DIR 指定 SDK 根目录)
 *
 * 线程模型: 单线程使用 (非线程安全)。
 */

#pragma once

// 协议常量: 帧标志 (KEY_FRAME / CONFIG_FRAME / END_OF_STREAM)
// 注意: wincon.h 的 KEY_EVENT 宏会与 uss::protocol::CtrlMsgType::KEY_EVENT
// 枚举名冲突 —— 包含协议头前先清理宏, 无论本头文件与 <Windows.h> 谁先被包含
#ifdef KEY_EVENT
#undef KEY_EVENT
#endif
#include "../../protocol/uss_protocol.h"

// NVENC / D3D11 需要 Windows 8+ (DXGI 1.2)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>

// NVENC API 头文件来自 NVIDIA Video Codec SDK (见文件头注释)
#include <nvEncodeAPI.h>

#include <cstdint>
#include <deque>
#include <vector>

// 清理 wincon.h 的 KEY_EVENT 宏, 保证下游代码可继续使用协议枚举名
#ifdef KEY_EVENT
#undef KEY_EVENT
#endif

namespace uss {
namespace encoder {

using Microsoft::WRL::ComPtr;

// 编码格式 (对应协议 uss::protocol::VideoCodec)
enum class NvencCodec : uint8_t {
    H265 = 0x01,  // NV_ENC_CODEC_HEVC_GUID
    H264 = 0x00,  // NV_ENC_CODEC_H264_GUID
};

// 编码配置
struct NvencConfig {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fpsNum = 60;
    uint32_t fpsDen = 1;
    uint32_t bitrateBps = 8000000;   // CBR 目标码率 (bps)
    uint32_t gopLength = 120;        // IDR 间隔 (帧数)
    uint32_t presetLevel = 2;        // 1..4 -> NV_ENC_PRESET_P1..P4 (1 最快, 4 最清晰)
    NvencCodec codec = NvencCodec::H265;
    uint32_t vbvFrameCount = 1;      // VBV 缓冲 = N 帧, 低延迟取 1
};

// 编码输出包 (Annex-B 码流, 可直接放入协议 VideoFrameHeader.payload)
struct EncodedPacket {
    std::vector<uint8_t> data;   // Annex-B H.265/H.264 数据
    uint64_t ptsUs = 0;          // 微秒时间戳 (与协议一致)
    uint8_t flags = 0;           // uss::protocol::FrameFlag
    bool keyFrame = false;       // IDR/I 帧
};

class NvencEncoder {
public:
    NvencEncoder();
    ~NvencEncoder();

    NvencEncoder(const NvencEncoder&) = delete;
    NvencEncoder& operator=(const NvencEncoder&) = delete;

    // 初始化: 加载 DLL -> 打开编码会话 -> 配置并初始化编码器 -> 创建输入/输出缓冲
    // device: DXGI 采集创建的 D3D11 设备 (同 GPU)
    bool Initialize(const NvencConfig& config, ID3D11Device* device);

    // 编码一帧: 将采集纹理拷入编码输入纹理后送入 NVENC, 同步取回一包码流
    // forceIdr: 强制关键帧 (对应协议 REQUEST_IDR)
    // 返回 false 表示会话状态已不可靠, 应 Destroy() 后重新 Initialize()
    bool Encode(ID3D11Texture2D* input, uint64_t ptsUs, bool forceIdr, EncodedPacket& out);

    // 冲刷编码器: 输出队列中剩余码流, 末包带 END_OF_STREAM 标志
    bool Flush(std::vector<EncodedPacket>& tailPackets);

    // 取 VPS/SPS/PPS 配置数据 (flags = CONFIG_FRAME), 初始化后即可取得
    bool GetConfigPacket(EncodedPacket& out) const;

    // 释放编码会话与所有缓冲 (幂等)
    void Destroy();

    bool IsInitialized() const;

    // 最近一次 NVENC 调用的状态码 (NV_ENC_SUCCESS = 成功)
    NVENCSTATUS GetLastStatus() const;

    // 运行时探测: NvEncodeAPI64.dll 是否存在且导出创建入口
    static bool IsRuntimeAvailable();

private:
    struct PendingFrame {
        uint64_t ptsUs = 0;
        bool forceIdr = false;
    };

    bool LoadApi();               // LoadLibrary + NvEncodeAPICreateInstance
    bool OpenSession();           // nvEncOpenEncodeSessionEx (D3D11)
    bool InitEncoder();           // preset + nvEncInitializeEncoder
    bool CreateOutputBuffer();    // nvEncCreateBitstreamBuffer
    bool CreateInputTexture();    // D3D11 B8G8R8A8_UNORM 纹理
    bool RegisterInputTexture();  // nvEncRegisterResource
    bool ReadSequenceParams();    // nvEncGetSequenceParams (VPS/SPS/PPS)
    bool LockPacket(EncodedPacket& out);  // nvEncLockBitstream / UnlockBitstream

    HMODULE m_dll = nullptr;
    NV_ENCODE_API_FUNCTION_LIST m_api{};
    bool m_apiLoaded = false;

    void* m_encoder = nullptr;             // NVENC 编码会话句柄
    NV_ENC_REGISTERED_PTR m_registeredResource = nullptr;
    NV_ENC_OUTPUT_PTR m_bitstreamBuffer = nullptr;

    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_context;
    ComPtr<ID3D11Texture2D> m_inputTexture;

    NvencConfig m_config;
    uint32_t m_fpsNum = 60;
    uint32_t m_fpsDen = 1;

    std::vector<uint8_t> m_seqData;     // VPS/SPS/PPS (Annex-B)
    std::deque<PendingFrame> m_pending; // 已提交、待取回码流的帧 (按序)

    NVENCSTATUS m_lastStatus = NV_ENC_SUCCESS;
};

} // namespace encoder
} // namespace uss
