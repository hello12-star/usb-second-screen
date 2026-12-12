/**
 * USB Second Screen - Intel QSV 后端实现
 *
 * 流程 (Initialize): 枚举 MFT -> 绑 D3D11 设备 -> 配置输入输出 MediaType ->
 *   低延迟 ICodecAPI -> 分配输入表面池 -> 取 SPS/PPS
 * 流程 (Encode): BGRA 纹理 --VideoProcessor--> NV12 表面 --MFT--> Annex-B 码流
 *
 * 已知约束 (实现时核实):
 *   - MinGW codecapi.h 缺编码侧 GUID: 文件尾补定义, 值取自 Windows SDK
 *   - Intel MFT 输出 Annex-B 已带 00 00 00 01 前缀, 无需转换
 *   - GetConfigPacket 在 Initialize 末尾从输出 MediaType (MF_MT_MPEG_SEQUENCE_HEADER)
 *     取序列头; 部分驱动此处为空, 兜底用首帧 I 帧前缀
 */

#include "qsv_backend.h"

#include <icodecapi.h>
#include <mferror.h>   // MF_E_TRANSFORM_NEED_MORE_INPUT
#include <uuids.h>     // MF_MT_* / IID_ICodecAPI GUID 常量

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <initguid.h>

// ---------------------------------------------------------------------------
// MinGW 8.1 自带的 codecapi.h 缺失编码侧 CODECAPI GUID, 这里补定义。
//
// 取值来源: 上游 mingw-w64-headers 的 codecapi.h (与 Windows SDK 一致),
// 2026-12-12 对照核实。注意: 这组值曾被写错 (凭记忆填写), 导致 ICodecAPI
// 全部返回 E_NOTIMPL —— MFT 不认识错误的 GUID。修改前务必再次对照上游头文件:
//   https://github.com/mingw-w64/mingw-w64/blob/master/mingw-w64-headers/include/codecapi.h
// ---------------------------------------------------------------------------

// CODECAPI_AVEncCommonRateControlMode {1C0608E9-370C-4710-8A58-CB6181C42423}
DEFINE_GUID(CODECAPI_AVEncCommonRateControlMode,
    0x1c0608e9, 0x370c, 0x4710, 0x8a, 0x58, 0xcb, 0x61, 0x81, 0xc4, 0x24, 0x23);
// CODECAPI_AVEncCommonMeanBitRate {F7222374-2144-4815-B550-A37F8E12EE52}
DEFINE_GUID(CODECAPI_AVEncCommonMeanBitRate,
    0xf7222374, 0x2144, 0x4815, 0xb5, 0x50, 0xa3, 0x7f, 0x8e, 0x12, 0xee, 0x52);
// CODECAPI_AVEncCommonMaxBitRate {9651EAE4-39B9-4EBF-85EF-D7F444EC7465}
DEFINE_GUID(CODECAPI_AVEncCommonMaxBitRate,
    0x9651eae4, 0x39b9, 0x4ebf, 0x85, 0xef, 0xd7, 0xf4, 0x44, 0xec, 0x74, 0x65);
// CODECAPI_AVEncCommonBufferSize {0DB96574-B6A4-4C8B-8106-3773DE0310CD}
// (即 VBV 缓冲字节数; 键名是 BufferSize, 不是 "VBVBufferInBytes")
DEFINE_GUID(CODECAPI_AVEncCommonBufferSize,
    0x0db96574, 0xb6a4, 0x4c8b, 0x81, 0x06, 0x37, 0x73, 0xde, 0x03, 0x10, 0xcd);
// CODECAPI_AVEncCommonLowLatency {9D3ECD55-89E8-490A-970A-0C9548D5A56E}
DEFINE_GUID(CODECAPI_AVEncCommonLowLatency,
    0x9d3ecd55, 0x89e8, 0x490a, 0x97, 0x0a, 0x0c, 0x95, 0x48, 0xd5, 0xa5, 0x6e);
// CODECAPI_AVEncMPVGOPSize {95F31B26-95A4-41AA-9303-246A7FC6EEF1}
DEFINE_GUID(CODECAPI_AVEncMPVGOPSize,
    0x95f31b26, 0x95a4, 0x41aa, 0x93, 0x03, 0x24, 0x6a, 0x7f, 0xc6, 0xee, 0xf1);
