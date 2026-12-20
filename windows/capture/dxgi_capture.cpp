/**
 * USB Second Screen - DXGI Desktop Duplication 屏幕采集实现
 *
 * 关键 API 调用链:
 *   CreateDXGIFactory1 -> IDXGIFactory1::EnumAdapters1
 *     -> IDXGIAdapter1::EnumOutputs (继承自 IDXGIAdapter, 返回 IDXGIOutput)
 *     -> IDXGIOutput::QueryInterface(IDXGIOutput1) / GetDesc (选显示器)
 *     -> D3D11CreateDevice (与输出同适配器)
 *     -> IDXGIOutput1::DuplicateOutput
 *   每帧: IDXGIOutputDuplication::AcquireNextFrame
 *          -> IDXGIResource -> ID3D11Texture2D (QueryInterface)
 *          -> ReleaseFrame
 */

#include "dxgi_capture.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <utility>

#include <d3dcompiler.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace uss {
namespace capture {
namespace {

// DXGI 呈现时间戳为 100ns 单位, 协议 VideoFrameHeader.pts 为微秒
inline int64_t HundredNsToUs(LONGLONG hundredNs)
{
    return static_cast<int64_t>(hundredNs / 10);
}

// 显示器设备名比较 (忽略大小写)
inline bool SameDeviceName(const WCHAR* lhs, const std::wstring& rhs)
{
    return ::lstrcmpiW(lhs, rhs.c_str()) == 0;
}

// D3D11 特性级别: 从 11.1 逐级回退
const D3D_FEATURE_LEVEL kFeatureLevels[] = {
    D3D_FEATURE_LEVEL_11_1,
    D3D_FEATURE_LEVEL_11_0,
    D3D_FEATURE_LEVEL_10_1,
    D3D_FEATURE_LEVEL_10_0,
};

} // namespace

// ==================== 光标合成 ====================
//
// 把鼠标指针画进采集纹理, 让它与画面严格同帧。
// 为什么不用 Android overlay: overlay 是独立 View, 与 SurfaceView 刷新时机
// 不同 -> 错位、滞后、闪烁, 长按时还会出现"两个不同大小的光标"。
namespace {

const char kCursorShaderSrc[] = R"(
cbuffer Xform : register(b0)
{
    float4 xform;   // xy = 缩放, zw = 偏移 (单位矩形 -> 裁剪空间)
};

struct VSOut
{
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(float4 pos : POSITION, float2 uv : TEXCOORD0)
{
    VSOut o;
    o.pos = float4(pos.x * xform.x + xform.z,
                   pos.y * xform.y + xform.w,
                   0.0f, 1.0f);
    o.uv = uv;
    return o;
}

Texture2D    cursorTex : register(t0);
SamplerState cursorSmp : register(s0);

float4 PSMain(VSOut i) : SV_TARGET
{
    // GetFramePointerShape 返回的 BGRA 是非预乘 alpha,
    // 这里转成预乘, 配合 (ONE, INV_SRC_ALPHA) 混合避免黑边
    float4 c = cursorTex.Sample(cursorSmp, i.uv);
    return float4(c.rgb * c.a, c.a);
}
)";

struct CursorVert {
    float x, y;
    float u, v;
};

// 单位矩形的两个三角形
const CursorVert kCursorQuad[6] = {
    {0.0f, 0.0f, 0.0f, 0.0f},
    {1.0f, 0.0f, 1.0f, 0.0f},
    {0.0f, 1.0f, 0.0f, 1.0f},
    {1.0f, 0.0f, 1.0f, 0.0f},
    {1.0f, 1.0f, 1.0f, 1.0f},
    {0.0f, 1.0f, 0.0f, 1.0f},
};

} // namespace

HRESULT DxgiCapture::EnsureCursorPipeline(uint32_t width, uint32_t height)
{
    if (m_cursorPipelineReady && m_copyRTV) {
        return S_OK;
    }
    if (!m_copyTexture || width == 0 || height == 0) {
        return E_FAIL;
    }

    ReleaseCursorPipeline();

    // m_copyTexture 的渲染目标 (复用同一张纹理, 无额外全屏拷贝)
    if (FAILED(m_device->CreateRenderTargetView(
            m_copyTexture.Get(), nullptr, m_copyRTV.ReleaseAndGetAddressOf()))) {
        return E_FAIL;
    }

    ComPtr<ID3DBlob> vsBlob;
    ComPtr<ID3DBlob> psBlob;
    if (FAILED(::D3DCompile(kCursorShaderSrc, sizeof(kCursorShaderSrc) - 1,
                            "cursor", nullptr, nullptr, "VSMain", "vs_4_0",
                            0, 0, vsBlob.GetAddressOf(), nullptr))) {
        return E_FAIL;
    }
    if (FAILED(::D3DCompile(kCursorShaderSrc, sizeof(kCursorShaderSrc) - 1,
                            "cursor", nullptr, nullptr, "PSMain", "ps_4_0",
                            0, 0, psBlob.GetAddressOf(), nullptr))) {
        return E_FAIL;
    }

    if (FAILED(m_device->CreateVertexShader(vsBlob->GetBufferPointer(),
                                            vsBlob->GetBufferSize(), nullptr,
                                            m_cursorVS.ReleaseAndGetAddressOf()))) {
        return E_FAIL;
    }
    if (FAILED(m_device->CreatePixelShader(psBlob->GetBufferPointer(),
                                           psBlob->GetBufferSize(), nullptr,
                                           m_cursorPS.ReleaseAndGetAddressOf()))) {
        return E_FAIL;
    }

    const D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(m_device->CreateInputLayout(layout, 2, vsBlob->GetBufferPointer(),
                                           vsBlob->GetBufferSize(),
                                           m_cursorLayout.ReleaseAndGetAddressOf()))) {
        return E_FAIL;
    }

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(kCursorQuad);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = kCursorQuad;
    if (FAILED(m_device->CreateBuffer(&bd, &init, m_cursorVB.ReleaseAndGetAddressOf()))) {
        return E_FAIL;
    }

