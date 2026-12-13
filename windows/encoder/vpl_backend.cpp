/**
 * USB Second Screen - Intel 核显硬编码后端 (oneVPL / libvpl.dll) 实现
 *
 * 所有 API 用法均经探针最小验证 (dist/explore/vpl/, 2026-12-12), 关键结论:
 *   - libvpl.dll (Win11 自带) 过滤 MFX_IMPL_HARDWARE 选中 mfx-gen (API 2.15)
 *   - MFX_HANDLE_D3D11_DEVICE 绑采集设备; 设备上下文需 SetMultithreadProtected
 *   - 显存输入走内部分配: MFXMemory_GetSurfaceForEncode -> GetNativeHandle
 *     得 ID3D11Texture2D (MFX_RESOURCE_DX11_TEXTURE); 编码器不调用外部 allocator
 *   - VP 陷阱: enumerator 须带 content desc; BGRA 须 MipLevels=1 + RT bind;
 *     编码器表面无 RT bind, VP 输出到独立纹理后 CopyResource 进编码器表面
 *   - MFX_WRN_DEVICE_BUSY 需 Sleep 重试同一表面
 *   - 输出 Annex-B (gen runtime 自带 start-code 前缀)
 */

#include "vpl_backend.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace uss {
namespace encoder {

namespace {

constexpr uint8_t kFlagKeyFrame = protocol::FrameFlag::KEY_FRAME;
constexpr uint8_t kFlagConfigFrame = protocol::FrameFlag::CONFIG_FRAME;
constexpr uint8_t kFlagEndOfStream = protocol::FrameFlag::END_OF_STREAM;

// 需要的关键导出 (缺一不可)
struct ApiEntry { const char* name; void** slot; };

} // namespace

// ==================== VplApi ====================

bool VplApi::Load() {
    h = LoadLibraryW(L"libvpl.dll");
    if (!h) return false;

    const ApiEntry entries[] = {
        {"MFXLoad",                             (void**)&MFXLoad},
        {"MFXCreateConfig",                     (void**)&MFXCreateConfig},
        {"MFXSetConfigFilterProperty",          (void**)&MFXSetConfigFilterProperty},
        {"MFXCreateSession",                    (void**)&MFXCreateSession},
        {"MFXUnload",                           (void**)&MFXUnload},
        {"MFXQueryVersion",                     (void**)&MFXQueryVersion},
        {"MFXVideoCORE_SetHandle",              (void**)&MFXVideoCORE_SetHandle},
        {"MFXVideoENCODE_Query",                (void**)&MFXVideoENCODE_Query},
        {"MFXVideoENCODE_Init",                 (void**)&MFXVideoENCODE_Init},
        {"MFXVideoENCODE_Close",                (void**)&MFXVideoENCODE_Close},
        {"MFXVideoENCODE_EncodeFrameAsync",     (void**)&MFXVideoENCODE_EncodeFrameAsync},
        {"MFXVideoCORE_SyncOperation",          (void**)&MFXVideoCORE_SyncOperation},
        {"MFXClose",                            (void**)&MFXClose},
        {"MFXMemory_GetSurfaceForEncode",       (void**)&MFXMemory_GetSurfaceForEncode},
    };
    for (const auto& e : entries) {
        void* p = (void*)GetProcAddress(h, e.name);
        if (!p) {
            FreeLibrary(h);
            h = nullptr;
            return false;
        }
        *e.slot = p;
    }
    return true;
}

// ==================== 生命周期 ====================

VplBackend::VplBackend() = default;

VplBackend::~VplBackend() {
    Destroy();
}

void VplBackend::RecordError(const char* step, mfxStatus s) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s (mfxStatus=%d)", step, static_cast<int>(s));
    m_lastError = buf;
}

void VplBackend::RecordErrorText(const char* text) {
    m_lastError = text;
}

const char* VplBackend::GetLastErrorText() const {
    return m_lastError.c_str();
}

// 运行时探测: libvpl.dll 是否存在且导出齐全 (只加载不建会话)
bool VplBackend::IsRuntimeAvailable(std::string* probeError) {
    VplApi probe;
    if (!probe.Load()) {
        if (probeError) *probeError = "未找到 libvpl.dll (Win10 21H2+/Win11 系统组件) 或导出不完整";
        return false;
    }
    FreeLibrary(probe.h);
    return true;
}