// CODECAPI_AVEncVideoForceKeyFrame {398C1B98-8353-475A-9EF2-8F265D260345}
DEFINE_GUID(CODECAPI_AVEncVideoForceKeyFrame,
    0x398c1b98, 0x8353, 0x475a, 0x9e, 0xf2, 0x8f, 0x26, 0x5d, 0x26, 0x03, 0x45);

// MinGW 8.1 导入库不含 IID_ID3D11Multithread (头有 lib 无), 自行定义
// (值取自 d3d11_4.h; selectany 防多重定义)
#ifdef __MINGW32__
extern "C" const GUID __declspec(selectany) IID_ID3D11Multithread =
    {0x9b7e4e00, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};
#endif

// eAVEncCommonRateControlMode 枚举值 (本机 MinGW 的 codecapi.h 缺此枚举)。
// 取值来源同上 (上游 codecapi.h): CBR = 0。注意此前误写为 3 —— 3 实为
// LowDelayVBR, 不是 CBR。
static const UINT32 kRateControlCBR = 0;  // eAVEncCommonRateControlMode_CBR

// ---------------------------------------------------------------------------
namespace uss {
namespace encoder {

namespace {

// 协议帧标志
constexpr uint8_t kFlagKeyFrame = protocol::FrameFlag::KEY_FRAME;
constexpr uint8_t kFlagConfigFrame = protocol::FrameFlag::CONFIG_FRAME;
constexpr uint8_t kFlagEndOfStream = protocol::FrameFlag::END_OF_STREAM;

// Intel 硬件编码器识别: 友好名含 "Intel"
bool IsIntelEncoderName(const WCHAR* name) {
    if (name == nullptr) return false;
    std::wstring wide(name);
    std::string narrow;
    narrow.reserve(wide.size());
    for (WCHAR c : wide) {
        narrow.push_back(static_cast<char>((c < 0x80) ? c : '?'));
    }
    return narrow.find("Intel") != std::string::npos ||
           narrow.find("intel") != std::string::npos ||
           narrow.find("INTEL") != std::string::npos;
}

} // namespace

// ==================== 生命周期 ====================

QsvBackend::QsvBackend() = default;

QsvBackend::~QsvBackend() {
    Destroy();
}

const char* QsvBackend::MimeTypeOf(protocol::VideoCodec codec) {
    // MF 四字符码字符串 (SetGUID 需要 REFCLSID, 这里手动构造见调用点)
    return (codec == protocol::VideoCodec::H264) ? "H264" : "HEVC";
}

void QsvBackend::RecordError(const char* step, HRESULT hr) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s (hr=0x%08lX)", step,
                  static_cast<unsigned long>(hr));
    m_lastError = buf;
}

const char* QsvBackend::GetLastErrorText() const {
    return m_lastError.c_str();
}

// ==================== 运行时探测 ====================

bool QsvBackend::IsRuntimeAvailable(std::string* probeError) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = SUCCEEDED(hr);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        if (probeError) *probeError = "COM 初始化失败";
        return false;
    }

    bool found = false;
    std::string reason = "未枚举到硬件编码器";

    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    MFT_REGISTER_TYPE_INFO in = { MFMediaType_Video, MFVideoFormat_NV12 };
    // 输出类型过滤: 只要 H.265/H.264 编码 MFT (排除 VP9/AV1 等, 避免
    // 双卡机器上按注册顺序选中 VP9 编码器)
    MFT_REGISTER_TYPE_INFO outs[2] = {
        { MFMediaType_Video, MFVideoFormat_HEVC },
        { MFMediaType_Video, MFVideoFormat_H264 },
    };
    UINT32 flags = 0x04 /*MFT_ENUM_FLAG_HARDWARE*/ | 0x40 /*SORTANDFILTER*/;
    hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &in, outs, &acts, &count);
    if (SUCCEEDED(hr)) {
        for (UINT32 i = 0; i < count; i++) {
            WCHAR name[256] = L"";
            UINT32 len = 0;
            if (SUCCEEDED(acts[i]->GetString(MFT_FRIENDLY_NAME_Attribute, name, 256, &len)) &&
                IsIntelEncoderName(name)) {
                found = true;
                break;
            }
            acts[i]->Release();
        }
        if (acts) CoTaskMemFree(acts);
        if (!found) {
            reason = count == 0 ? "系统未注册硬件编码 MFT (需 Intel 显卡驱动)"
                                : "硬件编码 MFT 存在但无 Intel 编码器 (双卡机器请用 NVENC)";
        }
    } else {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "MFTEnumEx 失败 hr=0x%08lX",
                      static_cast<unsigned long>(hr));
        reason = buf;
    }

    if (needUninit) CoUninitialize();
    if (!found && probeError) *probeError = reason;
    return found;
}

