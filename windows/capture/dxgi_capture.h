/**
 * USB Second Screen - DXGI Desktop Duplication 屏幕采集
 *
 * 功能:
 *   - 枚举适配器/输出, 按设备名 (如 \\.\DISPLAY47) 选择目标显示器
 *   - IDXGIOutput1::DuplicateOutput 创建桌面复制会话
 *   - AcquireNextFrame / ReleaseFrame 采集 GPU 纹理帧 (ID3D11Texture2D)
 *   - 帧率控制 (60fps / 120fps): 源帧率高于目标帧率时按呈现时间戳丢帧
 *   - 静态画面检测: frameInfo.LastPresentTime 未变化 = 桌面内容无更新
 *
 * 线程模型: 单线程使用 (非线程安全)。
 * 本类创建的 ID3D11Device 供 NVENC 编码器复用 (GetDevice),
 * 保证采集与编码绑定在同一块 GPU 上。
 */

#pragma once

// Desktop Duplication 需要 Windows 8+ (DXGI 1.2)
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
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace uss {
namespace capture {

using Microsoft::WRL::ComPtr;

// 枚举到的显示器信息
struct MonitorInfo {
    std::wstring deviceName;     // 设备名, 如 \\.\DISPLAY47
    RECT desktopRect{};          // 虚拟桌面坐标
    uint32_t adapterIndex = 0;   // 适配器序号
    uint32_t outputIndex = 0;    // 输出序号
    bool attachedToDesktop = false;
    bool primary = false;        // 虚拟桌面原点 (0,0) 所在显示器
};

// 采集配置
struct CaptureConfig {
    std::wstring outputName;     // 目标显示器设备名; 空 = 主显示器
    uint32_t targetFps = 60;     // 目标帧率 (60 / 120)
    bool detectStatic = true;    // 启用静态画面检测
};

// 采集结果状态
enum class CaptureStatus {
    Ok = 0,          // 成功获得一帧新画面
    NoFrame,         // 超时, 无新帧 (DXGI_ERROR_WAIT_TIMEOUT)
    FrameUnchanged,  // 桌面内容未变化 (静态画面), out.isStatic == true
    AccessLost,      // duplication 失效 (模式切换/全屏/锁屏), 本方法内部已重建
    NotInitialized,  // 未初始化
    Error,           // 其它错误
};

// 采集到的一帧 (GPU 纹理, 零拷贝交给编码器)
struct CapturedFrame {
    ID3D11Texture2D* texture = nullptr;  // 内部持有, ReleaseFrame() 前有效
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    int64_t ptsUs = 0;                   // LastPresentTime 换算的微秒时间戳
    bool isStatic = false;               // 与最近一次观察到的呈现时刻相同
};

class DxgiCapture {
public:
    DxgiCapture();
    ~DxgiCapture();

    DxgiCapture(const DxgiCapture&) = delete;
    DxgiCapture& operator=(const DxgiCapture&) = delete;

    // 枚举所有桌面输出 (供上层选择目标显示器)
    static std::vector<MonitorInfo> EnumMonitors();

    // 初始化: 定位显示器 -> 创建 D3D11 设备 -> DuplicateOutput
    HRESULT Initialize(const CaptureConfig& config);

    // 采集一帧; timeoutMs 透传给 AcquireNextFrame
    // 内部自动丢弃低于帧率预算的帧, 并在 AccessLost 时重建 duplication
    CaptureStatus AcquireFrame(uint32_t timeoutMs, CapturedFrame& out);

    // 释放当前帧: 先释放帧资源引用, 再调用 ReleaseFrame (API 要求)
    void ReleaseFrame();

    // 重建 duplication (显示器/设备不变); AccessLost 后可手动调用
    HRESULT Reset();

    // 彻底释放 (设备 / duplication / 帧资源)
    void Shutdown();

    bool IsInitialized() const;

    // 与编码器共用的 D3D11 设备/上下文
    ID3D11Device* GetDevice() const;
    ID3D11DeviceContext* GetContext() const;

    uint32_t GetWidth() const;
    uint32_t GetHeight() const;
    uint32_t GetTargetFps() const;

private:
    // 按输出名定位显示器, 并返回对应适配器/输出的 COM 对象
    static HRESULT LocateTargetOutput(const std::wstring& outputName,
                                      ComPtr<IDXGIAdapter1>& adapter,
                                      ComPtr<IDXGIOutput1>& output,
                                      uint32_t* outWidth,
                                      uint32_t* outHeight);

    HRESULT CreateDevice();
    HRESULT CreateDuplication();

    CaptureConfig m_config;

    ComPtr<IDXGIAdapter1> m_adapter;
    ComPtr<IDXGIOutput1> m_output;
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_context;
    ComPtr<IDXGIOutputDuplication> m_duplication;

    // 当前已获取但未释放的帧
    ComPtr<IDXGIResource> m_frameResource;
    ComPtr<ID3D11Texture2D> m_frameTexture;
    bool m_frameAcquired = false;

    // 静态画面检测: 最近一次观察到的 LastPresentTime (100ns 单位)
    bool m_hasPresentTime = false;
    LONGLONG m_lastPresentQpc = 0;

    // 帧率控制
    int64_t m_frameIntervalUs = 0;  // 目标帧间隔 (微秒)
    int64_t m_nextDueUs = 0;        // 下一帧最早接收时刻 (微秒)

    uint32_t m_width = 0;
    uint32_t m_height = 0;
};

} // namespace capture
} // namespace uss