    bd = {};
    bd.ByteWidth = sizeof(float) * 4;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_device->CreateBuffer(&bd, nullptr, m_cursorCB.ReleaseAndGetAddressOf()))) {
        return E_FAIL;
    }

    // 预乘 alpha 混合
    D3D11_BLEND_DESC blendDesc{};
    blendDesc.RenderTarget[0].BlendEnable = TRUE;
    blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(m_device->CreateBlendState(&blendDesc, m_cursorBlend.ReleaseAndGetAddressOf()))) {
        return E_FAIL;
    }

    D3D11_SAMPLER_DESC smpDesc{};
    smpDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    smpDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    smpDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    smpDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smpDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    smpDesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(m_device->CreateSamplerState(&smpDesc, m_cursorSampler.ReleaseAndGetAddressOf()))) {
        return E_FAIL;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.ScissorEnable = FALSE;
    rd.DepthClipEnable = FALSE;   // 光标可部分移出屏幕边缘
    if (FAILED(m_device->CreateRasterizerState(&rd, m_cursorRaster.ReleaseAndGetAddressOf()))) {
        return E_FAIL;
    }

    m_cursorPipelineReady = true;
    return S_OK;
}

void DxgiCapture::UploadCursorBGRA(const std::vector<uint8_t>& bgra,
                                   uint32_t outW, uint32_t outH)
{
    if (bgra.empty() || outW == 0 || outH == 0) {
        return;
    }
    if (!m_cursorTex || m_cursorTexW != outW || m_cursorTexH != outH) {
        m_cursorTex.Reset();
        m_cursorSRV.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = outW;
        td.Height = outH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(m_device->CreateTexture2D(&td, nullptr,
                                             m_cursorTex.ReleaseAndGetAddressOf()))) {
            return;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        if (FAILED(m_device->CreateShaderResourceView(
                m_cursorTex.Get(), &sv, m_cursorSRV.ReleaseAndGetAddressOf()))) {
            return;
        }
        m_cursorTexW = outW;
        m_cursorTexH = outH;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(m_context->Map(m_cursorTex.Get(), 0, D3D11_MAP_WRITE_DISCARD,
                                 0, &mapped))) {
        for (uint32_t y = 0; y < outH; ++y) {
            std::memcpy(static_cast<uint8_t*>(mapped.pData) +
                            static_cast<size_t>(y) * mapped.RowPitch,
                        bgra.data() + static_cast<size_t>(y) * outW * 4,
                        static_cast<size_t>(outW) * 4);
        }
        m_context->Unmap(m_cursorTex.Get(), 0);
    }
}