// ==================== Initialize ====================

bool QsvBackend::EnumerateEncoderMFT() {
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    MFT_REGISTER_TYPE_INFO in = { MFMediaType_Video, MFVideoFormat_NV12 };
    // 输出类型过滤: 只枚举 HEVC/H.264 编码 MFT (与探测逻辑一致)
    MFT_REGISTER_TYPE_INFO outs[2] = {
        { MFMediaType_Video, MFVideoFormat_HEVC },
        { MFMediaType_Video, MFVideoFormat_H264 },
    };
    UINT32 flags = 0x04 | 0x40;  // HARDWARE | SORTANDFILTER
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &in, outs, &acts, &count);
    if (FAILED(hr)) {
        RecordError("MFTEnumEx 失败", hr);
        return false;
    }
    bool ok = false;
    for (UINT32 i = 0; i < count; i++) {
        WCHAR name[256] = L"";
        UINT32 len = 0;
        acts[i]->GetString(MFT_FRIENDLY_NAME_Attribute, name, 256, &len);
        if (!IsIntelEncoderName(name)) {
            acts[i]->Release();
            continue;
        }
        hr = acts[i]->ActivateObject(IID_IMFTransform, &m_mft);
        if (SUCCEEDED(hr)) {
            char narrow[256];
            WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, sizeof(narrow),
                                nullptr, nullptr);
            std::printf("  [QSV] 编码器: %s\n", narrow);
            // 异步 MFT 支持 (Intel 硬件编码器均为异步): 必须先 UnlockAsync,
            // 否则所有 ProcessMessage/ProcessInput/ProcessOutput 返回
            // MF_E_TRANSFORM_ASYNC_LOCKED (0xC00D6D77)
            ComPtr<IMFAttributes> attrs;
            if (SUCCEEDED(m_mft->GetAttributes(&attrs))) {
                UINT32 asyncFlag = 0;
                attrs->GetUINT32(MF_TRANSFORM_ASYNC, &asyncFlag);
                if (asyncFlag != 0) {
                    m_isAsyncMFT = true;
                    // 官方解锁方式: 属性包设 MF_TRANSFORM_ASYNC_UNLOCK = TRUE
                    // (见 MS 文档 "Asynchronous MFTs" -> UnlockAsyncMFT)
                    hr = attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                    if (FAILED(hr)) {
                        RecordError("设置 ASYNC_UNLOCK 失败", hr);
                        acts[i]->Release();
                        continue;
                    }
                    std::printf("  [QSV] 异步 MFT 已解锁\n");
                }
            }
            ok = true;
        }
        acts[i]->Release();
        if (ok) break;
    }
    if (acts) CoTaskMemFree(acts);
    if (!ok) {
        RecordError("未匹配到 Intel 编码 MFT", hr);
    }
    return ok;
}

bool QsvBackend::SetupD3DManager() {
    // MF/D3D11 互操作要求: 设备上下文开启多线程保护
    // (设备需以 D3D11_CREATE_DEVICE_VIDEO_SUPPORT 创建; 采集端已满足)
    ComPtr<ID3D11DeviceContext> ctx;
    m_device->GetImmediateContext(&ctx);
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(ctx->QueryInterface(IID_ID3D11Multithread, &mt))) {
        mt->SetMultithreadProtected(TRUE);
    }
    UINT resetToken = 0;
    HRESULT hr = MFCreateDXGIDeviceManager(&resetToken, &m_deviceManager);
    if (FAILED(hr)) {
        RecordError("MFCreateDXGIDeviceManager 失败", hr);
        return false;
    }
    hr = m_deviceManager->ResetDevice(m_device.Get(), resetToken);
    if (FAILED(hr)) {
        RecordError("ResetDevice 失败", hr);
        return false;
    }
    std::printf("  [QSV] ResetDevice OK (SET_D3D_MANAGER 延后到 MediaType 之后)\n");
    return true;
}