bool VplBackend::CreateSession() {
    if (!m_api.Load()) {
        RecordErrorText("libvpl.dll 加载失败 (缺失导出)");
        return false;
    }

    m_loader = m_api.MFXLoad();
    if (!m_loader) {
        RecordErrorText("MFXLoad 失败");
        return false;
    }

    // 过滤 1: 只要硬件实现
    mfxConfig cfg = m_api.MFXCreateConfig(m_loader);
    mfxVariant v{};
    v.Version.Version = MFX_VARIANT_VERSION;
    v.Type = MFX_VARIANT_TYPE_U32;
    v.Data.U32 = MFX_IMPL_HARDWARE;
    mfxStatus s = m_api.MFXSetConfigFilterProperty(
        cfg, (const mfxU8*)"mfxImplDescription.Impl", v);
    if (s != MFX_ERR_NONE) {
        RecordError("SetConfigFilterProperty(Impl)", s);
        return false;
    }

    // 建会话 (Intel 适配器自动选择; 双卡机器上 HARDWARE 过滤保证非软件实现)
    s = m_api.MFXCreateSession(m_loader, 0, &m_session);
    if (s != MFX_ERR_NONE) {
        RecordError("MFXCreateSession", s);
        return false;
    }

    // 绑采集侧 D3D11 设备 (设备上下文已由采集端开多线程保护; 此处兜底再设一次)
    {
        ComPtr<ID3D11DeviceContext> ctx;
        m_device->GetImmediateContext(&ctx);
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D10Multithread),
                                          (void**)mt.ReleaseAndGetAddressOf()))) {
            mt->SetMultithreadProtected(TRUE);
        }
    }
    s = m_api.MFXVideoCORE_SetHandle(m_session, MFX_HANDLE_D3D11_DEVICE,
                                     (mfxHDL)m_device.Get());
    if (s != MFX_ERR_NONE) {
        // 双卡机器 (虚拟屏/采集在 N 卡) 会在此失败: 核显编码器不接受跨卡设备句柄。
        // 产品决策 (用户拍板): 双卡机器走 NVENC, 核显路线只服务纯核显笔记本,
        // 不实现跨卡拷贝。错误信息引导用户选对后端。
        RecordErrorText(
            "采集设备不是 Intel 核显适配器 (常见于双卡机器: 虚拟屏挂在 NVIDIA 卡上)。\n"
            "       核显编码不支持跨显卡拷贝。双卡机器请用 --encoder auto (自动选 NVIDIA) 或 --encoder nvenc;\n"
            "       纯核显笔记本正常走本后端。(mfxStatus=-6 MFX_ERR_INVALID_HANDLE)");
        return false;
    }

    mfxVersion ver{};
    if (SUCCEEDED(m_api.MFXQueryVersion(m_session, &ver))) {
        std::printf("  [VPL] 会话就绪: API %u.%u\n", ver.Major, ver.Minor);
    }
    return true;
}