void DxgiCapture::UpdateCursorTexture(const DXGI_OUTDUPL_FRAME_INFO& info)
{
    (void)info;

    // 用 GDI 的"两遍绘制法"获取光标位图, 不再解析 DXGI 的 AND/XOR 掩码。
    //
    // 为什么: 箭头光标是 COLOR 类型(可用), 但 I-beam(文本输入竖条) 是
    // MONOCHROME 类型。手写掩码解析在透明区域会误判为黑色 ->
    // 光标周围出现一个黑框 (实测)。而 VDD 等驱动的掩码布局未必完全遵循
    // MSDN 约定(Height 是否双倍等), 硬解析风险高。
    //
    // 两遍法原理: 把同一光标分别画到"全白背景"和"全黑背景"上, 逐像素比较:
    //   两次结果相同 -> 该像素不透明, 取其颜色
    //   两次结果不同 -> 该像素透明 (背景色透出)
    // 对单色/彩色/掩码光标都成立, 且完全不需要理解掩码字节布局。
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!::GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) ||
        ci.hCursor == nullptr) {
        m_sysCursorValid = false;
        return;
    }
    m_sysCursorValid = true;

    // 形状未变 (同一光标句柄) 则复用已有纹理, 避免每帧重建导致闪烁
    if (ci.hCursor == m_lastHCursor && m_cursorSRV) {
        return;
    }
    m_lastHCursor = ci.hCursor;

    // 取光标的**真实尺寸与热点**。
    // SM_CXCURSOR 只是系统建议尺寸, 用户设置大光标/自定义光标时与实际位图
    // 不一致; 热点 (hotspot) 决定"指针定位点相对左上车偏移", 不处理会让
    // 光标整体偏移 (实测偏差 3~8px)。
    int cx = 0;
    int cy = 0;
    int hotX = 0;
    int hotY = 0;
    ICONINFO ii{};
    if (::GetIconInfo(ci.hCursor, &ii)) {
        BITMAP bm{};
        if (ii.hbmMask != nullptr &&
            ::GetObject(ii.hbmMask, sizeof(bm), &bm) == sizeof(bm)) {
            cx = bm.bmWidth;
            cy = bm.bmHeight;
            if (ii.hbmColor == nullptr) {
                cy /= 2;   // 单色光标: 掩码高度是实际高度的 2 倍
            }
        }
        hotX = static_cast<int>(ii.xHotspot);
        hotY = static_cast<int>(ii.yHotspot);
    }
    if (cx <= 0 || cy <= 0) {
        cx = ::GetSystemMetrics(SM_CXCURSOR);
        cy = ::GetSystemMetrics(SM_CYCURSOR);
        hotX = 0;
        hotY = 0;
    }
    if (cx <= 0 || cy <= 0 || cx > 256 || cy > 256) {
        if (ii.hbmMask != nullptr) {
            ::DeleteObject(ii.hbmMask);
        }
        if (ii.hbmColor != nullptr) {
            ::DeleteObject(ii.hbmColor);
        }
        return;
    }
    m_cursorHotX = hotX;
    m_cursorHotY = hotY;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = cx;
    bmi.bmiHeader.biHeight = -cy;   // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    const size_t pixCount = static_cast<size_t>(cx) * cy;
    std::vector<uint8_t> bgra(pixCount * 4, 0);   // 默认全透明
    std::vector<uint8_t> isXor(pixCount, 0);      // 标记反色像素 (用于补 1px 对比描边)

    HDC hdc = ::CreateCompatibleDC(nullptr);
    size_t opaqueCount = 0;
    if (hdc != nullptr) {
        // 1) 彩色位图: 提供 RGB 与"可能有效"的 alpha
        bool hasColorBits = false;
        if (ii.hbmColor != nullptr) {
            if (::GetDIBits(hdc, ii.hbmColor, 0, static_cast<UINT>(cy),
                            bgra.data(), &bmi, DIB_RGB_COLORS) != 0) {
                hasColorBits = true;
            }
        }

        // 判断彩色位图的 alpha 是否可信。
        // 实测: 箭头/I-beam 等系统光标的 hbmColor alpha 全为 0,
        // 此时它的 RGB 也不可靠 (I-beam 的 RGB 是白色, 而屏幕上应为黑色)。
        bool colorAlphaUsable = false;
        if (hasColorBits) {
            size_t withAlpha = 0;
            for (size_t i = 0; i < pixCount; ++i) {
                if (bgra[i * 4 + 3] > 8) {
                    ++withAlpha;
                }
            }
            colorAlphaUsable = withAlpha > pixCount / 100;   // 至少 1%
        }

        // 2) 掩码: 提供透明度 (AND) 与单色光标的黑白 (XOR)
        if (ii.hbmMask != nullptr) {
            BITMAPINFO maskBmi = bmi;
            maskBmi.bmiHeader.biHeight = -cy * 2;
            std::vector<uint8_t> maskBits(pixCount * 2 * 4, 0);
            if (::GetDIBits(hdc, ii.hbmMask, 0, static_cast<UINT>(cy) * 2,
                            maskBits.data(), &maskBmi, DIB_RGB_COLORS) != 0) {
                for (int y = 0; y < cy; ++y) {
                    for (int x = 0; x < cx; ++x) {
                        const size_t ai = (static_cast<size_t>(y) * cx + x) * 4;
                        const size_t xi = (static_cast<size_t>(cy + y) * cx + x) * 4;
                        const bool andBit = maskBits[ai] > 128;
                        const bool xorBit = maskBits[xi] > 128;
                        const size_t o = (static_cast<size_t>(y) * cx + x) * 4;

                        if (colorAlphaUsable) {
                            // alpha 可信: 直接用彩色位图, 只补一次掩码透明度
                            if (bgra[o + 3] < 8) {
                                bgra[o + 3] = andBit ? 0 : 255;
                            }
                        } else {
                            // alpha 不可信: 完全按 AND/XOR 语义重建
                            //   AND=1 XOR=0 -> 透明 (保留屏幕)
                            //   AND=0 XOR=0 -> 黑
                            //   AND=0 XOR=1 -> 白
                            //   AND=1 XOR=1 -> 反色 (近似黑)
                            uint8_t v = 0;
                            uint8_t al = 0;
                            if (!andBit && !xorBit) {
                                v = 0;
                                al = 255;
                            } else if (!andBit && xorBit) {
                                v = 255;
                                al = 255;
                            } else if (andBit && !xorBit) {
                                al = 0;
                            } else {
                                // AND=1 XOR=1 (反色像素, 如 I-beam): 绘为白色, 稍后补 1px 黑边以兼顾黑/白底
                                v = 255;
                                al = 255;
                                isXor[static_cast<size_t>(y) * cx + x] = 1;
                            }
                            bgra[o + 0] = v;
                            bgra[o + 1] = v;
                            bgra[o + 2] = v;
                            bgra[o + 3] = al;
                        }

                        if (bgra[o + 3] > 8) {
                            ++opaqueCount;
                        }
                    }
                }
            }
        }
        ::DeleteDC(hdc);
    }

    // 【保底回退】若上面两种来源都拿不到任何不透明像素, 用 DrawIconEx 画到
    // 白底, 把"非白"像素认定为光标内容。
    //
    // 实测: I-beam(文本输入竖条) 的 hbmColor alpha 全 0, 且掩码无法给出有效
    // 透明度 -> 前两步得到 0 个不透明像素, 光标完全不可见。
    // 画在白底上时 I-beam 显示为黑线, 与白色背景有明显差异, 可稳定识别。
    if (opaqueCount == 0) {
        void* bits = nullptr;
        HDC fbDc = ::CreateCompatibleDC(nullptr);
        if (fbDc != nullptr) {
            HBITMAP fbBm = ::CreateDIBSection(fbDc, &bmi, DIB_RGB_COLORS, &bits,
                                              nullptr, 0);
            if (fbBm != nullptr && bits != nullptr) {
                HGDIOBJ oldObj = ::SelectObject(fbDc, fbBm);
                std::memset(bits, 0xFF, pixCount * 4);   // 全白底
                ::DrawIconEx(fbDc, 0, 0, ci.hCursor, cx, cy, 0, nullptr, DI_NORMAL);
                ::SelectObject(fbDc, oldObj);

                const uint8_t* src = static_cast<const uint8_t*>(bits);
                for (size_t i = 0; i < pixCount; ++i) {
                    const uint8_t bb = src[i * 4 + 0];
                    const uint8_t gg = src[i * 4 + 1];
                    const uint8_t rr = src[i * 4 + 2];
                    // 与纯白差异明显 -> 光标像素
                    if (rr < 245 || gg < 245 || bb < 245) {
                        // 纯黑回退像素 (常见于反色 I-beam 在白底绘制结果): 改为白色并标记描边
                        if (rr < 16 && gg < 16 && bb < 16) {
                            bgra[i * 4 + 0] = 255;
                            bgra[i * 4 + 1] = 255;
                            bgra[i * 4 + 2] = 255;
                            isXor[i] = 1;
                        } else {
                            bgra[i * 4 + 0] = bb;
                            bgra[i * 4 + 1] = gg;
                            bgra[i * 4 + 2] = rr;
                        }
                        bgra[i * 4 + 3] = 255;
                        ++opaqueCount;
                    } else {
                        bgra[i * 4 + 0] = 0;
                        bgra[i * 4 + 1] = 0;
                        bgra[i * 4 + 2] = 0;
                        bgra[i * 4 + 3] = 0;
                    }
                }
                ::DeleteObject(fbBm);
            }
            ::DeleteDC(fbDc);
        }
    }

    if (ii.hbmMask != nullptr) {
        ::DeleteObject(ii.hbmMask);
    }
    if (ii.hbmColor != nullptr) {
        ::DeleteObject(ii.hbmColor);
    }

    // 为反色像素的 4-邻域透明像素补 1px 黑色描边, 保证黑底/白底/灰底均清晰可见
    for (int y = 0; y < cy; ++y) {
        for (int x = 0; x < cx; ++x) {
            const size_t idx = static_cast<size_t>(y) * cx + x;
            if (bgra[idx * 4 + 3] != 0) {
                continue;
            }
            const bool adjXor =
                (x > 0 && isXor[idx - 1]) ||
                (x + 1 < cx && isXor[idx + 1]) ||
                (y > 0 && isXor[idx - cx]) ||
                (y + 1 < cy && isXor[idx + cx]);
            if (adjXor) {
                bgra[idx * 4 + 0] = 0;
                bgra[idx * 4 + 1] = 0;
                bgra[idx * 4 + 2] = 0;
                bgra[idx * 4 + 3] = 255;
            }
        }
    }

    UploadCursorBGRA(bgra, static_cast<uint32_t>(cx), static_cast<uint32_t>(cy));
}

