/**
 * USB Second Screen - 输入注入模块 (InputInjector)
 *
 * 功能:
 *   - 坐标映射: 协议归一化坐标 (0.0-1.0) -> 目标显示器桌面绝对像素坐标
 *   - 多点触摸注入: InitializeTouchInjection / InjectTouchInput
 *   - 手写笔注入:   CreateSyntheticPointerDevice(PT_PEN) / InjectSyntheticPointerInput
 *   - 鼠标降级:     触摸/笔不可用时用 SendInput 模拟单指 + 滚轮
 *   - 滚轮注入:     MOUSEEVENTF_WHEEL / MOUSEEVENTF_HWHEEL
 *
 * 三种后端:
 *   Touch - 多点触摸 (Windows 8+)
 *   Pen   - 手写笔   (Windows 10 1809+)
 *   Mouse - 降级方案 (SendInput, 任意版本), 触摸/笔初始化失败时自动启用
 *
 * 线程模型: 单线程使用 (非线程安全)。Win32 要求注入调用来自初始化它们的同一线程,
 *           故 Initialize 与各 Inject* 必须在同一线程调用。
 */

#pragma once

// InjectSyntheticPointerInput / CreateSyntheticPointerDevice / POINTER_TYPE_INFO
// 要求 Windows 10 1809 (build 17763) 及以上。
// 依据: https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-injectsyntheticpointerinput
//       Requirements -> Minimum supported client: Windows 10, version 1809
// 因此编译器宏需 >= 0x0A00 才能从 winuser.h 中取得这些声明。
// 注意: 不要在此手写 NTDDI_* 宏 (会与 sdkddkver.h 冲突);
// 若工具链把 NTDDI_VERSION 缺省到低于 RS5, 请用 -DNTDDI_VERSION=0x0A000006 显式指定。
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00   // Windows 10
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <winuser.h>

#include <cstdint>

#include "uss_protocol.h"

// ---- 工具链能力检查 ----
// 合成指针注入 API (CreateSyntheticPointerDevice / InjectSyntheticPointerInput)
// 是 Windows 10 1809 (build 17763) 新增的。需要满足:
//   1. 编译器宏 _WIN32_WINNT >= 0x0A00 且 NTDDI_VERSION >= 0x0A000006
//   2. 所用 SDK 的 winuser.h 确实是 RS5 或更新版本
// 旧版 MinGW-w64 (如 8.1.0 的 2018 年头文件) 有 _WIN32_WINNT 支持但缺这些声明。
// 此处做能力探测, 缺 API 时**降级**——手写笔注入返回 Unsupported,
// 触摸与鼠标降级路径仍然可用, 不阻断整体构建。
#if !defined(USS_INPUT_HAS_SYNTHETIC_POINTER)
#  if defined(HSYNTHETICPOINTERDEVICE) && defined(POINTER_FEEDBACK_DEFAULT)
#    define USS_INPUT_HAS_SYNTHETIC_POINTER 1
#  else
#    define USS_INPUT_HAS_SYNTHETIC_POINTER 0
#  endif
#endif

// 触摸注入 (InjectTouchInput) 是 Windows 8 就有的 API, 绝大多数工具链都支持;
// 仅在极端情况下缺失时同样降级到鼠标后端。
#if !defined(USS_INPUT_HAS_TOUCH_INJECTION)
#  if defined(POINTER_TOUCH_INFO) && defined(TOUCH_MASK_PRESSURE)
#    define USS_INPUT_HAS_TOUCH_INJECTION 1
#  else
#    define USS_INPUT_HAS_TOUCH_INJECTION 0
#  endif
#endif

namespace uss {
namespace input {

// ==================== 注入后端 ====================
enum class InjectorBackend {
    None = 0,   // 未初始化
    Touch,      // 多点触摸   (InjectTouchInput)
    Pen,        // 手写笔     (InjectSyntheticPointerInput)
    Mouse,      // 鼠标降级   (SendInput)
};

const char* BackendName(InjectorBackend b);

// ==================== 配置 ====================
struct InjectorConfig {
    // 目标显示器在虚拟桌面中的矩形 (像素)。
    // 由上层用 MonitorFromPoint / GetMonitorInfo 或 EnumDisplayMonitors 获得。
    // 归一化坐标 (0,0) 映射到 left/top, (1,1) 映射到 (right-1)/(bottom-1)。
    RECT targetRect{};

    // 最大同时触点数, 默认取协议上限 (10)。
    // InitializeTouchInjection 的 maxCount 允许 1..MAX_TOUCH_COUNT(256), 这里再受内部槽位上限约束。
    uint32_t maxTouchPoints = protocol::MAX_TOUCH_POINTS;

