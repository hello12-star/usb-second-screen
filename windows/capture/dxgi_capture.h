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
    // 是否把鼠标指针合成进采集纹理。
    // 默认关闭: 光标合成仍在调试中 (MASKED_COLOR 类型会产生黑块),
    // 关闭可保证画面干净。用 --cursor 命令行开关启用。
    bool enableCursorOverlay = false;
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

    // ---- 鼠标指针状态 ----
    // DXGI Desktop Duplication 的桌面图像不含鼠标指针 (API 设计如此)。
    // 本类只负责把指针的**位置与可见性**暴露给上层, 由 Android 端叠加绘制;
    // 不在 PC 端做 GPU 合成, 避免每帧全屏 CopyResource 的显存带宽开销
    // (2560x1440 每帧 14.7MB, 60fps 约 884MB/s, 会明显拖慢帧率)。
    bool IsCursorVisible() const { return m_cursorVisible; }
    POINT GetCursorPos() const { return m_cursorPos; }
    // 指针自上一帧以来是否移动/显隐变化 (用于触发一帧编码让 Android 更新位置)
    bool IsCursorMoved() const { return m_cursorMoved; }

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

    // ---- 采集拷贝纹理 (解耦"采集"与"编码"的串行关系) ----
    // DXGI 在持有帧期间不累积桌面更新。若把 ReleaseFrame 推迟到编码完成之后,
    // 编码耗时 (实测 5.4ms) 内产生的桌面帧全部丢失, 帧率从 64fps 掉到 50fps。
    // 因此采集后立刻拷贝到本纹理并即时 ReleaseFrame, 让 DXGI 继续收帧。
    ComPtr<ID3D11Texture2D> m_copyTexture;
    uint32_t m_copyW = 0;
    uint32_t m_copyH = 0;
    // 拷贝纹理实际格式 (格式守卫用, IMPROVEMENT-PLAN A1):
    // 运行中源格式变化 (如中途开启 HDR) 时与 srcDesc.Format 比对拦截。
    DXGI_FORMAT m_copyFormat = DXGI_FORMAT_UNKNOWN;
    // 诊断: 全屏 CopyResource 耗时统计
    int64_t m_copyUsSum = 0;
    uint64_t m_copyCount = 0;

    // ---- 光标合成 (把指针画进采到的纹理) ----
    //
    // 为什么在 PC 端画而不是 Android 叠加:
    //   Android 端 overlay 是独立 View, 与 SurfaceView 的视频渲染刷新时机不同,
    //   必然产生错位/滞后/闪烁 (实测: 移动不顺畅、长按后出现两个不同大小的光标)。
    //   把指针画进视频帧后, 它与画面严格同帧, 不存在同步问题。
    //
    // 为什么不会拖慢帧率:
    //   早期在 PC 端合成时每帧额外做一次全屏 CopyResource (2560x1440 = 14.7MB),
    //   导致帧率掉到 6fps。现在采集层本来就要拷贝到 m_copyTexture, 只需在这张
    //   纹理上多画一个小 quad (<0.1ms), 无额外全屏拷贝。
    HRESULT EnsureCursorPipeline(uint32_t width, uint32_t height);
    void UpdateCursorTexture(const DXGI_OUTDUPL_FRAME_INFO& info);
    void UploadCursorBGRA(const std::vector<uint8_t>& bgra, uint32_t outW, uint32_t outH);
    void RenderCursorOnCopy(uint32_t width, uint32_t height, int32_t x, int32_t y);
    void ReleaseCursorPipeline();

    // 内容签名 (静态检测兜底): 在 texture 上按 8x8 网格采样计算哈希。
    // 返回 false 表示本次无法采样 (此时调用方保持原静态判定, 不阻塞)。
    bool ComputeContentSignature(ID3D11Texture2D* texture, uint64_t& outSig);

    ComPtr<ID3D11RenderTargetView> m_copyRTV;      // m_copyTexture 的渲染目标
    ComPtr<ID3D11VertexShader> m_cursorVS;
    ComPtr<ID3D11PixelShader> m_cursorPS;
    ComPtr<ID3D11Buffer> m_cursorVB;
    ComPtr<ID3D11Buffer> m_cursorCB;
    ComPtr<ID3D11InputLayout> m_cursorLayout;
    ComPtr<ID3D11BlendState> m_cursorBlend;
    ComPtr<ID3D11SamplerState> m_cursorSampler;
    ComPtr<ID3D11RasterizerState> m_cursorRaster;
    ComPtr<ID3D11Texture2D> m_cursorTex;
    ComPtr<ID3D11ShaderResourceView> m_cursorSRV;
    uint32_t m_cursorTexW = 0;
    uint32_t m_cursorTexH = 0;
    // GDI 光标位图缓存: 同一 HCURSOR 句柄表示形状未变, 无需重新渲染
    void* m_lastHCursor = nullptr;           // HCURSOR (void* 避免头文件依赖)
    bool m_sysCursorValid = false;           // GetCursorInfo 是否报告光标可见
    // 光标热点: 指针定位点相对位图左上角的偏移, 绘制时需减去
    int32_t m_cursorHotX = 0;
    int32_t m_cursorHotY = 0;
    bool m_cursorPipelineReady = false;

    // ---- 鼠标指针 ----
    // DXGI Desktop Duplication 返回的桌面图像**不含鼠标指针**(API 设计如此)。
    // 本类只上报指针的位置/可见性, 由 Android 端叠加绘制。
    // 不在 PC 端做 GPU 合成: 每帧全屏 CopyResource (2560x1440 = 14.7MB)
    // 在 60fps 下需要约 884MB/s 显存带宽, 会显著拖慢帧率。
    bool m_cursorVisible = false;
    POINT m_cursorPos{0, 0};
    bool m_lastCursorVisible = false;
    POINT m_lastCursorPos{0, 0};
    bool m_cursorMoved = false;

    // 输出的上一帧 pts (微秒): 保证单调递增。
    // 只有指针移动的帧 LastPresentTime 可能为 0 或不前进, 直接透传会让
    // 解码器收到回退的 pts, 导致输出顺序错乱、画面黑白闪烁。
    int64_t m_lastOutPtsUs = 0;
    // 上一帧输出时的墙钟 (微秒): 用于给指针帧推算合理的 pts 增量。
    // 若每次只 +1us, pts 会严重滞后于真实时间, 解码器调度错乱。
    int64_t m_lastOutWallUs = 0;

    // 静态画面检测: 最近一次观察到的 LastPresentTime (100ns 单位)
    bool m_hasPresentTime = false;
    LONGLONG m_lastPresentQpc = 0;

    // 内容校验 (静态检测的兜底): LastPresentTime 对硬件叠加层 (MPO) 视频并不可靠,
    // 播放器把视频画在 overlay 平面时桌面图像不变, LastPresentTime 冻结, 但视频
    // 其实在动。此时若直接判静态会跳过编码 -> 帧率掉到 40~50, 打开弹幕后 DWM
    // 把弹幕合成进桌面图像, LastPresentTime 恢复前进, 帧率回到 60 (用户实测症状)。
    // 做法: isStatic 成立后, 再对拷贝纹理做一次小网格采样比对 (8x8 网格), 有变化
    // 就判为非静态。只有 "LastPresentTime 不变" 的候选帧才付这个开销。
    bool m_hasContentSig = false;
    uint64_t m_contentSig = 0;      // 上一帧的内容签名 (采样点哈希)
    ID3D11Texture2D* m_stagingTex = nullptr;  // 内容比对用的 CPU 可读暂存纹理

    // 帧率控制
    int64_t m_frameIntervalUs = 0;  // 目标帧间隔 (微秒)
    // 下一帧最早呈现时刻 (100ns 单位, 基准为 DXGI 的 LastPresentTime)。
    // 必须用呈现戳而非墙钟: AcquireNextFrame 的返回时刻含唤醒延迟, 用墙钟做
    // 节流基准会把随机抖动当成"帧来得太早", 导致约一半帧被误丢 (实测 60->40fps)。
    // 帧率上限控制 (墙钟最小间隔, 恒定速率无突发)
    // 目标: 每帧至少间隔 1/targetFps, 保护解码端输入队列不溢出。
    // 若发送 burst 快于屏幕物理刷新率, 平板端会丢 P 帧,
    // H.265 参考链断裂 -> 持续花屏。
    int64_t m_lastSentWallUs = 0;      // 上一帧发出时刻 (us)

    uint32_t m_width = 0;
    uint32_t m_height = 0;
    RECT m_desktopRect{};          // 当前输出在虚拟桌面中的坐标范围
};

} // namespace capture
} // namespace uss