void DxgiCapture::RenderCursorOnCopy(uint32_t width, uint32_t height,
                                     int32_t x, int32_t y)
{
    if (!m_cursorPipelineReady || !m_copyRTV || !m_cursorSRV ||
        m_cursorTexW == 0 || m_cursorTexH == 0) {
        return;
    }

    // 单位矩形 -> 光标像素矩形 -> 裁剪空间
    const float sx = (static_cast<float>(m_cursorTexW) / static_cast<float>(width)) * 2.0f;
    const float sy = -(static_cast<float>(m_cursorTexH) / static_cast<float>(height)) * 2.0f;
    const float ox = (static_cast<float>(x) / static_cast<float>(width)) * 2.0f - 1.0f;
    const float oy = 1.0f - (static_cast<float>(y) / static_cast<float>(height)) * 2.0f;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(m_context->Map(m_cursorCB.Get(), 0, D3D11_MAP_WRITE_DISCARD,
                              0, &mapped))) {
        return;
    }
    float* cb = static_cast<float*>(mapped.pData);
    cb[0] = sx;
    cb[1] = sy;
    cb[2] = ox;
    cb[3] = oy;
    m_context->Unmap(m_cursorCB.Get(), 0);

    ID3D11RenderTargetView* rtv = m_copyRTV.Get();
    m_context->OMSetRenderTargets(1, &rtv, nullptr);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    m_context->RSSetViewports(1, &vp);
    m_context->RSSetState(m_cursorRaster.Get());

    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    m_context->OMSetBlendState(m_cursorBlend.Get(), blendFactor, 0xFFFFFFFF);

    m_context->IASetInputLayout(m_cursorLayout.Get());
    UINT stride = sizeof(CursorVert);
    UINT offset = 0;
    ID3D11Buffer* vb = m_cursorVB.Get();
    m_context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    m_context->VSSetShader(m_cursorVS.Get(), nullptr, 0);
    ID3D11Buffer* cbBuf = m_cursorCB.Get();
    m_context->VSSetConstantBuffers(0, 1, &cbBuf);
    m_context->PSSetShader(m_cursorPS.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srv = m_cursorSRV.Get();
    m_context->PSSetShaderResources(0, 1, &srv);
    ID3D11SamplerState* smp = m_cursorSampler.Get();
    m_context->PSSetSamplers(0, 1, &smp);

    m_context->Draw(6, 0);

    // 解绑, 避免与后续 CopyResource / NVENC 冲突
    ID3D11RenderTargetView* nullRTV = nullptr;
    m_context->OMSetRenderTargets(1, &nullRTV, nullptr);
    ID3D11ShaderResourceView* nullSRV = nullptr;
    m_context->PSSetShaderResources(0, 1, &nullSRV);
    m_context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
}

void DxgiCapture::ReleaseCursorPipeline()
{
    m_cursorPipelineReady = false;
    m_copyRTV.Reset();
    m_cursorVS.Reset();
    m_cursorPS.Reset();
    m_cursorVB.Reset();
    m_cursorCB.Reset();
    m_cursorLayout.Reset();
    m_cursorBlend.Reset();
    m_cursorSampler.Reset();
    m_cursorRaster.Reset();
    m_cursorTex.Reset();
    m_cursorSRV.Reset();
    m_cursorTexW = 0;
    m_cursorTexH = 0;
    m_lastHCursor = nullptr;   // 强制下次重新渲染光标位图
    m_sysCursorValid = false;
    m_cursorHotX = 0;
    m_cursorHotY = 0;
}

// 内容签名: 把 texture 复制到 CPU 可读的 staging 纹理, 按 8x8 网格采样后哈希。
// 开销: 全屏 CopyResource 到 staging (2560x1440 约 15MB, ~1-2ms) + 64 次读,
// 且只在 "LastPresentTime 未变" 的候选静态帧上才调用 (运动帧完全不走这里)。
// 这正是修复 MPO/overlay 视频被误判静态的关键: LastPresentTime 冻结但画面在动。
bool DxgiCapture::ComputeContentSignature(ID3D11Texture2D* texture, uint64_t& outSig)
{
    outSig = 0;
    if (texture == nullptr || m_context == nullptr) {
        return false;
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    texture->GetDesc(&srcDesc);

    // 惰性创建/重建 staging 纹理 (只读, 尺寸变化时重建)
    if (m_stagingTex == nullptr) {
        D3D11_TEXTURE2D_DESC td = srcDesc;
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.MiscFlags = 0;
        if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_stagingTex))) {
            m_stagingTex = nullptr;
            return false;
        }
    } else {
        D3D11_TEXTURE2D_DESC curDesc{};
        m_stagingTex->GetDesc(&curDesc);
        if (curDesc.Width != srcDesc.Width || curDesc.Height != srcDesc.Height ||
            curDesc.Format != srcDesc.Format) {
            m_stagingTex->Release();
            m_stagingTex = nullptr;
            D3D11_TEXTURE2D_DESC td = srcDesc;
            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            td.MiscFlags = 0;
            if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_stagingTex))) {
                m_stagingTex = nullptr;
                return false;
            }
        }
    }

    m_context->CopyResource(m_stagingTex, texture);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(m_context->Map(m_stagingTex, 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }

    // 8x8 网格采样: 避开边缘 (避免窗口边框/滚动条噪声), 每个采样点取 BGRA 的低位混合
    uint64_t hash = 1469598103934665603ULL;  // FNV offset basis
    const uint32_t gw = 8;
    const uint32_t gh = 8;
    for (uint32_t gy = 0; gy < gh; ++gy) {
        const uint32_t y = srcDesc.Height * (2 * gy + 1) / (2 * gh);
        const uint8_t* row =
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
        for (uint32_t gx = 0; gx < gw; ++gx) {
            const uint32_t x = srcDesc.Width * (2 * gx + 1) / (2 * gw);
            const uint32_t px = *reinterpret_cast<const uint32_t*>(row + static_cast<size_t>(x) * 4);
            hash ^= px;
            hash *= 1099511628211ULL;  // FNV prime
        }
    }
    m_context->Unmap(m_stagingTex, 0);

    outSig = hash;
    return true;
}