bool VplBackend::ConfigureEncode() {
    mfxVideoParam vp{};
    vp.mfx.FrameInfo.FourCC = MFX_FOURCC_NV12;
    vp.mfx.FrameInfo.Width = m_config.width;
    vp.mfx.FrameInfo.Height = m_config.height;
    vp.mfx.FrameInfo.CropW = m_config.width;
    vp.mfx.FrameInfo.CropH = m_config.height;
    vp.mfx.FrameInfo.FrameRateExtN = m_config.fpsNum;
    vp.mfx.FrameInfo.FrameRateExtD = m_config.fpsDen;
    vp.mfx.FrameInfo.ChromaFormat = MFX_CHROMAFORMAT_YUV420;
    vp.mfx.FrameInfo.PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
    vp.mfx.CodecId = (m_config.codec == protocol::VideoCodec::H264)
                         ? MFX_CODEC_AVC : MFX_CODEC_HEVC;
    vp.mfx.TargetUsage = MFX_TARGETUSAGE_BEST_SPEED;  // P1 等价, 对齐 NVENC 低延迟
    vp.mfx.GopRefDist = 1;                            // 无 B 帧
    // gopLength == 0 表示"未显式指定, 用后端默认" (session 层约定):
    // 核显 IDR 成本显著更高 (GOP=30 时 PC 段比 NVENC 慢 ~11ms, IDR 密度是主因),
    // 故默认 120 (60fps 下 2s 一个 IDR); NVENC 后端默认仍是 30。
    // 回填解析后的实际值, 供会话层日志显示与 GUI 读取。
    m_config.gopLength =
        (m_config.gopLength != 0) ? m_config.gopLength : 120;
    vp.mfx.GopPicSize = m_config.gopLength;
    vp.mfx.RateControlMethod = MFX_RATECONTROL_CBR;
    vp.mfx.TargetKbps = static_cast<mfxU16>(m_config.bitrateBps / 1000);
    // VBV = vbvFrameCount 帧 (语义对齐 NVENC: initialDelay = target/帧数)
    const uint32_t fps = m_config.fpsNum ? m_config.fpsNum : 60;
    vp.mfx.InitialDelayInKB = static_cast<mfxU16>(
        static_cast<uint64_t>(vp.mfx.TargetKbps) * m_config.vbvFrameCount / fps);
    vp.mfx.BufferSizeInKB = static_cast<mfxU16>(
        static_cast<uint64_t>(vp.mfx.TargetKbps) * m_config.vbvFrameCount / fps);
    vp.IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY;
    vp.AsyncDepth = 1;  // 低延迟: 提交即同步

    // Query (容忍 warning; error 才致命)
    mfxVideoParam q = vp;
    mfxStatus s = m_api.MFXVideoENCODE_Query(m_session, &vp, &q);
    if (s < MFX_ERR_NONE) {
        RecordError("MFXVideoENCODE_Query", s);
        return false;
    }

    s = m_api.MFXVideoENCODE_Init(m_session, &q);
    if (s != MFX_ERR_NONE) {
        RecordError("MFXVideoENCODE_Init", s);
        return false;
    }
    return true;
}

bool VplBackend::CreateVideoProcessor() {
    HRESULT hr = m_device->QueryInterface(IID_ID3D11VideoDevice,
                                          (void**)m_videoDevice.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        RecordErrorText("ID3D11VideoDevice 获取失败");
        return false;
    }

    // 陷阱: content desc 必须给出 (NULL -> E_INVALIDARG)
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = m_config.width;
    cd.InputHeight = m_config.height;
    cd.OutputWidth = m_config.width;
    cd.OutputHeight = m_config.height;
    cd.InputFrameRate.Numerator = m_config.fpsNum;
    cd.InputFrameRate.Denominator = m_config.fpsDen;
    cd.OutputFrameRate.Numerator = m_config.fpsNum;
    cd.OutputFrameRate.Denominator = m_config.fpsDen;
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    hr = m_videoDevice->CreateVideoProcessorEnumerator(&cd, &m_vpEnum);
    if (FAILED(hr)) {
        RecordErrorText("CreateVideoProcessorEnumerator 失败");
        return false;
    }
    hr = m_videoDevice->CreateVideoProcessor(m_vpEnum.Get(), 0, &m_videoProcessor);
    if (FAILED(hr)) {
        RecordErrorText("CreateVideoProcessor 失败");
        return false;
    }
    ComPtr<ID3D11VideoContext> vctx;
    hr = m_context->QueryInterface(IID_ID3D11VideoContext,
                                   (void**)vctx.ReleaseAndGetAddressOf());
    if (SUCCEEDED(hr)) {
        vctx->VideoProcessorSetStreamAutoProcessingMode(m_videoProcessor.Get(), 0, FALSE);
        // BGRA full-range -> NV12 BT.709 limited (与 NVENC 路径色彩语义一致)
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE srcCs{};
        srcCs.Usage = 0;
        srcCs.RGB_Range = 0;    // full range
        srcCs.YCbCr_Matrix = 1; // BT.709
        srcCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        vctx->VideoProcessorSetStreamColorSpace(m_videoProcessor.Get(), 0, &srcCs);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE dstCs{};
        dstCs.Usage = 0;
        dstCs.RGB_Range = 0;
        dstCs.YCbCr_Matrix = 1;
        dstCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        vctx->VideoProcessorSetOutputColorSpace(m_videoProcessor.Get(), &dstCs);
    }

    // VP 中转输出纹理 (编码器内部表面无 RT bind, 输出视图建不上 -> 经此中转)
    D3D11_TEXTURE2D_DESC d{};
    d.Width = m_config.width;
    d.Height = m_config.height;
    d.MipLevels = 1;     // 陷阱: 0 (mip 链) 会让 VP view 返回 E_INVALIDARG
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_NV12;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    hr = m_device->CreateTexture2D(&d, nullptr, &m_vpOutTexture);
    if (FAILED(hr)) {
        RecordErrorText("创建 VP 中转 NV12 纹理失败");
        return false;
    }
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    hr = m_videoDevice->CreateVideoProcessorOutputView(
        m_vpOutTexture.Get(), m_vpEnum.Get(), &ovd, &m_outputView);
    if (FAILED(hr)) {
        RecordErrorText("CreateVideoProcessorOutputView 失败");
        return false;
    }
    return true;
}