    // 触摸可视化反馈模式 (POINTER_FEEDBACK_MODE 枚举值):
    //   POINTER_FEEDBACK_DEFAULT  = 1  遵循系统 "笔和触控" 设置
    //   POINTER_FEEDBACK_INDIRECT = 2  强制显示 (覆盖用户设置)
    //   POINTER_FEEDBACK_NONE     = 3  不显示
    // 依据: https://learn.microsoft.com/en-us/windows/win32/api/winuser/ne-winuser-pointer_feedback_mode
    // 旧工具链可能不定义该枚举, 用数值 1 (POINTER_FEEDBACK_DEFAULT) 作为等价默认值。
#if USS_INPUT_HAS_SYNTHETIC_POINTER
    DWORD touchFeedbackMode = POINTER_FEEDBACK_DEFAULT;
#else
    DWORD touchFeedbackMode = 1;
#endif

    // 手写笔可视化反馈模式 (同上枚举, 注意类型是 POINTER_FEEDBACK_MODE)
#if USS_INPUT_HAS_SYNTHETIC_POINTER
    int   penFeedbackMode = POINTER_FEEDBACK_DEFAULT;
#else
    int   penFeedbackMode = 1;
#endif

    bool enableTouch = true;   // 尝试启用触摸后端; 失败自动降级到鼠标
    bool enablePen   = true;   // 尝试启用笔后端;   失败则笔事件降级为鼠标

    // ERROR_NOT_READY 重试策略。
    // 依据: InjectTouchInput 文档 —— 两次注入间隔不足 0.1ms 时可能返回 ERROR_NOT_READY,
    //       "the injection application needs to retry the same frame again for injection to succeed"。
    int   notReadyMaxRetries   = 8;     // 最大重试次数
    DWORD notReadyRetrySleepUs = 200;   // 每次重试前休眠微秒 (>100us 即可跨过 0.1ms 窗口)
};

// ==================== 注入结果 ====================
enum class InjectResult {
    Ok = 0,
    NotInitialized,     // 未初始化
    InvalidArgument,    // 参数非法 (坐标越界 / 触点 ID 非法 / 索引越界)
    NotReady,           // ERROR_NOT_READY 重试耗尽, 本帧未注入
    ApiFailure,         // API 返回失败, 详见 lastError
    Unsupported,        // 当前后端不支持该事件
};

struct InjectStatus {
    InjectResult result = InjectResult::Ok;
    DWORD lastError = 0;   // ApiFailure / NotReady 时有意义

    bool Ok() const { return result == InjectResult::Ok; }
    explicit operator bool() const { return Ok(); }
};

// ==================== 坐标映射 ====================
// 归一化 (0.0-1.0) -> 目标显示器绝对像素坐标。
// 独立成类便于上层复用与单独验证。
class CoordinateMapper {
public:
    CoordinateMapper() = default;
    explicit CoordinateMapper(const RECT& targetRect) { SetTargetRect(targetRect); }

    // 设置/更新目标显示器矩形。返回 false 表示矩形非法 (宽或高 <= 0)。
    bool SetTargetRect(const RECT& targetRect);
    const RECT& TargetRect() const { return m_rect; }
    bool IsValid() const { return m_valid; }

    // 归一化 -> 目标显示器绝对像素坐标 (虚拟桌面坐标系)。
    // 自动处理多显示器偏移 (结果已加上 rect.left / rect.top),
    // 并钳制到 [left, right-1] x [top, bottom-1]。
    POINT ToPixel(float normX, float normY) const;

    // 归一化 -> 绝对坐标 (0..65535), 供 MOUSEEVENTF_ABSOLUTE 使用。
    // 注意: SendInput 的绝对坐标不是像素, 而是把整个虚拟桌面线性映射到 0..65535;
    //       且必须同时带 MOUSEEVENTF_VIRTUALDESK 才会映射到整个虚拟桌面,
    //       否则 MOUSEEVENTF_ABSOLUTE 只映射到主显示器。
    void ToAbsolute65535(float normX, float normY, LONG& outX, LONG& outY) const;

    // 归一化长度 (如触点大小) -> 像素长度, 按目标显示器像素尺寸缩放
    int ScaleLength(float normLength) const;

private:
    RECT m_rect{};
    bool m_valid = false;
};

// ==================== 输入注入器 ====================
class InputInjector {
public:
    // 压力/倾斜相关量程 (Win32 官方定义, 详见 .cpp 顶部说明)
    static constexpr float kTouchPressureMax = 1024.0f;   // POINTER_TOUCH_INFO.pressure: 0-1024
    static constexpr float kPenPressureMax   = 1024.0f;   // POINTER_PEN_INFO.pressure:   0-1024
    static constexpr UINT32 kMaxSlots = 64;               // 内部触点槽位上限 (pointerId 池)

    InputInjector();
    ~InputInjector();