DxgiCapture::DxgiCapture() = default;

DxgiCapture::~DxgiCapture()
{
    Shutdown();
}

std::vector<MonitorInfo> DxgiCapture::EnumMonitors()
{
    std::vector<MonitorInfo> monitors;

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = ::CreateDXGIFactory1(
        __uuidof(IDXGIFactory1),
        reinterpret_cast<void**>(factory.GetAddressOf()));
    if (FAILED(hr)) {
        return monitors;
    }

    for (UINT adapterIndex = 0;; ++adapterIndex) {
        ComPtr<IDXGIAdapter1> adapter;
        HRESULT hr = factory->EnumAdapters1(adapterIndex, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) {
            break;  // 适配器枚举完毕
        }
        if (FAILED(hr) || adapter == nullptr) {
            continue;
        }

        for (UINT outputIndex = 0;; ++outputIndex) {
            // EnumOutputs 是 IDXGIAdapter 的方法, 返回 IDXGIOutput
            ComPtr<IDXGIOutput> output;
            hr = adapter->EnumOutputs(outputIndex, output.GetAddressOf());
            if (hr == DXGI_ERROR_NOT_FOUND) {
                break;  // 该适配器输出枚举完毕
            }
            if (FAILED(hr) || output == nullptr) {
                continue;
            }

            DXGI_OUTPUT_DESC desc{};
            if (FAILED(output->GetDesc(&desc))) {
                continue;
            }

            MonitorInfo info;
            info.deviceName = desc.DeviceName;
            info.desktopRect = desc.DesktopCoordinates;
            info.adapterIndex = adapterIndex;
            info.outputIndex = outputIndex;
            info.attachedToDesktop = (desc.AttachedToDesktop != FALSE);
            info.primary = (desc.DesktopCoordinates.left == 0 &&
                            desc.DesktopCoordinates.top == 0);
            monitors.push_back(std::move(info));
        }
    }

    return monitors;
}