bool VplBackend::ConvertToNv12(ID3D11Texture2D* input) {
    // 陷阱: 输入纹理须 MipLevels=1 且含 BIND_RENDER_TARGET (采集端满足)
    if (m_inputView) m_inputView.Reset();
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    HRESULT hr = m_videoDevice->CreateVideoProcessorInputView(
        input, m_vpEnum.Get(), &ivd, &m_inputView);
    if (FAILED(hr)) {
        RecordErrorText("CreateVideoProcessorInputView 失败 (检查纹理 MipLevels/bind flags)");
        return false;
    }
    ComPtr<ID3D11VideoContext> vctx;
    hr = m_context->QueryInterface(IID_ID3D11VideoContext,
                                   (void**)vctx.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        RecordErrorText("ID3D11VideoContext 获取失败");
        return false;
    }
    D3D11_VIDEO_PROCESSOR_STREAM st{};
    st.Enable = TRUE;
    st.pInputSurface = m_inputView.Get();
    RECT srcRect{0, 0, static_cast<LONG>(m_config.width), static_cast<LONG>(m_config.height)};
    vctx->VideoProcessorSetStreamSourceRect(m_videoProcessor.Get(), 0, TRUE, &srcRect);
    vctx->VideoProcessorSetStreamDestRect(m_videoProcessor.Get(), 0, TRUE, &srcRect);
    vctx->VideoProcessorBlt(m_videoProcessor.Get(), m_outputView.Get(), 0, 1, &st);
    return true;
}

bool VplBackend::ReadSequenceParams() {
    // oneVPL 无 MF_MT_MPEG_SEQUENCE_HEADER 等价的独立序列头查询接口。
    // NVENC 路径的 GetConfigPacket 返回 false 时会话层有兜底 (首帧 I 帧自带序列头),
    // 这里同样返回 false 走兜底, 不做额外处理。
    m_seqData.clear();
    return true;
}

bool VplBackend::Initialize(const EncoderConfig& config, ID3D11Device* device) {
    Destroy();

    if (device == nullptr || config.width == 0 || config.height == 0) {
        m_lastError = "参数无效 (device/width/height)";
        return false;
    }
    if (config.codec == protocol::VideoCodec::AV1) {
        m_lastError = "VPL 后端暂不支持 AV1 (设计: 首期仅 H.265/H.264)";
        return false;
    }

    m_config = config;
    m_device = device;
    m_device->GetImmediateContext(&m_context);

    if (!CreateSession()) { Destroy(); return false; }
    if (!ConfigureEncode()) { Destroy(); return false; }
    if (!CreateVideoProcessor()) { Destroy(); return false; }
    if (!ReadSequenceParams()) { Destroy(); return false; }

    // bitstream 缓冲: 目标码率下的最坏单帧 (IDR) + 余量。
    // 注意勿用整数除法压缩 (曾因 40*2/60 整除=1 导致 1MB 缓冲, IDR 帧超限报 -5)。
    const uint32_t fpsSafe = m_config.fpsNum ? m_config.fpsNum : 60;
    const size_t perFrameMax =
        static_cast<size_t>(m_config.bitrateBps / 8 / fpsSafe) * 4 + 256 * 1024;  // 单帧均码率 x4 + 余量
    m_bitstreamBuf.resize(std::max<size_t>(perFrameMax, 4 * 1024 * 1024));
    m_bitstream.Data = m_bitstreamBuf.data();
    m_bitstream.MaxLength = static_cast<mfxU32>(m_bitstreamBuf.size());

    m_initialized = true;
    std::printf("  [VPL] 初始化完成: %s %ux%u @%ufps %ukbps CBR 无B帧\n",
                config.codec == protocol::VideoCodec::H264 ? "H.264" : "H.265",
                config.width, config.height, config.fpsNum, config.bitrateBps / 1000);
    return true;
}