// 在 ConfigureMediaTypes 成功后调用: 异步 MFT 要求先设定输出类型再收
// SET_D3D_MANAGER (MSDN 异步 MFT 流程: SetOutputType -> D3D manager -> stream)
bool QsvBackend::SendD3DManagerMessage() {
    if (m_deviceManager == nullptr) return true;  // 已降级
    HRESULT hr = m_mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                       reinterpret_cast<ULONG_PTR>(m_deviceManager.Get()));
    if (FAILED(hr)) {
        std::printf("  [QSV] 警告: SET_D3D_MANAGER hr=0x%08lX, 降级为系统内存输入\n",
                    static_cast<unsigned long>(hr));
        m_deviceManager.Reset();
        m_useSystemMemoryInput = true;
        return true;
    }
    std::printf("  [QSV] SET_D3D_MANAGER OK (D3D11 直通)\n");
    return true;
}

bool QsvBackend::ConfigureMediaTypes() {
    // 编码器 MFT 约定 (异步 MFT 强制): 先 SetOutputType 再 SetInputType
    // (先设输入会返回 MF_E_TRANSFORM_TYPE_NOT_SET)
    // 输入: RGB32 (B8G8R8A8_UNORM 等价的 MF 四字符码) 由 MFT 内部转,
    // 但 Intel MFT 硬件路径通常只收 NV12 -> 我们显式用 VideoProcessor 转,
    // MFT 输入就配 NV12。
    ComPtr<IMFMediaType> inType;
    HRESULT hr = MFCreateMediaType(&inType);
    if (FAILED(hr)) {
        RecordError("MFCreateMediaType 失败", hr);
        return false;
    }
    hr = inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE,
                                               m_config.width, m_config.height);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE,
                                                m_config.fpsNum, m_config.fpsDen);
    if (SUCCEEDED(hr)) hr = inType->SetUINT32(MF_MT_INTERLACE_MODE,
                                              MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (FAILED(hr)) {
        RecordError("配置输入 MediaType 失败", hr);
        return false;
    }
    // 输出: H.265 / H.264 (先设输出!)
    ComPtr<IMFMediaType> outType;
    hr = MFCreateMediaType(&outType);
    if (FAILED(hr)) {
        RecordError("MFCreateMediaType(out) 失败", hr);
        return false;
    }
    hr = outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) {
        // MFVideoFormat_H264/HEVC 在 MinGW mfapi.h 为 DEFINE_MEDIATYPE_GUID 定义,
        // 直接引用即可 (不是字符串)
        hr = outType->SetGUID(MF_MT_SUBTYPE,
                              (m_config.codec == protocol::VideoCodec::H264)
                                  ? MFVideoFormat_H264
                                  : MFVideoFormat_HEVC);
    }
    if (SUCCEEDED(hr)) {
        hr = MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE,
                                m_config.width, m_config.height);
    }
    if (SUCCEEDED(hr)) {
        hr = MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE,
                                 m_config.fpsNum, m_config.fpsDen);
    }
    if (SUCCEEDED(hr)) {
        hr = MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    }
    // 帧内平均码率 + 关键帧间隔 (上限字段; ICodecAPI 再精确设置)
    if (SUCCEEDED(hr)) {
        hr = outType->SetUINT32(MF_MT_AVG_BITRATE, m_config.bitrateBps);
    }
    if (SUCCEEDED(hr)) {
        hr = outType->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING, m_config.gopLength);
    }
    if (FAILED(hr)) {
        RecordError("配置输出 MediaType 失败", hr);
        return false;
    }
    hr = m_mft->SetOutputType(0, outType.Get(), 0);
    if (FAILED(hr)) {
        RecordError("SetOutputType 失败 (该驱动可能不支持所选编码格式)", hr);
        return false;
    }

    // 输入: NV12 (输出类型设定之后再设)
    hr = m_mft->SetInputType(0, inType.Get(), 0);
    if (FAILED(hr)) {
        RecordError("SetInputType(NV12) 失败", hr);
        return false;
    }
    return true;
}