HRESULT DxgiCapture::LocateTargetOutput(const std::wstring& outputName,
                                        ComPtr<IDXGIAdapter1>& adapter,
                                        ComPtr<IDXGIOutput1>& output,
                                        uint32_t* outWidth,
                                        uint32_t* outHeight)
{
    const std::vector<MonitorInfo> monitors = EnumMonitors();

    const MonitorInfo* chosen = nullptr;

    if (!outputName.empty()) {
        // 按设备名精确选择 (如 \\.\DISPLAY47)
        for (const MonitorInfo& m : monitors) {
            if (SameDeviceName(m.deviceName.c_str(), outputName)) {
                chosen = &m;
                break;
            }
        }
    } else {
        // 未指定: 优先主显示器, 否则取第一个已接入桌面的输出
        for (const MonitorInfo& m : monitors) {
            if (m.attachedToDesktop && m.primary) {
                chosen = &m;
                break;
            }
        }
        if (chosen == nullptr) {
            for (const MonitorInfo& m : monitors) {
                if (m.attachedToDesktop) {
                    chosen = &m;
                    break;
                }
            }
        }
    }

    if (chosen == nullptr) {
        return DXGI_ERROR_NOT_FOUND;
    }

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = ::CreateDXGIFactory1(
        __uuidof(IDXGIFactory1),
        reinterpret_cast<void**>(factory.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    hr = factory->EnumAdapters1(chosen->adapterIndex, &adapter);
    if (FAILED(hr)) {
        return hr;
    }

    ComPtr<IDXGIOutput> rawOutput;
    hr = adapter->EnumOutputs(chosen->outputIndex, rawOutput.GetAddressOf());
    if (FAILED(hr)) {
        return hr;
    }

    // IDXGIOutput -> IDXGIOutput1 (DuplicateOutput 位于 IDXGIOutput1)
    hr = rawOutput.As(&output);
    if (FAILED(hr)) {
        return hr;
    }

    if (outWidth != nullptr && outHeight != nullptr) {
        DXGI_OUTPUT_DESC desc{};
        hr = output->GetDesc(&desc);
        if (FAILED(hr)) {
            return hr;
        }
        *outWidth = static_cast<uint32_t>(
            desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
        *outHeight = static_cast<uint32_t>(
            desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
    }

    return S_OK;
}

HRESULT DxgiCapture::CreateDevice()
{
    // Desktop Duplication 要求 D3D11 设备创建在输出所在的适配器上
    // VIDEO_SUPPORT (v0.4): QSV 后端的 MFT 经 MF D3D manager 绑定本设备,
    // 无此标志时 ResetDevice/SET_D3D_MANAGER 返回 E_INVALIDARG
    D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_10_0;
    HRESULT hr = ::D3D11CreateDevice(
        m_adapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,      // 指定适配器时必须用 UNKNOWN
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        kFeatureLevels,
        static_cast<UINT>(ARRAYSIZE(kFeatureLevels)),
        D3D11_SDK_VERSION,
        &m_device,
        &obtained,
        &m_context);

    if (hr == E_INVALIDARG) {
        // 老运行时不认识 11.1, 去掉后重试 (已知兼容性问题)
        hr = ::D3D11CreateDevice(
            m_adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
            kFeatureLevels + 1,
            static_cast<UINT>(ARRAYSIZE(kFeatureLevels) - 1),
            D3D11_SDK_VERSION,
            &m_device,
            &obtained,
            &m_context);
    }

    return hr;
}

HRESULT DxgiCapture::CreateDuplication()
{
    if (m_output == nullptr || m_device == nullptr) {
        return E_FAIL;
    }

    m_duplication.Reset();
    // IDXGIOutput1::DuplicateOutput 创建桌面复制会话
    return m_output->DuplicateOutput(m_device.Get(), &m_duplication);
}

HRESULT DxgiCapture::Initialize(const CaptureConfig& config)
{
    Shutdown();

    m_config = config;
    if (m_config.targetFps == 0) {
        m_config.targetFps = 60;
    }
    m_frameIntervalUs = 1000000LL / m_config.targetFps;
    m_lastSentWallUs = 0;
    m_hasPresentTime = false;
    m_lastPresentQpc = 0;

    HRESULT hr = LocateTargetOutput(m_config.outputName, m_adapter, m_output,
                                    &m_width, &m_height);
    if (FAILED(hr)) {
        Shutdown();
        return hr;
    }

    {
        DXGI_OUTPUT_DESC outDesc{};
        if (SUCCEEDED(m_output->GetDesc(&outDesc))) {
            m_desktopRect = outDesc.DesktopCoordinates;
        }
    }

    hr = CreateDevice();
    if (FAILED(hr)) {
        Shutdown();
        return hr;
    }

    hr = CreateDuplication();
    if (FAILED(hr)) {
        Shutdown();
        return hr;
    }

    // ---- 用实际采集纹理校正尺寸 ----
    //
    // LocateTargetOutput 用 DXGI_OUTPUT_DESC::DesktopCoordinates 计算尺寸, 那是
    // **逻辑(DPI 缩放后)坐标**。而 DuplicateOutput 返回的纹理是**物理像素**。
    // 显示器设了 125% 缩放时两者不一致 (实测逻辑 2048x1152, 物理 2560x1440),
    // 导致编码器按 2048x1152 初始化后, 每一帧都因尺寸不匹配被拒绝 (0 帧编码),
    // 上层还会反复触发"分辨率变化 -> 重建管线"。
    //
    // 这里抓一帧读纹理真实尺寸来覆盖。抓不到就保持原值 (不阻断初始化)。
    {
        DXGI_OUTDUPL_FRAME_INFO probeInfo{};
        ComPtr<IDXGIResource> probeResource;
        if (SUCCEEDED(m_duplication->AcquireNextFrame(500, &probeInfo,
                                                      probeResource.GetAddressOf())) &&
            probeResource) {
            ComPtr<ID3D11Texture2D> probeTexture;
            if (SUCCEEDED(probeResource.As(&probeTexture)) && probeTexture) {
                D3D11_TEXTURE2D_DESC td{};
                probeTexture->GetDesc(&td);
                if (td.Width > 0 && td.Height > 0) {
                    m_width = td.Width;
                    m_height = td.Height;
                }
            }
            probeTexture.Reset();
            probeResource.Reset();
            m_duplication->ReleaseFrame();
        }
    }

    return S_OK;
}

CaptureStatus DxgiCapture::AcquireFrame(uint32_t timeoutMs, CapturedFrame& out)
{
    out = CapturedFrame{};

    if (m_duplication == nullptr) {
        return CaptureStatus::NotInitialized;
    }
    if (m_frameAcquired) {
        // 防御: 上一帧未释放则先释放 (AcquireNextFrame 要求当前无帧持有)
        ReleaseFrame();
    }

    // 帧率控制的等待窗口: 只等到调用方给定的超时为止
    const ULONGLONG deadlineMs = ::GetTickCount64() + timeoutMs;

    // 注意: 此处**不做**限速 Sleep。
    // 历史教训: 在 AcquireFrame 入口 Sleep 补齐帧间隔, 会与 AcquireNextFrame
    // 自身的等待叠加 (Sleep 8ms + Acquire 等 16.6ms = 24.6ms),
    // 实测把 fps 从 46 拉到 34 —— 越"限速"越慢。
    // 帧率控制交给上层 (session.cpp 按墙钟跳过编码), 采集层保持全速。

    for (;;) {
        const ULONGLONG nowMs = ::GetTickCount64();
        const UINT waitMs = (nowMs >= deadlineMs)
                                ? 0u
                                : static_cast<UINT>(deadlineMs - nowMs);

        ComPtr<IDXGIResource> resource;
        DXGI_OUTDUPL_FRAME_INFO frameInfo{};
        HRESULT hr = m_duplication->AcquireNextFrame(waitMs, &frameInfo, &resource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            return CaptureStatus::NoFrame;
        }
        if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_SESSION_DISCONNECTED) {
            // 模式切换 / 全屏 / 锁屏导致 duplication 失效: 尝试重建后由上层重试
            m_duplication.Reset();
            CreateDuplication();
            return CaptureStatus::AccessLost;
        }
        if (FAILED(hr)) {
            return CaptureStatus::Error;
        }

        m_frameAcquired = true;

        // ---- 鼠标指针信息 (DXGI 不把指针烘进桌面图像, 必须自己合成) ----
        // 正常移动时优先采用 DXGI 同步提供的 PointerPosition (零额外开销且与桌面同帧);
        // 仅当 PointerPosition.Visible==false (移出屏幕或拖动窗口被 DWM 暂隐) 时,
        // 用实时 GetCursorInfo + m_desktopRect 区分"真的移出副屏"与"拖动冻结":
        //   - 移出副屏到主屏 -> cursorVisible=false, 立刻擦除边界光标;
        //   - 仍在副屏内拖动 -> cursorVisible=true, 用实时全局坐标防止原地残留。
        const bool dxgiVis = frameInfo.PointerPosition.Visible != FALSE;
        const POINT dxgiPos{frameInfo.PointerPosition.Position.x,
                            frameInfo.PointerPosition.Position.y};
        bool cursorVisible = dxgiVis;
        POINT cursorPos = dxgiPos;
        {
            CURSORINFO gci{};
            gci.cbSize = sizeof(gci);
            const LONG rw = m_desktopRect.right - m_desktopRect.left;
            const LONG rh = m_desktopRect.bottom - m_desktopRect.top;
            if (rw > 0 && rh > 0 && ::GetCursorInfo(&gci)) {
                const bool sysShow = (gci.flags & CURSOR_SHOWING) != 0 &&
                                     gci.hCursor != nullptr;
                const bool inRect = sysShow &&
                    gci.ptScreenPos.x >= m_desktopRect.left &&
                    gci.ptScreenPos.x < m_desktopRect.right &&
                    gci.ptScreenPos.y >= m_desktopRect.top &&
                    gci.ptScreenPos.y < m_desktopRect.bottom;
                if (!dxgiVis) {
                    cursorVisible = inRect;
                    if (inRect) {
                        LONG lx = gci.ptScreenPos.x - m_desktopRect.left;
                        LONG ly = gci.ptScreenPos.y - m_desktopRect.top;
                        if (m_width > 0 && static_cast<LONG>(m_width) != rw) {
                            lx = static_cast<LONG>(
                                static_cast<int64_t>(lx) * m_width / rw);
                        }
                        if (m_height > 0 && static_cast<LONG>(m_height) != rh) {
                            ly = static_cast<LONG>(
                                static_cast<int64_t>(ly) * m_height / rh);
                        }
                        cursorPos.x = lx;
                        cursorPos.y = ly;
                    }
                } else if (inRect && dxgiPos.x == m_lastCursorPos.x &&
                           dxgiPos.y == m_lastCursorPos.y) {
                    // DXGI 坐标未变 (拖动模态循环可能冻结 PointerPosition), 用全局坐标兜底
                    LONG lx = gci.ptScreenPos.x - m_desktopRect.left;
                    LONG ly = gci.ptScreenPos.y - m_desktopRect.top;
                    if (m_width > 0 && static_cast<LONG>(m_width) != rw) {
                        lx = static_cast<LONG>(
                            static_cast<int64_t>(lx) * m_width / rw);
                    }
                    if (m_height > 0 && static_cast<LONG>(m_height) != rh) {
                        ly = static_cast<LONG>(
                            static_cast<int64_t>(ly) * m_height / rh);
                    }
                    cursorPos.x = lx;
                    cursorPos.y = ly;
                }
            }
        }
        // 指针形状或位置变化 = 桌面需要重绘 (即使 LastPresentTime 没变)
        const bool cursorMoved = (cursorVisible != m_lastCursorVisible) ||
                                 (cursorVisible &&
                                  (cursorPos.x != m_lastCursorPos.x ||
                                   cursorPos.y != m_lastCursorPos.y));
        m_cursorVisible = cursorVisible;
        m_cursorPos = cursorPos;
        m_cursorMoved = cursorMoved;

        // 静态画面检测: LastPresentTime 未变化 => 桌面内容自上次以来无更新
        // 注意: 指针移动也算"需要更新", 否则静止桌面上鼠标会卡住不动
        // (下方的内容校验可能把静态改判为非静态, 故不是 const)
        bool isStatic =
            m_config.detectStatic && m_hasPresentTime &&
            (frameInfo.LastPresentTime.QuadPart == m_lastPresentQpc) && !cursorMoved;

        // 采集到帧就记录呈现时刻 (含随后被丢弃的帧)
        m_lastPresentQpc = frameInfo.LastPresentTime.QuadPart;
        m_hasPresentTime = true;

        // IDXGIResource -> ID3D11Texture2D (QueryInterface 获取 GPU 纹理)
        ID3D11Texture2D* rawTexture = nullptr;
        hr = resource->QueryInterface(
            __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&rawTexture));
        if (FAILED(hr) || rawTexture == nullptr) {
            // ReleaseFrame 前必须释放对帧资源的所有引用
            resource.Reset();
            ReleaseFrame();
            return CaptureStatus::Error;
        }
        ComPtr<ID3D11Texture2D> texture;
        texture.Attach(rawTexture);

        // 时间戳: LastPresentTime 在"只有指针移动"的帧上可能为 0 或保持不变,
        // 直接透传会让解码器收到回退/重复的 pts (0 -> 18303217696 -> 0),
        // 输出顺序错乱, 表现为画面黑白闪烁。
        //
        // 保证 pts 单调递增。注意**不能**用 "上一帧 + 1us": 静止桌面下指针移动
        // 每帧只 +1us, 而真实时间推进了 16ms, pts 会严重滞后于墙钟 (漂移),
        // 解码器按 pts 调度输出时表现为卡顿/闪烁。改用墙钟差值推进。
        int64_t ptsUs = HundredNsToUs(frameInfo.LastPresentTime.QuadPart);
        const int64_t nowWallUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (ptsUs <= m_lastOutPtsUs) {
            int64_t delta = (m_lastOutWallUs != 0) ? (nowWallUs - m_lastOutWallUs) : 1;
            if (delta < 1) delta = 1;
            ptsUs = m_lastOutPtsUs + delta;
        }
        m_lastOutPtsUs = ptsUs;
        m_lastOutWallUs = nowWallUs;

        // 记录本帧已发出 (供下一轮限速判定使用)
        m_lastSentWallUs = nowWallUs;

        // 采集到帧就记录呈现时刻 (含随后被丢弃的帧)
        //
        // 【为什么必须这样做】
        // DXGI Desktop Duplication 在持有帧期间 (AcquireNextFrame 到 ReleaseFrame)
        // 不会累积新的桌面更新, 新帧被丢弃。
        // 原实现把 ReleaseFrame 推迟到编码完成之后, 于是编码耗时 (实测 5.4ms)
        // 内产生的桌面帧全部丢失。
        // 实测证据: 纯采集探针 64.4fps, 而"采集+编码"完整管线只有 50.8fps,
        //           差额恰好等于"编码耗时期间无人接收的帧"。
        //
        // 改为: 取到帧后立刻 CopyResource 到自有纹理, 随即 ReleaseFrame,
        //       让 DXGI 在后续编码期间继续采集。
        D3D11_TEXTURE2D_DESC srcDesc{};
        texture->GetDesc(&srcDesc);

        // ---- 格式守卫 (IMPROVEMENT-PLAN A1) ----
        // 编码链路仅支持 B8G8R8A8_UNORM (SDR 桌面)。HDR 桌面为 R16G16B16A16_FLOAT,
        // 与既有拷贝纹理/NVENC 输入格式不一致时 CopyResource 会静默失败
        // (仅 debug layer 报告), 表现为"日志全绿、画面全黑", 必须显式拦截。
        if (srcDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            static bool formatWarned = false;
            if (!formatWarned) {
                formatWarned = true;
                std::printf("[采集诊断] 桌面纹理格式 0x%08X 非 B8G8R8A8_UNORM "
                            "(常见原因: 系统开启了 HDR)\n",
                            static_cast<unsigned int>(srcDesc.Format));
            }
        }
        if (m_copyTexture && srcDesc.Format != m_copyFormat) {
            // 运行中源格式变化 (如中途切换 HDR): 丢弃本帧, 由上层错误计数触发
            // 管线重建; 重建后按新格式重建拷贝纹理, 再由 session 的格式断言退出。
            texture.Reset();
            resource.Reset();
            m_duplication->ReleaseFrame();
            m_frameAcquired = false;
            return CaptureStatus::Error;
        }

        // 自有纹理按桌面尺寸创建/复用 (尺寸变化时重建)
        if (!m_copyTexture || m_copyW != srcDesc.Width || m_copyH != srcDesc.Height) {
            m_copyTexture.Reset();
            // 纹理重建后旧的 RTV 悬空, 必须一并释放
            ReleaseCursorPipeline();
            D3D11_TEXTURE2D_DESC td = srcDesc;
            td.Usage = D3D11_USAGE_DEFAULT;
            // 需要 RENDER_TARGET: NVENC 的 nvEncMapInputResource 要求绑定该标志
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            td.CPUAccessFlags = 0;
            td.MiscFlags = 0;
            if (FAILED(m_device->CreateTexture2D(&td, nullptr,
                                                 m_copyTexture.ReleaseAndGetAddressOf()))) {
                // 创建失败: 退回旧路径 (继续持有帧, 由上层 ReleaseFrame)
                m_copyTexture.Reset();
                m_copyW = 0;
                m_copyH = 0;
                m_copyFormat = DXGI_FORMAT_UNKNOWN;
            } else {
                m_copyW = srcDesc.Width;
                m_copyH = srcDesc.Height;
                m_copyFormat = srcDesc.Format;   // 格式守卫 (A1): 记录实际格式
            }
        }

        ID3D11Texture2D* deliverTexture = texture.Get();
        if (m_copyTexture) {
            // 桌面 -> 自有纹理 (一次全屏拷贝, 无法避免)
            m_context->CopyResource(m_copyTexture.Get(), texture.Get());

            // ---- 把鼠标指针画进这张纹理 (可选, 默认关闭) ----
            if (m_config.enableCursorOverlay) {
                if (SUCCEEDED(EnsureCursorPipeline(m_copyW, m_copyH))) {
                    UpdateCursorTexture(frameInfo);   // GDI 渲染, 更新 m_sysCursorValid

                    if (cursorVisible && m_sysCursorValid && m_cursorSRV) {
                        // 减去热点: 定位点到左上角偏移
                        RenderCursorOnCopy(m_copyW, m_copyH,
                                           cursorPos.x - m_cursorHotX,
                                           cursorPos.y - m_cursorHotY);
                    }
                }
            }
            deliverTexture = m_copyTexture.Get();

            // ---- 内容校验兜底 (MPO/overlay 视频) ----
            // LastPresentTime 判为"静态"时, 先把拷贝纹理回读采样算一个签名;
            // 与上一帧签名不同说明画面其实在动 (视频播放), 撤销静态判定。
            // 只在候选静态帧上做, 正常动态帧不付这个开销。
            if (isStatic) {
                uint64_t sig = 0;
                if (ComputeContentSignature(m_copyTexture.Get(), sig)) {
                    if (m_hasContentSig && sig != m_contentSig) {
                        // 画面变了: 不是静态, 需要编码
                        isStatic = false;
                    }
                    m_contentSig = sig;
                    m_hasContentSig = true;
                }
            }

            // 拷贝完成, 立刻释放 DXGI 帧: 让 DXGI 在后续编码期间继续采集。
            // 先释放对 DXGI 帧资源的引用 (API 要求), 再 ReleaseFrame。
            texture.Reset();
            resource.Reset();
            m_duplication->ReleaseFrame();
            m_frameAcquired = false;

            // 交给调用方的纹理由上层 ReleaseFrame() 管理 (仅重置引用, 不再调 DXGI)
            m_frameTexture = m_copyTexture;
        } else {
            // 退路: 拷贝纹理创建失败时维持旧行为 (持有 DXGI 帧到上层 ReleaseFrame)
            m_frameResource = resource;
            m_frameTexture = texture;
        }

        D3D11_TEXTURE2D_DESC desc{};
        deliverTexture->GetDesc(&desc);

        // 记录本帧指针状态, 供下一帧比较是否移动
        m_lastCursorVisible = m_cursorVisible;
        m_lastCursorPos = m_cursorPos;

        out.texture = deliverTexture;
        out.width = desc.Width;
        out.height = desc.Height;
        out.format = desc.Format;
        out.ptsUs = ptsUs;
        out.isStatic = isStatic;

        return (m_config.detectStatic && isStatic) ? CaptureStatus::FrameUnchanged
                                                   : CaptureStatus::Ok;
    }
}

void DxgiCapture::ReleaseFrame()
{
    if (!m_frameAcquired) {
        return;
    }

    // 必须先释放对帧资源的所有引用, 再调用 ReleaseFrame
    m_frameTexture.Reset();
    m_frameResource.Reset();
    m_duplication->ReleaseFrame();
    m_frameAcquired = false;
}

HRESULT DxgiCapture::Reset()
{
    if (m_output == nullptr || m_device == nullptr) {
        return E_FAIL;
    }

    ReleaseFrame();
    m_frameTexture.Reset();
    m_frameResource.Reset();
    return CreateDuplication();
}

void DxgiCapture::Shutdown()
{
    ReleaseFrame();
    // 光标合成资源必须在设备销毁之前释放
    ReleaseCursorPipeline();
    if (m_stagingTex != nullptr) {
        m_stagingTex->Release();
        m_stagingTex = nullptr;
    }
    m_hasContentSig = false;
    m_contentSig = 0;
    m_copyTexture.Reset();
    m_copyW = 0;
    m_copyH = 0;
    m_copyFormat = DXGI_FORMAT_UNKNOWN;
    m_frameTexture.Reset();
    m_frameResource.Reset();
    m_duplication.Reset();
    m_context.Reset();
    m_device.Reset();
    m_output.Reset();
    m_adapter.Reset();

    m_frameAcquired = false;
    m_hasPresentTime = false;
    m_lastPresentQpc = 0;
    m_lastSentWallUs = 0;
    m_width = 0;
    m_height = 0;
}

bool DxgiCapture::IsInitialized() const
{
    return m_duplication != nullptr && m_device != nullptr;
}

ID3D11Device* DxgiCapture::GetDevice() const
{
    return m_device.Get();
}

ID3D11DeviceContext* DxgiCapture::GetContext() const
{
    return m_context.Get();
}

uint32_t DxgiCapture::GetWidth() const
{
    return m_width;
}

uint32_t DxgiCapture::GetHeight() const
{
    return m_height;
}

uint32_t DxgiCapture::GetTargetFps() const
{
    return m_config.targetFps;
}

} // namespace capture
} // namespace uss