// ==================== Encode ====================

bool VplBackend::Encode(ID3D11Texture2D* input, uint64_t ptsUs, bool forceIdr,
                        EncodedPacket& out) {
    if (!m_initialized) {
        m_lastError = "未初始化";
        return false;
    }

    // 1) 上一帧若已提交则等待完成 (AsyncDepth=1: 提交即同步)
    if (m_pendingSurface) {
        m_pendingSurface->FrameInterface->Release(m_pendingSurface);
        m_pendingSurface = nullptr;
    }

    // 2) 强制关键帧 (REQUEST_IDR): mfxEncodeCtrl.FrameType = I|IDR|REF
    mfxEncodeCtrl ctrl{};
    mfxEncodeCtrl* ctrlPtr = nullptr;
    if (forceIdr || m_forceIdr) {
        ctrl.FrameType = MFX_FRAMETYPE_I | MFX_FRAMETYPE_IDR | MFX_FRAMETYPE_REF;
        ctrlPtr = &ctrl;
        m_forceIdr = false;
    }

    // 3) BGRA -> 中转 NV12 (GPU 内)
    if (!ConvertToNv12(input)) return false;

    // 4) 从内部分配池取编码器输入表面 (显存 NV12)
    mfxFrameSurface1* fsRaw = nullptr;
    for (;;) {
        mfxStatus s = m_api.MFXMemory_GetSurfaceForEncode(m_session, &fsRaw);
        if (s == MFX_ERR_NONE) break;
        if (s == MFX_WRN_DEVICE_BUSY) { ::Sleep(1); continue; }
        RecordError("MFXMemory_GetSurfaceForEncode", s);
        return false;
    }

    // 5) 把中转纹理内容拷进编码器表面 (GPU CopyResource, 零 CPU 参与)
    mfxHDL resource = nullptr;
    mfxResourceType rtype = (mfxResourceType)0;
    mfxStatus s = fsRaw->FrameInterface->GetNativeHandle(fsRaw, &resource, &rtype);
    if (s != MFX_ERR_NONE || rtype != MFX_RESOURCE_DX11_TEXTURE) {
        RecordError("GetNativeHandle (期望 DX11_TEXTURE)", s);
        fsRaw->FrameInterface->Release(fsRaw);
        return false;
    }
    ID3D11Texture2D* encTex = static_cast<ID3D11Texture2D*>(resource);
    m_context->CopyResource(encTex, m_vpOutTexture.Get());

    // 6) 提交编码 (busy 时重试; 同一表面提交成功前不得释放)
    mfxBitstream& bs = m_bitstream;
    bs.DataLength = 0;
    // 注意: fsRaw->Info 由 GetSurfaceForEncode 预填 (尺寸/格式/帧率), **不可清零**,
    // 覆盖为空结构会得到 MFX_ERR_INVALID_VIDEO_PARAM(-15)。这里只补时间戳。
    fsRaw->Data.FrameOrder = static_cast<mfxU32>(ptsUs * m_config.fpsNum /
                                                (1000000ULL * (m_config.fpsDen ? m_config.fpsDen : 1)));
    mfxSyncPoint syncp = nullptr;
    for (;;) {
        s = m_api.MFXVideoENCODE_EncodeFrameAsync(m_session, ctrlPtr, fsRaw, &bs, &syncp);
        if (s == MFX_ERR_NONE) break;
        if (s == MFX_WRN_DEVICE_BUSY) { ::Sleep(1); continue; }
        RecordError("MFXVideoENCODE_EncodeFrameAsync", s);
        fsRaw->FrameInterface->Release(fsRaw);
        return false;
    }
    m_pendingSurface = fsRaw;  // Sync 成功后于下次 Encode 或 Destroy 时释放

    s = m_api.MFXVideoCORE_SyncOperation(m_session, syncp, 20000);
    if (s != MFX_ERR_NONE) {
        RecordError("MFXVideoCORE_SyncOperation", s);
        return false;  // 会话状态不可靠
    }

    // 7) 取码流 (Annex-B)
    out.data.assign(bs.Data, bs.Data + bs.DataLength);
    out.ptsUs = ptsUs;
    out.keyFrame = (bs.FrameType & (MFX_FRAMETYPE_I | MFX_FRAMETYPE_IDR)) != 0;
    out.flags = out.keyFrame ? kFlagKeyFrame : 0;
    return true;
}

