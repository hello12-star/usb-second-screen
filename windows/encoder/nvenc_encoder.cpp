/**
 * USB Second Screen - NVIDIA NVENC 硬件编码实现
 *
 * 关键 API 调用链:
 *   LoadLibrary("NvEncodeAPI64.dll") -> GetProcAddress("NvEncodeAPICreateInstance")
 *     -> NV_ENCODE_API_FUNCTION_LIST
 *   nvEncOpenEncodeSessionEx (NV_ENC_DEVICE_TYPE_DIRECTX11)
 *     -> nvEncGetEncodePresetConfigEx (P1..P4 + LOW_LATENCY)
 *     -> nvEncInitializeEncoder (HEVC, frameIntervalP=1, CBR, VBV=1帧)
 *     -> nvEncCreateBitstreamBuffer / nvEncRegisterResource
 *   每帧: CopyResource -> nvEncMapInputResource -> nvEncEncodePicture
 *          -> nvEncLockBitstream (Annex-B 码流) -> nvEncUnlockBitstream
 *          -> nvEncUnmapInputResource
 *   结束: nvEncEncodePicture(NV_ENC_PIC_FLAG_EOS) 排空队列
 */

#include "nvenc_encoder.h"

#include <cstdio>
#include <cstring>

namespace uss {
namespace encoder {
namespace {

// NvEncodeAPICreateInstance 动态入口 (自定义 typedef, 避免与 SDK 头文件重名)
typedef NVENCSTATUS(NVENCAPI* PfnNvEncodeApiCreateInstance)(
    NV_ENCODE_API_FUNCTION_LIST* functionList);

// 协议帧标志
constexpr uint8_t kFlagKeyFrame = protocol::FrameFlag::KEY_FRAME;
constexpr uint8_t kFlagConfigFrame = protocol::FrameFlag::CONFIG_FRAME;
constexpr uint8_t kFlagEndOfStream = protocol::FrameFlag::END_OF_STREAM;

// codec -> NV_ENC_CODEC_*_GUID (protocol::VideoCodec)
GUID CodecGuidOf(protocol::VideoCodec codec)
{
    return (codec == protocol::VideoCodec::H264) ? NV_ENC_CODEC_H264_GUID
                                                 : NV_ENC_CODEC_HEVC_GUID;
}

// qualityLevel (1..4) -> NV_ENC_PRESET_P1..P4_GUID
GUID PresetGuidOf(uint32_t qualityLevel)
{
    switch (qualityLevel) {
    case 1:
        return NV_ENC_PRESET_P1_GUID;
    case 3:
        return NV_ENC_PRESET_P3_GUID;
    case 4:
        return NV_ENC_PRESET_P4_GUID;
    case 2:
    default:
        return NV_ENC_PRESET_P2_GUID;
    }
}

// profile: H.265 用 Main (8bit 4:2:0), H.264 用 High
GUID ProfileGuidOf(protocol::VideoCodec codec)
{
    return (codec == protocol::VideoCodec::H264) ? NV_ENC_H264_PROFILE_HIGH_GUID
                                                 : NV_ENC_HEVC_PROFILE_MAIN_GUID;
}

} // namespace

NvencBackend::NvencBackend() = default;

NvencBackend::~NvencBackend()
{
    Destroy();
}

bool NvencBackend::IsRuntimeAvailable()
{
    HMODULE dll = ::LoadLibraryW(L"NvEncodeAPI64.dll");
    if (dll == nullptr) {
        dll = ::LoadLibraryW(L"NvEncodeAPI.dll");
    }
    if (dll == nullptr) {
        return false;
    }
    const bool ok =
        (::GetProcAddress(dll, "NvEncodeAPICreateInstance") != nullptr);
    ::FreeLibrary(dll);
    return ok;
}

bool NvencBackend::LoadApi()
{
    if (m_apiLoaded) {
        return true;
    }

    // 运行时动态加载, 不依赖 NVENC 导入库
    m_dll = ::LoadLibraryW(L"NvEncodeAPI64.dll");
    if (m_dll == nullptr) {
        m_dll = ::LoadLibraryW(L"NvEncodeAPI.dll");  // 32 位回退
    }
    if (m_dll == nullptr) {
        return false;
    }

    const auto createInstance = reinterpret_cast<PfnNvEncodeApiCreateInstance>(
        reinterpret_cast<void*>(
            ::GetProcAddress(m_dll, "NvEncodeAPICreateInstance")));
    if (createInstance == nullptr) {
        ::FreeLibrary(m_dll);
        m_dll = nullptr;
        return false;
    }

    std::memset(&m_api, 0, sizeof(m_api));
    m_api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    m_lastStatus = createInstance(&m_api);
    if (m_lastStatus != NV_ENC_SUCCESS) {
        ::FreeLibrary(m_dll);
        m_dll = nullptr;
        return false;
    }

    m_apiLoaded = true;
    return true;
}

bool NvencBackend::OpenSession()
{
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open{};
    open.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    open.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;  // 绑定 D3D11 设备 (DIRECTX 亦适用于 D3D11)
    open.device = m_device.Get();
    open.apiVersion = NVENCAPI_VERSION;

    m_lastStatus = m_api.nvEncOpenEncodeSessionEx(&open, &m_encoder);
    return m_lastStatus == NV_ENC_SUCCESS;
}

bool NvencBackend::InitEncoder()
{
    const GUID codecGuid = CodecGuidOf(m_config.codec);
    const GUID presetGuid = PresetGuidOf(m_config.qualityLevel);

    // 先取驱动给的低延迟预设配置, 再在其基础上定制
    NV_ENC_PRESET_CONFIG presetConfig{};
    presetConfig.version = NV_ENC_PRESET_CONFIG_VER;
    presetConfig.presetCfg.version = NV_ENC_CONFIG_VER;
    m_lastStatus = m_api.nvEncGetEncodePresetConfigEx(
        m_encoder, codecGuid, presetGuid, NV_ENC_TUNING_INFO_LOW_LATENCY,
        &presetConfig);
    if (m_lastStatus != NV_ENC_SUCCESS) {
        return false;
    }

    NV_ENC_CONFIG encConfig = presetConfig.presetCfg;
    encConfig.version = NV_ENC_CONFIG_VER;
    encConfig.profileGUID = ProfileGuidOf(m_config.codec);
    // gopLength == 0 表示"未显式指定, 用后端默认" (session 层约定):
    // 30 = 既有调优值 (60fps 下残影最多持续 0.5s)。
    // 回填解析后的实际值, 供会话层日志显示与 GUI 读取。
    m_config.gopLength =
        (m_config.gopLength != 0) ? m_config.gopLength : 30;
    encConfig.gopLength = m_config.gopLength;
    encConfig.frameIntervalP = 1;                      // 无 B 帧, 低延迟
    encConfig.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;  // CBR 码率控制

    // VBV 缓冲 = vbvFrameCount 帧的数据量
    //
    // 【为什么不能是 1 帧】
    // VBV 是编码器的"码率水桶": 每帧可用的比特受它约束。
    // 取 1 帧时, 单帧上限 ≈ bitrate/fps (20Mbps@60fps 约 41KB)。
    // 高动态内容 (视频播放、快速滚动) 单帧需要的比特远超这个值,
    // 编码器只能强行大幅压缩 -> 块效应/马赛克/局部花屏。
    // 实测刷抖音时: 码率上不去 (目标 20M 实测 9M), fps 掉到 25-35,
    //               画面时不时局部闪花。
    // 取 2-3 帧可让编码器在帧间平滑比特分配, 高动态帧能临时借用蓄水池,
    // 代价是增加约 1 帧 (16ms) 的端到端延迟 —— 对副屏用途可接受。
    const uint64_t vbvBytes =
        (static_cast<uint64_t>(m_config.bitrateBps) * m_fpsDen * m_config.vbvFrameCount) /
        m_fpsNum;
    encConfig.rcParams.averageBitRate = m_config.bitrateBps;
    encConfig.rcParams.maxBitRate = m_config.bitrateBps;
    encConfig.rcParams.vbvBufferSize = static_cast<uint32_t>(vbvBytes);
    encConfig.rcParams.vbvInitialDelay = static_cast<uint32_t>(vbvBytes);

    NV_ENC_INITIALIZE_PARAMS init{};
    init.version = NV_ENC_INITIALIZE_PARAMS_VER;
    init.encodeGUID = codecGuid;
    init.presetGUID = presetGuid;
    init.encodeWidth = m_config.width;
    init.encodeHeight = m_config.height;
    init.darWidth = m_config.width;
    init.darHeight = m_config.height;
    init.frameRateNum = m_fpsNum;
    init.frameRateDen = m_fpsDen;
    init.enableEncodeAsync = 0;  // 同步模式, 低延迟
    init.enablePTD = 1;          // 帧类型由编码器决策
    init.tuningInfo = NV_ENC_TUNING_INFO_LOW_LATENCY;
    init.encodeConfig = &encConfig;

    m_lastStatus = m_api.nvEncInitializeEncoder(m_encoder, &init);
    return m_lastStatus == NV_ENC_SUCCESS;
}

bool NvencBackend::CreateOutputBuffer()
{
    NV_ENC_CREATE_BITSTREAM_BUFFER create{};
    create.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    create.size = 0;  // 0 = 使用驱动默认大小

    m_lastStatus = m_api.nvEncCreateBitstreamBuffer(m_encoder, &create);
    if (m_lastStatus != NV_ENC_SUCCESS) {
        return false;
    }
    m_bitstreamBuffer = create.bitstreamBuffer;
    return m_bitstreamBuffer != nullptr;
}

bool NvencBackend::CreateInputTexture()
{
    // B8G8R8A8_UNORM 的内存布局与 NV_ENC_BUFFER_FORMAT_ARGB 一致
    //
    // 关键: BindFlags 必须包含 D3D11_BIND_RENDER_TARGET。
    // NVENC 对 DIRECTX 资源要求其可作为渲染目标 (驱动内部以 render target 视图访问),
    // 只给 BIND_SHADER_RESOURCE 会在 nvEncMapInputResource / nvEncEncodePicture
    // 阶段返回 NV_ENC_ERR_INVALID_PARAM(8)。
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = m_config.width;
    desc.Height = m_config.height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = 0;

    const HRESULT hr = m_device->CreateTexture2D(&desc, nullptr, &m_inputTexture);
    if (FAILED(hr)) {
        std::printf("  [NVENC诊断] CreateTexture2D 失败 hr=0x%08lX\n",
                     static_cast<unsigned long>(hr));
        return false;
    }
    return true;
}

bool NvencBackend::RegisterInputTexture()
{
    NV_ENC_REGISTER_RESOURCE reg{};
    reg.version = NV_ENC_REGISTER_RESOURCE_VER;
    reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;  // D3D11 纹理
    reg.width = m_config.width;
    reg.height = m_config.height;
    // DirectX 资源: pitch 填 0, NVENC 从 D3D11 纹理自动取得行跨距
    reg.pitch = 0;
    reg.resourceToRegister = m_inputTexture.Get();
    reg.bufferFormat = NV_ENC_BUFFER_FORMAT_ARGB;  // 对应 B8G8R8A8_UNORM

    m_lastStatus = m_api.nvEncRegisterResource(m_encoder, &reg);
    if (m_lastStatus != NV_ENC_SUCCESS) {
        return false;
    }
    m_registeredResource = reg.registeredResource;
    return m_registeredResource != nullptr;
}

bool NvencBackend::ReadSequenceParams()
{
    uint8_t buffer[2048];
    uint32_t payloadSize = 0;

    NV_ENC_SEQUENCE_PARAM_PAYLOAD payload{};
    payload.version = NV_ENC_SEQUENCE_PARAM_PAYLOAD_VER;
    payload.inBufferSize = static_cast<uint32_t>(sizeof(buffer));
    payload.spsId = 0;
    payload.ppsId = 0;
    payload.spsppsBuffer = buffer;
    payload.outSPSPPSPayloadSize = &payloadSize;

    m_lastStatus = m_api.nvEncGetSequenceParams(m_encoder, &payload);
    if (m_lastStatus != NV_ENC_SUCCESS) {
        return false;
    }

    m_seqData.assign(buffer, buffer + payloadSize);
    return !m_seqData.empty();
}

bool NvencBackend::Initialize(const EncoderConfig& config, ID3D11Device* device)
{
    Destroy();

    if (device == nullptr || config.width == 0 || config.height == 0) {
        return false;
    }

    m_config = config;
    m_fpsNum = (config.fpsNum != 0) ? config.fpsNum : 60;
    m_fpsDen = (config.fpsDen != 0) ? config.fpsDen : 1;

    m_device = device;
    device->GetImmediateContext(&m_context);

    if (!LoadApi()) {
        // 诊断: 输出 LoadApi 内部失败到的具体状态码
        //   常见原因: 驱动版本过旧或 NvEncodeAPI64.dll 与 SDK 头文件的
        //   NV_ENCODE_API_FUNCTION_LIST_VER 不匹配 (返回 NV_ENC_ERR_INVALID_VERSION)
        std::printf("  [NVENC诊断] LoadApi 失败, status=%d (14=INVALID_VERSION)\n",
                     static_cast<int>(m_lastStatus));
        Destroy();
        return false;
    }
    if (!OpenSession()) {
        std::printf("  [NVENC诊断] OpenSession 失败, status=%d "
                     "(4=INVALID_DEVICE, 14=INVALID_VERSION, 1=UNSUPPORTED_DEVICE)\n",
                     static_cast<int>(m_lastStatus));
        Destroy();
        return false;
    }
    if (!InitEncoder()) {
        std::printf("  [NVENC诊断] InitEncoder 失败, status=%d "
                     "(7=INVALID_PARAM, 14=INVALID_VERSION, 11=ENCODER_NOT_INITIALIZED)\n",
                     static_cast<int>(m_lastStatus));
        Destroy();
        return false;
    }
    if (!CreateOutputBuffer()) {
        std::printf("  [NVENC诊断] CreateOutputBuffer 失败, status=%d\n",
                     static_cast<int>(m_lastStatus));
        Destroy();
        return false;
    }
    if (!CreateInputTexture()) {
        std::printf("  [NVENC诊断] CreateInputTexture 失败, status=%d\n",
                     static_cast<int>(m_lastStatus));
        Destroy();
        return false;
    }
    if (!RegisterInputTexture()) {
        std::printf("  [NVENC诊断] RegisterInputTexture 失败, status=%d\n",
                     static_cast<int>(m_lastStatus));
        Destroy();
        return false;
    }
    if (!ReadSequenceParams()) {
        std::printf("  [NVENC诊断] ReadSequenceParams 失败, status=%d\n",
                     static_cast<int>(m_lastStatus));
        Destroy();
        return false;
    }

    m_pending.clear();
    return true;
}

bool NvencBackend::LockPacket(EncodedPacket& out)
{
    NV_ENC_LOCK_BITSTREAM lock{};
    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = m_bitstreamBuffer;
    lock.doNotWait = 0;  // 同步等待

    m_lastStatus = m_api.nvEncLockBitstream(m_encoder, &lock);
    if (m_lastStatus != NV_ENC_SUCCESS) {
        return false;
    }

    const auto* bytes = static_cast<const uint8_t*>(lock.bitstreamBufferPtr);
    out.data.assign(bytes, bytes + lock.bitstreamSizeInBytes);

    out.keyFrame = (lock.pictureType == NV_ENC_PIC_TYPE_IDR) ||
                   (lock.pictureType == NV_ENC_PIC_TYPE_I);
    out.flags = out.keyFrame ? kFlagKeyFrame : 0;

    // 同步 + frameIntervalP=1: 一进一出, 按提交顺序对应回时间戳
    if (!m_pending.empty()) {
        out.ptsUs = m_pending.front().ptsUs;
        if (m_pending.front().forceIdr) {
            out.keyFrame = true;
            out.flags |= kFlagKeyFrame;
        }
        m_pending.pop_front();
    }

    m_api.nvEncUnlockBitstream(m_encoder, lock.outputBitstream);
    return true;
}

bool NvencBackend::Encode(ID3D11Texture2D* input, uint64_t ptsUs, bool forceIdr,
                          EncodedPacket& out)
{
    out = EncodedPacket{};

    if (m_encoder == nullptr || input == nullptr) {
        std::printf("  [NVENC诊断] Encode 早退: m_encoder=%p input=%p\n",
                     m_encoder, static_cast<void*>(input));
        m_lastStatus = NV_ENC_ERR_ENCODER_NOT_INITIALIZED;
        return false;
    }

    D3D11_TEXTURE2D_DESC inputDesc{};
    input->GetDesc(&inputDesc);
    if (inputDesc.Width != m_config.width ||
        inputDesc.Height != m_config.height) {
        // 诊断: 明确区分「尺寸不匹配」与真正的 NVENC 错误
        std::printf("  [NVENC诊断] 输入尺寸不匹配(早退): 帧=%ux%u 配置=%ux%u\n",
                     inputDesc.Width, inputDesc.Height, m_config.width, m_config.height);
        m_lastStatus = NV_ENC_ERR_INVALID_PARAM;
        return false;
    }

    // 采集纹理 -> 编码输入纹理 (同一 D3D11 设备内的 GPU 拷贝)
    m_context->CopyResource(m_inputTexture.Get(), input);

    // 诊断: 确认输入纹理尺寸与注册尺寸一致
    D3D11_TEXTURE2D_DESC ownDesc{};
    m_inputTexture->GetDesc(&ownDesc);
    if (ownDesc.Width != m_config.width || ownDesc.Height != m_config.height) {
        std::printf("  [NVENC诊断] 输入纹理尺寸不匹配: 纹理=%ux%u, 配置=%ux%u\n",
                     ownDesc.Width, ownDesc.Height, m_config.width, m_config.height);
    }

    // 注册资源映射为 NVENC 输入
    NV_ENC_MAP_INPUT_RESOURCE map{};
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = m_registeredResource;
    map.subResourceIndex = 0;

    m_lastStatus = m_api.nvEncMapInputResource(m_encoder, &map);
    if (m_lastStatus != NV_ENC_SUCCESS) {
        std::printf("  [NVENC诊断] nvEncMapInputResource 失败 status=%d\n",
                     static_cast<int>(m_lastStatus));
        return false;
    }

    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = m_config.width;
    pic.inputHeight = m_config.height;
    // 【关键修复 1】inputPitch 对 DirectX 资源应填 0, 让 NVENC 从 D3D11 纹理
    // 自动取得行跨距 (D3D 纹理的 RowPitch 可能因对齐而 ≠ width*4)。
    // 官方 nvEncoderD3DInterop 示例即填 0。
    pic.inputPitch = 0;
    pic.encodePicFlags = forceIdr ? NV_ENC_PIC_FLAG_FORCEIDR : 0;
    pic.inputTimeStamp = static_cast<uint64_t>(ptsUs);
    // 【关键修复 2】inputBuffer 必须用 mappedResource (NV_ENC_MAP_INPUT_RESOURCE
    // 的输出字段), 而不是 inputResource (那是注册时的输入字段, 类型不同)。
    pic.inputBuffer = map.mappedResource;
    pic.outputBitstream = m_bitstreamBuffer;
    // 【关键修复 3】bufferFmt 必须用映射后返回的格式 (map.mappedBufferFmt),
    // 而非硬编码 ARGB。NVENC 对 DirectX 纹理可能返回不同的内部格式。
    pic.bufferFmt = map.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    // enablePTD=1 时由编码器自行决定帧类型, 客户端必须置为 UNKNOWN(0xFF)。
    pic.pictureType = NV_ENC_PIC_TYPE_UNKNOWN;

    m_lastStatus = m_api.nvEncEncodePicture(m_encoder, &pic);
    m_api.nvEncUnmapInputResource(m_encoder, map.mappedResource);
    if (m_lastStatus != NV_ENC_SUCCESS) {
        // 诊断: 区分是 EncodePicture 本身失败还是后续 LockPacket
        std::printf("  [NVENC诊断] nvEncEncodePicture 失败 status=%d "
                     "(8=INVALID_PARAM), 尺寸=%ux%u pitch=%u fmt=%d\n",
                     static_cast<int>(m_lastStatus), m_config.width, m_config.height,
                     pic.inputPitch, static_cast<int>(pic.bufferFmt));
        return false;
    }

    m_pending.push_back(PendingFrame{ptsUs, forceIdr});
    if (!LockPacket(out)) {
        // 取码流失败: 会话状态已不可靠, 清空队列后由上层重建 (见头文件注释)
        m_pending.clear();
        return false;
    }
    return true;
}

bool NvencBackend::Flush(std::vector<EncodedPacket>& tailPackets)
{
    tailPackets.clear();
    if (m_encoder == nullptr) {
        return true;
    }

    // EOS 帧: 通知编码器结束并排空内部队列
    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.encodePicFlags = NV_ENC_PIC_FLAG_EOS;

    m_lastStatus = m_api.nvEncEncodePicture(m_encoder, &pic);
    if (m_lastStatus != NV_ENC_SUCCESS) {
        return false;
    }

    // 持续取回剩余码流, 直到无可取回
    for (;;) {
        EncodedPacket packet;
        if (!LockPacket(packet)) {
            break;
        }
        tailPackets.push_back(std::move(packet));
    }

    if (!tailPackets.empty()) {
        tailPackets.back().flags |= kFlagEndOfStream;
    }
    return true;
}

bool NvencBackend::GetConfigPacket(EncodedPacket& out) const
{
    out = EncodedPacket{};
    if (m_seqData.empty()) {
        return false;
    }

    // VPS/SPS/PPS (Annex-B), 供对端初始化解码器
    out.data = m_seqData;
    out.flags = kFlagConfigFrame;
    out.ptsUs = 0;
    out.keyFrame = false;
    return true;
}

void NvencBackend::Destroy()
{
    if (m_encoder != nullptr && m_apiLoaded) {
        if (m_registeredResource != nullptr) {
            m_api.nvEncUnregisterResource(m_encoder, m_registeredResource);
        }
        if (m_bitstreamBuffer != nullptr) {
            m_api.nvEncDestroyBitstreamBuffer(m_encoder, m_bitstreamBuffer);
        }
        m_api.nvEncDestroyEncoder(m_encoder);
    }

    m_encoder = nullptr;
    m_registeredResource = nullptr;
    m_bitstreamBuffer = nullptr;
    m_pending.clear();
    m_seqData.clear();

    m_inputTexture.Reset();
    m_context.Reset();
    m_device.Reset();

    if (m_dll != nullptr) {
        ::FreeLibrary(m_dll);
        m_dll = nullptr;
    }
    std::memset(&m_api, 0, sizeof(m_api));
    m_apiLoaded = false;
}

bool NvencBackend::IsInitialized() const
{
    return m_encoder != nullptr && m_bitstreamBuffer != nullptr;
}

NVENCSTATUS NvencBackend::GetLastStatus() const
{
    return m_lastStatus;
}

} // namespace encoder
} // namespace uss