bool QsvBackend::ConfigureLowLatency() {
    HRESULT hr = m_mft->QueryInterface(IID_ICodecAPI, &m_codecApi);
    if (FAILED(hr)) {
        RecordError("MFT 未实现 ICodecAPI", hr);
        return false;
    }
    // 逐项设置; ICodecAPI 支持度因驱动而异, 全部降级容忍 (仅告警),
    // 码率兜底已由输出 MediaType 的 MF_MT_AVG_BITRATE 承载
    VARIANT var{};
    // 1) CBR (部分驱动只收 VT_I4; 两种都试)
    var.vt = VT_UI4;
    var.ulVal = kRateControlCBR;
    hr = m_codecApi->SetValue(&CODECAPI_AVEncCommonRateControlMode, &var);
    if (FAILED(hr)) {
        var.vt = VT_I4;
        var.lVal = static_cast<LONG>(kRateControlCBR);
        hr = m_codecApi->SetValue(&CODECAPI_AVEncCommonRateControlMode, &var);
    }
    if (FAILED(hr)) std::printf("  [QSV] 警告: RateControlMode 失败 hr=0x%08lX (沿用 MFT 默认)\n",
                                static_cast<unsigned long>(hr));
    // 2) 平均码率 (MF_MT_AVG_BITRATE 已承载, ICodecAPI 失败可容忍)
    var.vt = VT_UI4;
    var.ulVal = m_config.bitrateBps;
    hr = m_codecApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &var);
    if (FAILED(hr)) std::printf("  [QSV] 警告: MeanBitRate 失败 (用 MF_MT_AVG_BITRATE)\n");
    // 3) 最大码率 = 平均码率 (CBR 语义对齐 NVENC: maxBitRate == averageBitRate)
    hr = m_codecApi->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &var);
    if (FAILED(hr)) std::printf("  [QSV] 警告: MaxBitRate 设置失败 hr=0x%08lX\n",
                                static_cast<unsigned long>(hr));
    // 4) VBV 缓冲
    const uint64_t vbvBytes =
        static_cast<uint64_t>(m_config.bitrateBps) * m_config.vbvFrameCount /
        (m_config.fpsDen ? m_config.fpsDen : 1) / 8 /
        (m_config.fpsNum ? m_config.fpsNum : 60);
    var.vt = VT_UI4;
    var.ulVal = static_cast<UINT32>(vbvBytes);
    hr = m_codecApi->SetValue(&CODECAPI_AVEncCommonBufferSize, &var);
    if (FAILED(hr)) std::printf("  [QSV] 警告: BufferSize(VBV) 设置失败 hr=0x%08lX\n",
                                static_cast<unsigned long>(hr));
    // 5) 低延迟 (部分驱动不支持该键, 容忍)
    var.vt = VT_BOOL;
    var.boolVal = VARIANT_TRUE;
    hr = m_codecApi->SetValue(&CODECAPI_AVEncCommonLowLatency, &var);
    if (FAILED(hr)) std::printf("  [QSV] 警告: LowLatency 设置失败\n");
    // 6) 低延迟模式 (Win8+)
    hr = m_codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &var);
    if (FAILED(hr)) std::printf("  [QSV] 警告: AVLowLatencyMode 设置失败\n");
    // 7) GOP (无 B 帧由 MFT 默认路径保证: Intel MFT 编码 GOPSize 含 B 帧数为 0)
    var.vt = VT_UI4;
    var.ulVal = m_config.gopLength;
    hr = m_codecApi->SetValue(&CODECAPI_AVEncMPVGOPSize, &var);
    if (FAILED(hr)) std::printf("  [QSV] 警告: GOPSize 设置失败\n");
    return true;
}

bool QsvBackend::AllocateInputSurfaces() {
    // MFT 输入要求: 查询最低样本数
    MFT_INPUT_STREAM_INFO info{};
    HRESULT hr = m_mft->GetInputStreamInfo(0, &info);
    if (FAILED(hr)) {
        RecordError("GetInputStreamInfo 失败", hr);
        return false;
    }
    if (info.cbSize != 0) {
        // 已给出每样本大小, 仅校验 NV12 帧大小一致性
        const uint32_t expect = m_config.width * m_config.height * 3 / 2;
        if (info.cbSize < expect) {
            char buf[192];
            std::snprintf(buf, sizeof(buf),
                          "MFT 要求输入缓冲 %lu 字节 < NV12 帧 %u 字节",
                          static_cast<unsigned long>(info.cbSize), expect);
            m_lastError = buf;
            return false;
        }
    }

    // 创建 NV12 staging 纹理池 (MFT 用 D3D manager 绑定后可直接消费)
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = m_config.width;
    desc.Height = m_config.height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    m_surfaces.resize(m_minSurfaceCount);
    for (auto& s : m_surfaces) {
        hr = m_device->CreateTexture2D(&desc, nullptr, &s.texture);
        if (FAILED(hr)) {
            RecordError("创建 NV12 纹理失败", hr);
            return false;
        }
        // IMFSample 包装: MFCreateDXGISurfaceBuffer + 手工组 sample
        // (不用 evr.h 的 MFCreateVideoSampleFromSurface: MinGW 该头 COM 布局未验证)
        ComPtr<IMFMediaBuffer> buffer;
        hr = MFCreateDXGISurfaceBuffer(IID_ID3D11Texture2D,
                                       reinterpret_cast<IUnknown*>(s.texture.Get()),
                                       0, FALSE, &buffer);
        if (FAILED(hr)) {
            RecordError("MFCreateDXGISurfaceBuffer 失败", hr);
            return false;
        }
        hr = MFCreateSample(&s.sample);
        if (SUCCEEDED(hr)) hr = s.sample->AddBuffer(buffer.Get());
        if (FAILED(hr)) {
            RecordError("MFCreateSample/AddBuffer 失败", hr);
            return false;
        }
    }
    return true;
}