// ==================== Flush / Config / Destroy ====================

bool VplBackend::Flush(std::vector<EncodedPacket>& tailPackets) {
    if (!m_initialized) return false;
    tailPackets.clear();

    if (m_pendingSurface) {
        m_pendingSurface->FrameInterface->Release(m_pendingSurface);
        m_pendingSurface = nullptr;
    }

    // Drain: 输入 NULL 表面直至 MORE_DATA, 期间取输出
    for (;;) {
        mfxBitstream bs{};
        static thread_local std::vector<mfxU8> drainBuf(4 * 1024 * 1024);
        bs.Data = drainBuf.data();
        bs.MaxLength = static_cast<mfxU32>(drainBuf.size());

        mfxSyncPoint syncp = nullptr;
        mfxStatus s = m_api.MFXVideoENCODE_EncodeFrameAsync(
            m_session, nullptr, nullptr, &bs, &syncp);
        if (s == MFX_ERR_MORE_DATA) break;           // 排空完成
        if (s != MFX_ERR_NONE) break;                // 异常: 尽力为止

        s = m_api.MFXVideoCORE_SyncOperation(m_session, syncp, 20000);
        if (s != MFX_ERR_NONE) break;

        EncodedPacket p;
        p.data.assign(bs.Data, bs.Data + bs.DataLength);
        p.keyFrame = (bs.FrameType & (MFX_FRAMETYPE_I | MFX_FRAMETYPE_IDR)) != 0;
        p.flags = p.keyFrame ? kFlagKeyFrame : kFlagEndOfStream;
        tailPackets.push_back(std::move(p));
    }
    if (!tailPackets.empty()) tailPackets.front().flags |= kFlagEndOfStream;
    return true;
}

bool VplBackend::GetConfigPacket(EncodedPacket& out) const {
    if (m_seqData.empty()) return false;
    out.data = m_seqData;
    out.ptsUs = 0;
    out.flags = kFlagConfigFrame;
    out.keyFrame = false;
    return true;
}

bool VplBackend::IsInitialized() const {
    return m_initialized;
}

void VplBackend::Destroy() {
    if (m_pendingSurface) {
        m_pendingSurface->FrameInterface->Release(m_pendingSurface);
        m_pendingSurface = nullptr;
    }
    if (m_session && m_api.MFXVideoENCODE_Close) {
        m_api.MFXVideoENCODE_Close(m_session);
    }
    if (m_session && m_api.MFXClose) {
        m_api.MFXClose(m_session);
    }
    m_session = nullptr;
    if (m_loader && m_api.MFXUnload) {
        m_api.MFXUnload(m_loader);
    }
    m_loader = nullptr;
    if (m_api.h) {
        FreeLibrary(m_api.h);
        m_api.h = nullptr;
    }
    m_outputView.Reset();
    m_inputView.Reset();
    m_vpOutTexture.Reset();
    m_videoProcessor.Reset();
    m_vpEnum.Reset();
    m_videoDevice.Reset();
    m_context.Reset();
    m_device.Reset();
    m_seqData.clear();
    m_bitstreamBuf.clear();
    m_bitstream = mfxBitstream{};
    m_forceIdr = false;
    m_initialized = false;
}

} // namespace encoder
} // namespace uss
