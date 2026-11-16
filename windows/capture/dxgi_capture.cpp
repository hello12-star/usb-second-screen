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
#include <utility>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")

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
    D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_10_0;
    HRESULT hr = ::D3D11CreateDevice(
        m_adapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,      // 指定适配器时必须用 UNKNOWN
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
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
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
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
    m_nextDueUs = 0;
    m_hasPresentTime = false;
    m_lastPresentQpc = 0;

    HRESULT hr = LocateTargetOutput(m_config.outputName, m_adapter, m_output,
                                    &m_width, &m_height);
    if (FAILED(hr)) {
        Shutdown();
        return hr;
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

        // 静态画面检测: LastPresentTime 未变化 => 桌面内容自上次以来无更新
        const bool isStatic =
            m_config.detectStatic && m_hasPresentTime &&
            (frameInfo.LastPresentTime.QuadPart == m_lastPresentQpc);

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

        const int64_t ptsUs = HundredNsToUs(frameInfo.LastPresentTime.QuadPart);

        // 帧率控制: 用墙钟时间 (steady_clock) 做节流基准。
        //
        // 【关键修复】原来用 DXGI 的 LastPresentTime (ptsUs) 做基准,
        // 当 targetFps 接近显示器物理刷新率时, 呈现戳步进常略小于 1/fps
        // (驱动取整/抖动), 导致 ptsUs < m_nextDueUs 反复成立, 每 2~3 帧丢 1 帧,
        // 60fps 被腰斩到 20~30fps。墙钟基准不存在这个系统性偏差。
        const int64_t nowWallUs =
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count();
        if (m_nextDueUs != 0 && nowWallUs < m_nextDueUs) {
            // 先释放引用再 ReleaseFrame (API 要求)
            texture.Reset();
            resource.Reset();
            ReleaseFrame();
            continue;  // 继续等下一个到达预算的帧
        }
        m_nextDueUs = nowWallUs + m_frameIntervalUs;

        // 提交给调用方: 缓存资源引用, ReleaseFrame() 时统一释放
        m_frameResource = resource;
        m_frameTexture = texture;

        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);

        out.texture = texture.Get();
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
    m_nextDueUs = 0;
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