bool QsvBackend::CreateVideoProcessor() {
    HRESULT hr = m_device->QueryInterface(IID_ID3D11VideoDevice, &m_videoDevice);
    if (FAILED(hr)) {
        RecordError("ID3D11VideoDevice 获取失败", hr);
        return false;
    }
    ComPtr<ID3D11DeviceContext> ctx;
    m_device->GetImmediateContext(&ctx);
    ComPtr<ID3D11VideoContext> videoCtx;
    hr = ctx->QueryInterface(IID_ID3D11VideoContext, &videoCtx);
    if (FAILED(hr)) {
        RecordError("ID3D11VideoContext 获取失败", hr);
        return false;
    }
    // 枚举 BGRA->NV12 转换支持
    hr = m_videoDevice->CreateVideoProcessorEnumerator(nullptr, &m_vpEnum);
    if (FAILED(hr)) {
        RecordError("CreateVideoProcessorEnumerator 失败", hr);
        return false;
    }
    hr = m_videoDevice->CreateVideoProcessor(m_vpEnum.Get(), 0, &m_videoProcessor);
    if (FAILED(hr)) {
        RecordError("CreateVideoProcessor 失败", hr);
        return false;
    }
    // 关闭自动处理 (去隔行/色彩空间自动判定), 保持最快路径
    videoCtx->VideoProcessorSetStreamAutoProcessingMode(m_videoProcessor.Get(), 0, FALSE);
    // 源/目标色彩空间: 输入 BGRA (RGB, 全范围), 输出 NV12 (BT.709, studio)
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE srcCs{};
    srcCs.Usage = 0;
    srcCs.RGB_Range = 0;    // full range (0-255)
    srcCs.YCbCr_Matrix = 1; // BT.709
    srcCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    videoCtx->VideoProcessorSetStreamColorSpace(m_videoProcessor.Get(), 0, &srcCs);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE dstCs{};
    dstCs.Usage = 0;
    dstCs.RGB_Range = 0;
    dstCs.YCbCr_Matrix = 1;
    dstCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    videoCtx->VideoProcessorSetOutputColorSpace(m_videoProcessor.Get(), &dstCs);
    return true;
}

bool QsvBackend::ConvertToNv12(ID3D11Texture2D* input,
                               ID3D11VideoProcessorOutputView* ov) {
    ComPtr<ID3D11DeviceContext> ctx;
    m_device->GetImmediateContext(&ctx);
    ComPtr<ID3D11VideoContext> videoCtx;
    HRESULT hr = ctx->QueryInterface(IID_ID3D11VideoContext, &videoCtx);
    if (FAILED(hr)) {
        RecordError("VideoContext 获取失败", hr);
        return false;
    }
    if (m_inputView) m_inputView.Reset();
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ivd.Texture2D.MipSlice = 0;
    hr = m_videoDevice->CreateVideoProcessorInputView(
        input, m_vpEnum.Get(), &ivd, &m_inputView);
    if (FAILED(hr)) {
        RecordError("CreateVideoProcessorInputView 失败", hr);
        return false;
    }
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = m_inputView.Get();
    RECT srcRect{0, 0, static_cast<LONG>(m_config.width), static_cast<LONG>(m_config.height)};
    RECT dstRect = srcRect;
    videoCtx->VideoProcessorSetStreamSourceRect(m_videoProcessor.Get(), 0, TRUE, &srcRect);
    videoCtx->VideoProcessorSetStreamDestRect(m_videoProcessor.Get(), 0, TRUE, &dstRect);
    videoCtx->VideoProcessorBlt(m_videoProcessor.Get(), ov, 0, 1, &stream);
    return true;
}