    InputInjector(const InputInjector&) = delete;
    InputInjector& operator=(const InputInjector&) = delete;

    // 初始化指定后端。触摸/笔创建失败会自动降级到 Mouse 并返回 Ok,
    // 可用 Backend() 查看实际生效的后端; targetRect 非法则返回 InvalidArgument。
    InjectStatus Initialize(const InjectorConfig& config);
    InjectStatus Initialize(InjectorBackend preferred, const InjectorConfig& config);

    // 释放后端资源 (DestroySyntheticPointerDevice 等)。
    // 注: 触摸注入上下文是进程级的, 没有对应的反初始化 API。
    void Shutdown();

    bool IsInitialized() const { return m_backend != InjectorBackend::None; }
    InjectorBackend Backend() const { return m_backend; }

    // 显示器矩形变化 (分辨率/位置变化、显示器切换) 时更新映射
    bool UpdateTargetRect(const RECT& targetRect);

    // ---- 事件注入 ----
    // 多点触摸。actionIndex 决定 POINTER_DOWN / POINTER_UP 时哪个触点发生状态变化。
    InjectStatus InjectTouch(const protocol::TouchEvent& ev);

    // 手写笔。压感 / 倾斜 / 旋转 / 按键全量映射。
    InjectStatus InjectStylus(const protocol::StylusEvent& ev);

    // 滚轮。hScroll / vScroll 以 "行" 为单位 (可带小数), 内部按 WHEEL_DELTA=120 换算。
    InjectStatus InjectScroll(const protocol::ScrollEvent& ev);

    // 取消所有活动触点 (收到 TOUCH_CANCEL / 断线时调用), 保证不留悬挂触点
    InjectStatus CancelAllTouches();

    // 手动降级到鼠标后端
    InjectStatus EnableMouseFallback();

    DWORD LastError() const { return m_lastError; }

private:
    InjectStatus InitTouch(const InjectorConfig& config);
    InjectStatus InitPen(const InjectorConfig& config);

    // 触摸事件主逻辑 (按 action 分派), 与后端无关之外的公共校验
    InjectStatus InjectTouchEvent(const protocol::TouchEvent& ev);

    // 带 ERROR_NOT_READY 重试的 InjectTouchInput 调用
    InjectStatus PushTouchFrame(const POINTER_TOUCH_INFO* frame, UINT32 count);

    // 手写笔实际注入
    InjectStatus InjectPenEvent(const protocol::StylusEvent& ev);

    // 鼠标降级路径
    InjectStatus InjectMouseFromTouch(const protocol::TouchEvent& ev);
    InjectStatus InjectMouseFromStylus(const protocol::StylusEvent& ev);
    InjectStatus MouseMoveTo(const POINT& pt);
    InjectStatus MouseButton(bool down);
    InjectStatus SendMouseInputs(INPUT* inputs, UINT count);

    // ---- 触点 ID -> 槽位映射 ----
    // Android 触点 id 是任意 u32; Windows pointerId 必须落在 0..maxCount-1 且在触点生命周期内稳定。
    // 故维护映射表: 同一 id 在 UP 之前始终复用同一槽位 (槽位下标即 pointerId)。
    int  FindSlot(uint32_t contactId) const;
    int  AllocSlot(uint32_t contactId);
    void ReleaseSlot(int slot);
    void ResetSlots();

private:
    InjectorConfig   m_config;
    CoordinateMapper m_mapper;
    InjectorBackend  m_backend = InjectorBackend::None;

    // 手写笔合成指针设备句柄 (Windows 10 1809+)
    // 合成笔设备句柄: 仅在工具链支持合成指针 API 时存在真实类型,
    // 否则用 void* 占位 (该路径下 InitPen 直接返回 Unsupported, 不会用到)
#if USS_INPUT_HAS_SYNTHETIC_POINTER
    HSYNTHETICPOINTERDEVICE m_penDevice = nullptr;
#else
    void* m_penDevice = nullptr;
#endif

    // ---- 触点状态表 (槽位下标 == Windows pointerId) ----
    struct ContactSlot {
        bool     active = false;
        uint32_t contactId = 0;   // 协议侧触点 id
        POINT    pixel{};         // 最近一次成功注入的像素坐标 (UP 帧必须复用)
        RECT     contactRect{};   // rcContact 触点面积
        UINT32   pressure = 512;  // 0-1024, 默认 512
    };
    ContactSlot m_slots[kMaxSlots]{};
    uint32_t    m_activeContactCount = 0;

    // ---- 手写笔状态 ----
    POINT m_penLastPixel{};
    bool  m_penHasLastPixel = false;
    bool  m_penInContact = false;

    // ---- 鼠标降级状态 ----
    bool  m_mouseButtonDown = false;

    DWORD m_lastError = 0;
};

} // namespace input
} // namespace uss