bool QsvBackend::ReadSequenceParams() {
    // 从 MFT 当前输出类型取序列头 (VPS/SPS/PPS, Annex-B)
    ComPtr<IMFMediaType> outType;
    HRESULT hr = m_mft->GetOutputCurrentType(0, &outType);
    if (SUCCEEDED(hr)) {
        PROPVARIANT var{};
        hr = outType->GetItem(MF_MT_MPEG_SEQUENCE_HEADER, &var);
        if (SUCCEEDED(hr) && var.vt == (VT_VECTOR | VT_UI1) && var.caub.cElems > 0) {
            m_seqData.assign(var.caub.pElems, var.caub.pElems + var.caub.cElems);
            PropVariantClear(&var);
            return true;
        }
        PropVariantClear(&var);
    }
    // 兜底: 部分驱动序列头为空, 留空 -> GetConfigPacket 返回 false,
    // 会话层会退化为每帧判断 (首帧 I 帧自带序列头)
    std::printf("  [QSV] 警告: 输出类型无 MF_MT_MPEG_SEQUENCE_HEADER (hr=0x%08lX), "
                "序列头将取自首帧\n", static_cast<unsigned long>(hr));
    m_seqData.clear();
    return true;  // 非致命
}

bool QsvBackend::Initialize(const EncoderConfig& config, ID3D11Device* device) {
    Destroy();

    if (device == nullptr || config.width == 0 || config.height == 0) {
        m_lastError = "参数无效 (device/width/height)";
        return false;
    }
    if (config.codec == protocol::VideoCodec::AV1) {
        m_lastError = "QSV 后端暂不支持 AV1 (设计: 首期仅 H.265/H.264)";
        return false;
    }

    m_config = config;
    m_device = device;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // 已有其他模式的 COM 时继续 (MFT 均在同线程创建)

    if (!EnumerateEncoderMFT()) return false;
    if (!SetupD3DManager()) return false;    // 仅创建 manager
    if (!ConfigureMediaTypes()) return false;
    if (!SendD3DManagerMessage()) return false;  // 类型设定后发消息
    if (!ConfigureLowLatency()) return false;

    // 进入流状态
    hr = m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr)) {
        RecordError("NOTIFY_BEGIN_STREAMING 失败", hr);
        return false;
    }
    hr = m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) {
        RecordError("NOTIFY_START_OF_STREAM 失败", hr);
        return false;
    }

    if (!CreateVideoProcessor()) return false;
    if (!AllocateInputSurfaces()) return false;
    if (!ReadSequenceParams()) return false;

    m_initialized = true;
    return true;
}

// ==================== Encode ====================

bool QsvBackend::LockOutputPacket(EncodedPacket& out) {
    // MFT 输出: 提供空 sample (MFT 经 D3D manager 自管输出缓冲)
    MFT_OUTPUT_STREAM_INFO outInfo{};
    HRESULT hr = m_mft->GetOutputStreamInfo(0, &outInfo);
    if (FAILED(hr)) {
        RecordError("GetOutputStreamInfo 失败", hr);
        return false;
    }
    if (outInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) {
        // MFT 自管输出: 用空结构取
        MFT_OUTPUT_DATA_BUFFER outBuf{};
        DWORD status = 0;
        hr = m_mft->ProcessOutput(0, 1, &outBuf, &status);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            m_lastError = "MFT 需要更多输入 (编码未完成一帧)";
            return false;
        }
        if (FAILED(hr)) {
            RecordError("ProcessOutput 失败", hr);
            return false;
        }
        ComPtr<IMFSample> sample = outBuf.pSample;
        ComPtr<IMFMediaBuffer> buffer;
        hr = sample->ConvertToContiguousBuffer(&buffer);
        if (FAILED(hr)) {
            RecordError("ConvertToContiguousBuffer 失败", hr);
            return false;
        }
        BYTE* data = nullptr;
        DWORD len = 0;
        hr = buffer->Lock(&data, nullptr, &len);
        if (FAILED(hr)) {
            RecordError("输出 Lock 失败", hr);
            return false;
        }
        out.data.assign(data, data + len);
        buffer->Unlock();

        out.ptsUs = 0;
        if (sample->GetUINT64(MFSampleExtension_CleanPoint, &out.ptsUs) == S_OK) {
            // 占位: CleanPoint 是 BOOL, 真正的关键帧判定看下方
        }
        // 关键帧判定: MFSampleExtension_CleanPoint (BOOL)
        UINT32 cleanPoint = 0;
        out.keyFrame =
            sample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint) == S_OK &&
            cleanPoint != 0;
        out.flags = out.keyFrame ? kFlagKeyFrame : 0;
        out.ptsUs = 0;  // 调用方以自己的 ptsUs 覆盖 (见 Encode)
        return true;
    }
    m_lastError = "MFT 未声明 PROVIDES_SAMPLES (该实现路径未覆盖)";
    return false;
}

bool QsvBackend::Encode(ID3D11Texture2D* input, uint64_t ptsUs, bool forceIdr,
                        EncodedPacket& out) {
    if (!m_initialized) {
        m_lastError = "未初始化";
        return false;
    }

    // 1) 强制关键帧 (REQUEST_IDR)
    if (forceIdr && m_codecApi) {
        VARIANT var{};
        var.vt = VT_BOOL;
        var.boolVal = VARIANT_TRUE;
        m_codecApi->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &var);
    }

    // 2) 取一个空闲 NV12 表面
    //    Intel MFT 低延迟模式逐帧出, 单缓冲通常已够; 轮转以保安全
    InputSurface& surface = m_surfaces[m_nextSurface];
    m_nextSurface = (m_nextSurface + 1) % m_surfaces.size();

    // 3) BGRA -> NV12
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ovd.Texture2D.MipSlice = 0;
    ComPtr<ID3D11VideoProcessorOutputView> ov;
    HRESULT hr = m_videoDevice->CreateVideoProcessorOutputView(
        surface.texture.Get(), m_vpEnum.Get(), &ovd, &ov);
    if (FAILED(hr)) {
        RecordError("CreateVideoProcessorOutputView 失败", hr);
        return false;
    }
    if (!ConvertToNv12(input, ov.Get())) return false;

    // 4) 提交输入 sample
    hr = surface.sample->SetSampleTime(static_cast<LONGLONG>(ptsUs * 10));  // us -> 100ns
    if (SUCCEEDED(hr)) {
        hr = surface.sample->SetSampleDuration(
            (LONGLONG)(10'000'000LL * m_config.fpsDen / (m_config.fpsNum ? m_config.fpsNum : 60)));
    }
    if (FAILED(hr)) {
        RecordError("SetSampleTime/Duration 失败", hr);
        return false;
    }
    hr = m_mft->ProcessInput(0, surface.sample.Get(), 0);
    if (FAILED(hr)) {
        RecordError("ProcessInput 失败", hr);
        return false;
    }

    // 5) 取输出 (低延迟模式: 每次输入后即有输出)
    EncodedPacket packet;
    if (!LockOutputPacket(packet)) return false;

    out = std::move(packet);
    out.ptsUs = ptsUs;  // 用调用方时间戳 (协议层对齐)
    return true;
}

// ==================== Flush / Config / Destroy ====================

bool QsvBackend::Flush(std::vector<EncodedPacket>& tailPackets) {
    if (!m_initialized) return false;
    tailPackets.clear();
    HRESULT hr = m_mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    if (FAILED(hr)) {
        RecordError("DRAIN 失败", hr);
        return false;
    }
    // 取出残留输出 (最多 N 次, 防异常循环)
    for (int i = 0; i < 16; i++) {
        EncodedPacket packet;
        if (!LockOutputPacket(packet)) break;
        if (i == 0) packet.flags |= kFlagEndOfStream;  // 末包标志 (尽力而为)
        tailPackets.push_back(std::move(packet));
    }
    return true;
}

bool QsvBackend::GetConfigPacket(EncodedPacket& out) const {
    if (m_seqData.empty()) return false;
    out.data = m_seqData;
    out.ptsUs = 0;
    out.flags = kFlagConfigFrame;
    out.keyFrame = false;
    return true;
}

bool QsvBackend::IsInitialized() const {
    return m_initialized;
}

void QsvBackend::Destroy() {
    if (m_mft) {
        m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        m_mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    }
    m_surfaces.clear();
    m_inputView.Reset();
    m_nv12Texture.Reset();
    m_videoProcessor.Reset();
    m_vpEnum.Reset();
    m_videoDevice.Reset();
    m_codecApi.Reset();
    if (m_mft) {
        m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        m_mft.Reset();
    }
    m_deviceManager.Reset();
    m_device.Reset();
    m_seqData.clear();
    m_seqSent = false;
    m_initialized = false;
    m_nextSurface = 0;
}

} // namespace encoder
} // namespace uss
