/**
 * USB Second Screen - 输入注入模块实现
 *
 * ============================================================================
 * 关键参数核实记录 (全部来自 Microsoft Learn 官方文档, 抓取日期 2026-11)
 * ============================================================================
 *
 * 【1】POINTER_INFO.pressure —— 该结构体**没有** pressure 字段
 *     https://learn.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-pointer_info
 *     成员: pointerType / pointerId / frameId / pointerFlags / sourceDevice / hwndTarget /
 *           ptPixelLocation / ptHimetricLocation / ptPixelLocationRaw / ptHimetricLocationRaw /
 *           dwTime / historyCount / InputData / dwKeyStates / PerformanceCount / ButtonChangeType
 *
 * 【2】触摸压感在 POINTER_TOUCH_INFO.pressure, 范围 0-1024, 默认 512
 *     https://learn.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-pointer_touch_info
 *     原文: "A pen pressure normalized to a range between 0 and 1024. The default is 512."
 *     -> 协议 float 0.0-1.0 必须 * 1024 转成 UINT32
 *
 * 【3】手写笔压感在 POINTER_PEN_INFO.pressure, 同样 0-1024, 默认 0
 *     https://learn.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-pointer_pen_info
 *     原文: "A pen pressure normalized to a range between 0 and 1024. The default is 0
 *            if the device does not report pressure."
 *     -> 同样是 * 1024, **不是** 0-65535
 *     POINTER_PEN_INFO: pressure / rotation (0-359) / tiltX, tiltY (-90..+90) / penFlags / penMask
 *
 * 【4】InjectSyntheticPointerInput 最低 Windows 10 version 1809, 头文件 winuser.h, 库 User32.lib
 *     https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-injectsyntheticpointerinput
 *     Requirements -> Minimum supported client: Windows 10, version 1809 [desktop apps only]
 *     同页: "The ptPixelLocation for each POINTER_TYPE_INFO is specified relative to
 *            top left of the virtual screen" —— 注意是相对虚拟屏幕左上角, 而非桌面绝对坐标!
 *
 * 【5】CreateSyntheticPointerDevice(PT_TOUCH|PT_PEN, maxCount, POINTER_FEEDBACK_MODE)
 *     https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-createsyntheticpointerdevice
 *     PT_PEN 时 maxCount 必须为 1; 同页 Requirements 同为 Windows 10 1809
 *
 * 【6】InjectTouchInput 状态机与 ERROR_NOT_READY
 *     https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-injecttouchinput
 *     - pointerFlags: INRANGE|INCONTACT|DOWN  按下
 *                     INRANGE|INCONTACT|UPDATE 移动
 *                     INRANGE|UP              抬起并转 hover
 *                     UP                      触摸结束
 *     - "When POINTER_FLAG_UP is set, ptPixelLocation ... should be the same as the value of
 *        the previous touch injection frame with POINTER_FLAG_UPDATE. Otherwise, the injection
 *        fails with ERROR_INVALID_PARAMETER and all active injection contacts are cancelled."
 *     - "If the calls are less than 0.1 millisecond apart, the API may return an error
 *        (ERROR_NOT_READY) ... the injection application needs to retry the same frame again"
 *
 * 【7】InitializeTouchInjection(maxCount, dwMode)
 *     https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-initializetouchinjection
 *     maxCount: 1..MAX_TOUCH_COUNT(256); dwMode: TOUCH_FEEDBACK_DEFAULT(0x1)
 *
 * 【8】SendInput 绝对坐标
 *     https://learn.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-mouseinput
 *     "If MOUSEEVENTF_ABSOLUTE value is specified, dx and dy contain normalized absolute
 *      coordinates between 0 and 65,535. ... In a multimonitor system, the coordinates map
 *      to the primary monitor. If MOUSEEVENTF_VIRTUALDESK is specified, the coordinates map
 *      to the entire virtual desktop."
 *     -> 必须 0-65535 归一化, 且多显示器必须叠加 MOUSEEVENTF_VIRTUALDESK(0x4000)
 *
 * 【9】MOUSEEVENTF_WHEEL/HWHEEL 的 mouseData 单位为 WHEEL_DELTA = 120
 *     https://learn.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-mouseinput
 *
 * 本机 (Windows Kits\10) 仅有 UnionMetadata, 无 Include/um/winuser.h, 故未能以头文件复核,
 * 以上结论全部依据上述 learn.microsoft.com 官方文档页面。
 * ============================================================================
 */

#include "input_injector.h"

#include <cmath>
#include <cstring>

namespace uss {
namespace input {

// ==================== 内部工具 ====================

namespace {

// 归一化浮点 -> 目标区间整数, 自动钳制
inline float ClampFloat(float v, float lo, float hi) {
    if (!(v == v)) return lo;   // NaN -> lo
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

// 归一化 0.0-1.0 压感 -> Win32 0-1024
// 依据: POINTER_TOUCH_INFO.pressure / POINTER_PEN_INFO.pressure 官方范围 0-1024 (默认 512 / 0)
inline UINT32 PressureToWin32(float normPressure) {
    const float clamped = ClampFloat(normPressure, 0.0f, 1.0f);
    return static_cast<UINT32>(lroundf(clamped * 1024.0f));
}

// 微秒级休眠 (Sleep 最小粒度 1ms, 不足以跨过 0.1ms 的 ERROR_NOT_READY 窗口)
inline void SleepMicros(DWORD us) {
    if (us == 0) return;
    LARGE_INTEGER freq, start, now;
    ::QueryPerformanceFrequency(&freq);
    ::QueryPerformanceCounter(&start);
    const LONGLONG target = (freq.QuadPart * static_cast<LONGLONG>(us)) / 1000000LL;
    do {
        ::QueryPerformanceCounter(&now);
        if (now.QuadPart - start.QuadPart >= target) break;
        ::SwitchToThread();
    } while (true);
}

// 角度 (可带小数) -> 0-359 的 UINT32 (POINTER_PEN_INFO.rotation; POINTER_TOUCH_INFO.orientation)
inline UINT32 AngleToWin32(float deg) {
    if (!(deg == deg)) return 0;
    float m = fmodf(deg, 360.0f);
    if (m < 0.0f) m += 360.0f;
    long v = lroundf(m);
    if (v < 0) v = 0;
    if (v > 359) v = 359;
    return static_cast<UINT32>(v);
}

// 倾斜角 -> -90..+90 (POINTER_PEN_INFO.tiltX / tiltY)
inline INT32 TiltToWin32(float deg) {
    const float c = ClampFloat(deg, -90.0f, 90.0f);
    return static_cast<INT32>(lroundf(c));
}

// 触摸触点面积: 以 pixel 为中心的正方形 RECT。
// A2 修复: 钳制到虚拟桌面范围。屏幕边缘/四角的触点矩形原样生成会越出桌面,
// InjectTouchInput 可能因 rcContact 越界拒绝整帧 (ERROR_INVALID_PARAMETER),
// 表现为滚动条/任务栏/四角触摸"失灵"。
inline RECT MakeContactRect(POINT center, int halfSize) {
    RECT rc;
    rc.left   = center.x - halfSize;
    rc.top    = center.y - halfSize;
    rc.right  = center.x + halfSize;
    rc.bottom = center.y + halfSize;

    const int vsLeft = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vsTop  = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vsW    = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vsH    = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vsW > 0 && vsH > 0) {
        if (rc.left   < vsLeft)       rc.left   = vsLeft;
        if (rc.top    < vsTop)        rc.top    = vsTop;
        if (rc.right  > vsLeft + vsW) rc.right  = vsLeft + vsW;
        if (rc.bottom > vsTop + vsH)  rc.bottom = vsTop + vsH;
    }
    return rc;
}

// 像素坐标 -> MOUSEEVENTF_ABSOLUTE 所需的 0..65535 归一化值。
// 依据 MOUSEINPUT 文档: 绝对坐标是 "normalized absolute coordinates between 0 and 65,535",
// 且多显示器必须叠加 MOUSEEVENTF_VIRTUALDESK 才会映射到整个虚拟桌面 (否则只映射主显示器)。
// 故此处按 "整个虚拟桌面" 的范围线性换算。
inline LONG AbsoluteAxisFrom(int value, int origin, int extent) {
    if (extent <= 1) return 0;
    long long rel = static_cast<long long>(value - origin) * 65535LL /
                    static_cast<long long>(extent - 1);
    if (rel < 0) rel = 0;
    if (rel > 65535) rel = 65535;
    return static_cast<LONG>(rel);
}

// 填充一个 "绝对定位移动" 的 INPUT (MOUSEEVENTF_MOVE|ABSOLUTE|VIRTUALDESK)
inline void FillAbsoluteMove(INPUT& in, POINT pt) {
    const int vsLeft = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vsTop  = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vsW    = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vsH    = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);

    in.type = INPUT_MOUSE;
    in.mi.dx = AbsoluteAxisFrom(pt.x, vsLeft, vsW);
    in.mi.dy = AbsoluteAxisFrom(pt.y, vsTop, vsH);
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    in.mi.mouseData = 0;
    in.mi.time = 0;
    in.mi.dwExtraInfo = 0;
}

// 进程级触摸注入是否已初始化成功
// InitializeTouchInjection 是进程级配置, 重复调用可能改变 maxCount, 故只成功执行一次。
bool g_touchInjectionReady = false;

} // namespace

const char* BackendName(InjectorBackend b) {
    switch (b) {
        case InjectorBackend::Touch: return "Touch";
        case InjectorBackend::Pen:   return "Pen";
        case InjectorBackend::Mouse: return "Mouse";
        default:                     return "None";
    }
}

// ==================== CoordinateMapper ====================

bool CoordinateMapper::SetTargetRect(const RECT& targetRect) {
    if (targetRect.right <= targetRect.left || targetRect.bottom <= targetRect.top) {
        m_valid = false;
        return false;
    }
    m_rect = targetRect;
    m_valid = true;
    return true;
}

POINT CoordinateMapper::ToPixel(float normX, float normY) const {
    POINT pt{ m_rect.left, m_rect.top };
    if (!m_valid) return pt;

    const float nx = ClampFloat(normX, 0.0f, 1.0f);
    const float ny = ClampFloat(normY, 0.0f, 1.0f);

    const int width  = m_rect.right - m_rect.left;
    const int height = m_rect.bottom - m_rect.top;

    // 归一化 -> [0, width-1] / [0, height-1]; 再叠加多显示器偏移 (left/top)
    int px = m_rect.left + static_cast<int>(lroundf(nx * static_cast<float>(width - 1)));
    int py = m_rect.top  + static_cast<int>(lroundf(ny * static_cast<float>(height - 1)));

    // 双重保险: 钳制在目标显示器内, 保证 InjectTouchInput 的 "坐标必须在桌面范围内" 约束
    if (px < m_rect.left)         px = m_rect.left;
    if (px > m_rect.right - 1)    px = m_rect.right - 1;
    if (py < m_rect.top)          py = m_rect.top;
    if (py > m_rect.bottom - 1)   py = m_rect.bottom - 1;

    pt.x = px;
    pt.y = py;
    return pt;
}

void CoordinateMapper::ToAbsolute65535(float normX, float normY, LONG& outX, LONG& outY) const {
    // 先得到虚拟桌面上的绝对像素, 再把 "整个虚拟桌面" 线性映射到 0..65535。
    // 依据 MOUSEINPUT 文档: MOUSEEVENTF_ABSOLUTE 用 0..65535 归一化值,
    // 且只有叠加 MOUSEEVENTF_VIRTUALDESK 时才映射到整个虚拟桌面 (否则只映射主显示器)。
    const POINT px = ToPixel(normX, normY);

    const int vsLeft = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vsTop  = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vsW    = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vsH    = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);

    auto normAxis = [](int value, int origin, int extent) -> LONG {
        if (extent <= 1) return 0;
        long long rel = static_cast<long long>(value - origin) * 65535LL /
                        static_cast<long long>(extent - 1);
        if (rel < 0) rel = 0;
        if (rel > 65535) rel = 65535;
        return static_cast<LONG>(rel);
    };

    outX = normAxis(px.x, vsLeft, vsW);
    outY = normAxis(px.y, vsTop, vsH);
}

int CoordinateMapper::ScaleLength(float normLength) const {
    if (!m_valid) return 0;
    const float n = ClampFloat(normLength, 0.0f, 1.0f);
    const int width  = m_rect.right - m_rect.left;
    const int height = m_rect.bottom - m_rect.top;
    const int base = (width < height) ? width : height;   // 用较短边做基准
    return static_cast<int>(lroundf(n * static_cast<float>(base)));
}

// ==================== InputInjector: 生命周期 ====================

InputInjector::InputInjector() = default;

InputInjector::~InputInjector() {
    Shutdown();
}

InjectStatus InputInjector::Initialize(const InjectorConfig& config) {
    InjectorBackend preferred = InjectorBackend::Touch;
    if (!config.enableTouch) {
        preferred = config.enablePen ? InjectorBackend::Pen : InjectorBackend::Mouse;
    }
    return Initialize(preferred, config);
}

InjectStatus InputInjector::Initialize(InjectorBackend preferred, const InjectorConfig& config) {
    Shutdown();

    m_config = config;
    m_lastError = 0;

    // 目标显示器矩形必须合法
    if (!m_mapper.SetTargetRect(config.targetRect)) {
        m_backend = InjectorBackend::None;
        return InjectStatus{ InjectResult::InvalidArgument, 0 };
    }

    // 触点数收敛到 [1, kMaxSlots] 且不超过 MAX_TOUCH_COUNT(256)
    if (m_config.maxTouchPoints == 0) {
        m_config.maxTouchPoints = protocol::MAX_TOUCH_POINTS;
    }
    if (m_config.maxTouchPoints > kMaxSlots) {
        m_config.maxTouchPoints = static_cast<uint32_t>(kMaxSlots);
    }
    if (m_config.notReadyMaxRetries < 0) m_config.notReadyMaxRetries = 0;

    // 按优先级尝试
    if (preferred == InjectorBackend::Touch) {
        const InjectStatus st = InitTouch(m_config);
        if (st.Ok()) return st;
        // 触摸不可用 -> 尝试笔, 再不行降级鼠标
        if (m_config.enablePen) {
            const InjectStatus stPen = InitPen(m_config);
            if (stPen.Ok()) return stPen;
        }
        const InjectStatus stMouse = EnableMouseFallback();
        // 降级成功仍返回 Ok, 由 Backend() 告知调用方实际后端
        if (stMouse.Ok()) return stMouse;
        return st;   // 连鼠标都失败 (理论上不会发生)
    }

    if (preferred == InjectorBackend::Pen) {
        const InjectStatus st = InitPen(m_config);
        if (st.Ok()) return st;
        return EnableMouseFallback();
    }

    return EnableMouseFallback();
}

InjectStatus InputInjector::InitTouch(const InjectorConfig& config) {
    // 依据: InitializeTouchInjection(maxCount, dwMode)
    //   maxCount 必须 > 0 且 <= MAX_TOUCH_COUNT(256)
    //   dwMode 必须是 TOUCH_FEEDBACK_DEFAULT(0x1) / TOUCH_FEEDBACK_INDIRECT(0x2) / TOUCH_FEEDBACK_NONE(0x3)
    if (!g_touchInjectionReady) {
        UINT32 maxCount = config.maxTouchPoints;
        if (maxCount == 0) maxCount = 1;
        if (maxCount > 256) maxCount = 256;

        ::SetLastError(0);
        if (!::InitializeTouchInjection(maxCount, config.touchFeedbackMode)) {
            m_lastError = ::GetLastError();
            return InjectStatus{ InjectResult::ApiFailure, m_lastError };
        }
        g_touchInjectionReady = true;
    }

    m_backend = InjectorBackend::Touch;
    ResetSlots();
    return InjectStatus{ InjectResult::Ok, 0 };
}

InjectStatus InputInjector::InitPen(const InjectorConfig& config) {
#if !USS_INPUT_HAS_SYNTHETIC_POINTER
    // 当前工具链的 winuser.h 没有合成指针 API (旧版 MinGW 等):
    // 手写笔后端不可用, 返回 Unsupported, 由上层降级到触摸或鼠标。
    (void)config;
    return InjectStatus{ InjectResult::Unsupported, ERROR_CALL_NOT_IMPLEMENTED };
#else
    // 依据: CreateSyntheticPointerDevice(pointerType, maxCount, mode)
    //   指针类型必须 PT_TOUCH 或 PT_PEN; PT_PEN 时 maxCount 必须为 1。
    //   最低 Windows 10 version 1809, 头文件 winuser.h, 库 User32.lib。
    ::SetLastError(0);
    POINTER_FEEDBACK_MODE mode = static_cast<POINTER_FEEDBACK_MODE>(config.penFeedbackMode);
    m_penDevice = ::CreateSyntheticPointerDevice(PT_PEN, 1, mode);
    if (m_penDevice == nullptr) {
        m_lastError = ::GetLastError();
        return InjectStatus{ InjectResult::ApiFailure, m_lastError };
    }

    m_backend = InjectorBackend::Pen;
    m_penHasLastPixel = false;
    m_penInContact = false;
    return InjectStatus{ InjectResult::Ok, 0 };
#endif
}

InjectStatus InputInjector::EnableMouseFallback() {
    // SendInput 不需要任何初始化, 任意 Windows 版本可用
    m_backend = InjectorBackend::Mouse;
    m_mouseButtonDown = false;
    return InjectStatus{ InjectResult::Ok, 0 };
}

void InputInjector::Shutdown() {
    // 尽量干净地抬起: 先取消触摸, 再释放笔设备
    if (m_backend == InjectorBackend::Touch) {
        CancelAllTouches();
    }
    if (m_mouseButtonDown) {
        MouseButton(false);
        m_mouseButtonDown = false;
    }
    if (m_penInContact) {
        protocol::StylusEvent ev{};
        ev.action = static_cast<uint8_t>(protocol::StylusAction::UP);
        ev.x = 0.0f; ev.y = 0.0f;
        InjectPenEvent(ev);
        m_penInContact = false;
    }

    if (m_penDevice != nullptr) {
#if USS_INPUT_HAS_SYNTHETIC_POINTER
        // 依据: DestroySyntheticPointerDevice(device), 返回 VOID
        ::DestroySyntheticPointerDevice(m_penDevice);
#endif
        m_penDevice = nullptr;
    }

    ResetSlots();
    m_backend = InjectorBackend::None;
}

bool InputInjector::UpdateTargetRect(const RECT& targetRect) {
    return m_mapper.SetTargetRect(targetRect);
}

// ==================== 触点槽位管理 ====================
// Android 触点 id 是任意 uint32; Windows pointerId 必须落在 0..maxCount-1 且在触点生命周期内稳定。
// 因此维护 "协议 id -> 槽位" 映射, 槽位下标直接作为 pointerId。

int InputInjector::FindSlot(uint32_t contactId) const {
    for (UINT32 i = 0; i < m_config.maxTouchPoints && i < kMaxSlots; ++i) {
        if (m_slots[i].active && m_slots[i].contactId == contactId) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int InputInjector::AllocSlot(uint32_t contactId) {
    for (UINT32 i = 0; i < m_config.maxTouchPoints && i < kMaxSlots; ++i) {
        if (!m_slots[i].active) {
            m_slots[i] = ContactSlot{};
            m_slots[i].active = true;
            m_slots[i].contactId = contactId;
            m_slots[i].pressure = 512;   // POINTER_TOUCH_INFO.pressure 默认 512
            ++m_activeContactCount;
            return static_cast<int>(i);
        }
    }
    return -1;   // 槽位耗尽
}

void InputInjector::ReleaseSlot(int slot) {
    if (slot < 0 || slot >= static_cast<int>(kMaxSlots)) return;
    if (m_slots[slot].active) {
        m_slots[slot].active = false;
        m_slots[slot].contactId = 0;
        if (m_activeContactCount > 0) --m_activeContactCount;
    }
}

void InputInjector::ResetSlots() {
    for (UINT32 i = 0; i < kMaxSlots; ++i) {
        m_slots[i] = ContactSlot{};
    }
    m_activeContactCount = 0;
}

// ==================== 触摸注入 ====================

InjectStatus InputInjector::PushTouchFrame(const POINTER_TOUCH_INFO* frame, UINT32 count) {
    // 【时间戳策略】本实现**不设置** POINTER_INFO.dwTime 与 PerformanceCount (保持 0)。
    // 依据 InjectTouchInput / POINTER_INFO 文档:
    //   - "If both dwTime and PerformanceCount are specified ... ERROR_INVALID_PARAMETER is returned."
    //     （两者同时设置会直接失败，必须二选一或都不设）
    //   - "If neither dwTime and PerformanceCount are specified, InjectTouchInput allocates the
    //      timestamp based on the timing of the call."
    //   - 同样地，此时若两次调用间隔 < 0.1ms 会返回 ERROR_NOT_READY，
    //     "the injection application needs to retry the same frame again for injection to succeed."
    // 故这里采用 "让系统自动分配时间戳 + 对 ERROR_NOT_READY 重试同一帧" 的策略，
    // 既避免自定义时间戳带来的额外约束，又满足官方对 ERROR_NOT_READY 的处理要求。
    const int maxRetries = m_config.notReadyMaxRetries;
    for (int attempt = 0; attempt <= maxRetries; ++attempt) {
        ::SetLastError(0);
        if (::InjectTouchInput(count, frame)) {
            m_lastError = 0;
            return InjectStatus{ InjectResult::Ok, 0 };
        }

        const DWORD err = ::GetLastError();
        m_lastError = err;

        if (err == ERROR_NOT_READY) {
            if (attempt < maxRetries) {
                // 等待略超 0.1ms 后重试同一帧
                SleepMicros(m_config.notReadyRetrySleepUs);
                continue;
            }
            return InjectStatus{ InjectResult::NotReady, err };
        }
        return InjectStatus{ InjectResult::ApiFailure, err };
    }
    return InjectStatus{ InjectResult::NotReady, ERROR_NOT_READY };
}

InjectStatus InputInjector::InjectTouch(const protocol::TouchEvent& ev) {
    if (!IsInitialized()) {
        return InjectStatus{ InjectResult::NotInitialized, 0 };
    }
    switch (m_backend) {
        case InjectorBackend::Touch:
            return InjectTouchEvent(ev);
        case InjectorBackend::Pen:
        case InjectorBackend::Mouse:
            // 触摸后端不可用时的降级路径
            return InjectMouseFromTouch(ev);
        default:
            return InjectStatus{ InjectResult::NotInitialized, 0 };
    }
}

InjectStatus InputInjector::InjectTouchEvent(const protocol::TouchEvent& ev) {
    using protocol::TouchAction;

    const uint8_t action = ev.action;
    uint32_t count = ev.pointerCount;

    // ---- 参数校验 ----
    if (count > protocol::MAX_TOUCH_POINTS) {
        return InjectStatus{ InjectResult::InvalidArgument, 0 };
    }
    if (count > m_config.maxTouchPoints) {
        count = m_config.maxTouchPoints;   // 超出后端能力, 截断
    }

    const bool actDown   = (action == static_cast<uint8_t>(TouchAction::DOWN));
    const bool actUp     = (action == static_cast<uint8_t>(TouchAction::UP));
    const bool actMove   = (action == static_cast<uint8_t>(TouchAction::MOVE));
    const bool actCancel = (action == static_cast<uint8_t>(TouchAction::CANCEL));
    const bool actPDown  = (action == static_cast<uint8_t>(TouchAction::POINTER_DOWN));
    const bool actPUp    = (action == static_cast<uint8_t>(TouchAction::POINTER_UP));

    if (!actDown && !actUp && !actMove && !actCancel && !actPDown && !actPUp) {
        return InjectStatus{ InjectResult::InvalidArgument, 0 };
    }

    // 0 触点的 UP / CANCEL 视为 "全部抬起"
    if (count == 0) {
        if (actUp || actCancel) return CancelAllTouches();
        return InjectStatus{ InjectResult::InvalidArgument, 0 };
    }

    // POINTER_DOWN / POINTER_UP 必须给出合法的 actionIndex
    // —— actionIndex 决定本帧哪个触点发生 DOWN/UP 状态变化
    if ((actPDown || actPUp) && ev.actionIndex >= count) {
        return InjectStatus{ InjectResult::InvalidArgument, 0 };
    }

    // ---- 逐触点判定本帧状态并更新槽位 ----
    POINTER_TOUCH_INFO frame[protocol::MAX_TOUCH_POINTS]{};
    int  slotOf[protocol::MAX_TOUCH_POINTS];
    bool willRelease[protocol::MAX_TOUCH_POINTS];

    for (uint32_t i = 0; i < protocol::MAX_TOUCH_POINTS; ++i) {
        slotOf[i] = -1;
        willRelease[i] = false;
    }

    for (uint32_t i = 0; i < count; ++i) {
        const protocol::TouchContact& c = ev.contacts[i];

        // 本触点是否在本帧抬起
        const bool isUp = actUp || actCancel ||
                          (actPUp && i == static_cast<uint32_t>(ev.actionIndex));
        // 本触点是否本帧按下 (DOWN / POINTER_DOWN 指定的索引)
        const bool isDownIntent = actDown ||
                          (actPDown && i == static_cast<uint32_t>(ev.actionIndex));

        POINTER_TOUCH_INFO& ti = frame[i];
        ti.pointerInfo.pointerType = PT_TOUCH;   // 明确指定触摸指针类型

        if (isUp) {
            const int slot = FindSlot(c.id);
            if (slot < 0) {
                // 未知触点抬起: 忽略 (避免向系统上报不存在的 pointerId)
                slotOf[i] = -1;
                continue;
            }
            ti.pointerInfo.pointerId = static_cast<UINT32>(slot);
            // 关键: UP 帧的 ptPixelLocation 必须与上一帧 UPDATE 完全一致,
            // 否则 InjectTouchInput 返回 ERROR_INVALID_PARAMETER 并取消所有活动触点。
            ti.pointerInfo.ptPixelLocation      = m_slots[slot].pixel;
            ti.pointerInfo.ptPixelLocationRaw   = m_slots[slot].pixel;
            ti.pointerInfo.pointerFlags = actCancel
                ? (POINTER_FLAG_UP | POINTER_FLAG_CANCELED)
                : (POINTER_FLAG_UP | POINTER_FLAG_INRANGE);

            ti.touchFlags = TOUCH_FLAG_NONE;
            ti.touchMask  = TOUCH_MASK_CONTACTAREA | TOUCH_MASK_PRESSURE;
            ti.rcContact    = m_slots[slot].contactRect;
            ti.rcContactRaw = m_slots[slot].contactRect;
            ti.pressure     = m_slots[slot].pressure;

            slotOf[i] = slot;
            willRelease[i] = true;
            continue;
        }

        // ---- 非抬起: 按下或移动 ----
        int slot = FindSlot(c.id);
        const bool wasActive = (slot >= 0);
        if (slot < 0) {
            slot = AllocSlot(c.id);
            if (slot < 0) {
                return InjectStatus{ InjectResult::InvalidArgument, 0 };  // 触点数超出后端上限
            }
        }

        const POINT px = m_mapper.ToPixel(c.x, c.y);
        int half = m_mapper.ScaleLength(c.size) / 2;
        if (half < 1) half = 1;   // 至少 1 像素, 否则 rcContact 退化

        UINT32 pressure = PressureToWin32(c.pressure);
        // 按下/移动中的触点, 若协议给 0 压感 (部分 Android 设备不报压感),
        // 用官方默认值 512, 避免触摸被系统当作无效输入。
        if (pressure == 0) pressure = 512;

        // 更新槽位缓存 (UP 帧要复用这些值)
        m_slots[slot].pixel       = px;
        m_slots[slot].contactRect = MakeContactRect(px, half);
        m_slots[slot].pressure    = pressure;

        ti.pointerInfo.pointerId = static_cast<UINT32>(slot);
        ti.pointerInfo.ptPixelLocation    = px;
        ti.pointerInfo.ptPixelLocationRaw = px;

        if (!wasActive) {
            // 新触点必须走 INRANGE|INCONTACT|DOWN; NEW 表示指针首次出现
            ti.pointerInfo.pointerFlags =
                POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT |
                POINTER_FLAG_DOWN | POINTER_FLAG_NEW | POINTER_FLAG_FIRSTBUTTON;
        } else if (isDownIntent) {
            // POINTER_DOWN 指定的触点已存在 (状态不同步): 用 UPDATE 自愈, 避免重复 DOWN 报错
            ti.pointerInfo.pointerFlags =
                POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_UPDATE;
        } else {
            ti.pointerInfo.pointerFlags =
                POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_UPDATE;
        }

        ti.touchFlags = TOUCH_FLAG_NONE;
        // 设置 TOUCH_MASK_PRESSURE 才会让 pressure 生效;
        // 设置 TOUCH_MASK_CONTACTAREA 才会让 rcContact 生效。
        ti.touchMask   = TOUCH_MASK_CONTACTAREA | TOUCH_MASK_PRESSURE;
        ti.rcContact    = m_slots[slot].contactRect;
        ti.rcContactRaw = m_slots[slot].contactRect;
        ti.pressure     = pressure;
        ti.orientation  = 0;   // TouchContact 无方向信息; 不置 TOUCH_MASK_ORIENTATION

        slotOf[i] = slot;
    }

    // 统计有效条目 (并压缩数组, 保证 count 与实际条目一致)
    UINT32 valid = 0;
    POINTER_TOUCH_INFO packed[protocol::MAX_TOUCH_POINTS]{};
    int  packedSlot[protocol::MAX_TOUCH_POINTS];
    bool packedRelease[protocol::MAX_TOUCH_POINTS];
    for (uint32_t i = 0; i < count; ++i) {
        if (slotOf[i] < 0) continue;
        packed[valid]         = frame[i];
        packedSlot[valid]     = slotOf[i];
        packedRelease[valid]  = willRelease[i];
        ++valid;
    }

    if (valid == 0) {
        // 全部是无对应槽位的抬起事件, 无事可做
        return InjectStatus{ InjectResult::Ok, 0 };
    }

    const InjectStatus st = PushTouchFrame(packed, valid);
    if (!st.Ok()) {
        // 注入失败时不改变槽位状态, 等待下一帧重试/自愈
        return st;
    }

    // 注入成功后才释放抬起触点的槽位
    for (UINT32 i = 0; i < valid; ++i) {
        if (packedRelease[i]) {
            ReleaseSlot(packedSlot[i]);
        }
    }
    return st;
}

InjectStatus InputInjector::CancelAllTouches() {
    if (m_activeContactCount == 0) {
        return InjectStatus{ InjectResult::Ok, 0 };
    }
    if (m_backend == InjectorBackend::Touch) {
        POINTER_TOUCH_INFO frame[64]{};
        UINT32 n = 0;
        for (UINT32 i = 0; i < m_config.maxTouchPoints && i < kMaxSlots; ++i) {
            if (!m_slots[i].active) continue;
            POINTER_TOUCH_INFO& ti = frame[n];
            ti.pointerInfo.pointerType = PT_TOUCH;
            ti.pointerInfo.pointerId   = i;                       // pointerId == 槽位下标
            ti.pointerInfo.ptPixelLocation    = m_slots[i].pixel; // UP 帧必须沿用上次坐标
            ti.pointerInfo.ptPixelLocationRaw = m_slots[i].pixel;
            ti.pointerInfo.pointerFlags = POINTER_FLAG_UP | POINTER_FLAG_CANCELED;
            ti.touchFlags = TOUCH_FLAG_NONE;
            ti.touchMask  = TOUCH_MASK_CONTACTAREA | TOUCH_MASK_PRESSURE;
            ti.rcContact    = m_slots[i].contactRect;
            ti.rcContactRaw = m_slots[i].contactRect;
            ti.pressure     = m_slots[i].pressure;
            ++n;
        }
        if (n > 0) {
            const InjectStatus st = PushTouchFrame(frame, n);
            if (!st.Ok()) return st;
        }
    }
    ResetSlots();
    return InjectStatus{ InjectResult::Ok, 0 };
}

// ==================== 手写笔注入 ====================

InjectStatus InputInjector::InjectStylus(const protocol::StylusEvent& ev) {
    if (!IsInitialized()) {
        return InjectStatus{ InjectResult::NotInitialized, 0 };
    }
    if (m_backend == InjectorBackend::Pen) {
        return InjectPenEvent(ev);
    }
    // 笔后端不可用 -> 鼠标降级 (单指/单笔)
    return InjectMouseFromStylus(ev);
}

InjectStatus InputInjector::InjectPenEvent(const protocol::StylusEvent& ev) {
#if !USS_INPUT_HAS_SYNTHETIC_POINTER
    // 工具链缺少合成指针 API: 手写笔注入不可用, 上层会降级到鼠标
    (void)ev;
    return InjectStatus{ InjectResult::Unsupported, ERROR_CALL_NOT_IMPLEMENTED };
#else
    using protocol::StylusAction;

    if (m_penDevice == nullptr) {
        return InjectStatus{ InjectResult::NotInitialized, 0 };
    }

    const uint8_t action = ev.action;
    const bool isDown   = (action == static_cast<uint8_t>(StylusAction::DOWN));
    const bool isUp     = (action == static_cast<uint8_t>(StylusAction::UP));
    const bool isMove   = (action == static_cast<uint8_t>(StylusAction::MOVE));
    const bool isHover  = (action == static_cast<uint8_t>(StylusAction::HOVER));
    const bool isCancel = (action == static_cast<uint8_t>(StylusAction::CANCEL));

    if (!isDown && !isUp && !isMove && !isHover && !isCancel) {
        return InjectStatus{ InjectResult::InvalidArgument, 0 };
    }

    // 坐标: InjectSyntheticPointerInput 的 ptPixelLocation 是
    // "relative to top left of the virtual screen" (官方文档原文),
    // 因此需减去虚拟屏幕原点 (InjectTouchInput 则用桌面绝对坐标, 两者不同)。
    POINT px = m_mapper.ToPixel(ev.x, ev.y);
    if (isUp || isCancel) {
        // 抬起沿用上一帧坐标, 保持轨迹连续
        if (m_penHasLastPixel) px = m_penLastPixel;
    }
    const int vsLeft = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vsTop  = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    POINT rel{ px.x - vsLeft, px.y - vsTop };

    // 笔按钮位: bit0=tip, bit1=eraser, bit2=barrel
    const bool tip     = (ev.buttons & 0x01) != 0;
    const bool eraser  = (ev.buttons & 0x02) != 0;
    const bool barrel  = (ev.buttons & 0x04) != 0;

    POINTER_TYPE_INFO typeInfo{};
    typeInfo.type = PT_PEN;

    POINTER_PEN_INFO& pen = typeInfo.penInfo;
    pen.pointerInfo.pointerType = PT_PEN;
    pen.pointerInfo.pointerId   = 0;   // PT_PEN 时 maxCount 必须为 1, 故 pointerId 只能是 0
    pen.pointerInfo.ptPixelLocation    = rel;
    pen.pointerInfo.ptPixelLocationRaw = rel;

    // ---- pointerFlags 状态机 ----
    // A2 修复: 先把目标状态算到局部变量, 注入成功后再提交 m_penInContact。
    // 原实现"先改状态后注入", 一旦 InjectSyntheticPointerInput 失败, 状态已变,
    // 下一帧会发出没有前序 DOWN 的 UPDATE 或重复 DOWN, 被 API 连续拒绝,
    // 笔输入失效直到重置 (与触摸路径"成功后才释放槽位"的正确写法对齐)。
    bool willBeInContact = m_penInContact;
    if (isDown || (isMove && m_penInContact) || (tip && !isUp && !isCancel && !isHover)) {
        pen.pointerInfo.pointerFlags =
            POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_FIRSTBUTTON;
        if (!m_penInContact) {
            pen.pointerInfo.pointerFlags |= (POINTER_FLAG_DOWN | POINTER_FLAG_NEW);
        } else {
            pen.pointerInfo.pointerFlags |= POINTER_FLAG_UPDATE;
        }
        willBeInContact = true;
    } else if (isUp || isCancel) {
        pen.pointerInfo.pointerFlags = isCancel
            ? (POINTER_FLAG_UP | POINTER_FLAG_CANCELED)
            : POINTER_FLAG_UP;
        willBeInContact = false;
    } else {
        // HOVER 或 无接触的 MOVE: 保持悬停
        pen.pointerInfo.pointerFlags = POINTER_FLAG_INRANGE | POINTER_FLAG_UPDATE;
        willBeInContact = false;
    }

    // 桶形按钮对应的次级按钮标志 (PEN 文档: 笔在接触状态下按桶形键时置 SECONDBUTTON)
    if (barrel) {
        pen.pointerInfo.pointerFlags |= POINTER_FLAG_SECONDBUTTON;
    }

    // ---- penFlags ----
    pen.penFlags = PEN_FLAG_NONE;
    if (barrel) pen.penFlags |= PEN_FLAG_BARREL;
    if (eraser) pen.penFlags |= (PEN_FLAG_ERASER | PEN_FLAG_INVERTED);

    // ---- penMask: 声明哪些可选字段有效 ----
    pen.penMask = PEN_MASK_PRESSURE | PEN_MASK_TILT_X | PEN_MASK_TILT_Y | PEN_MASK_ROTATION;

    // ---- 压感: 官方范围 0-1024 (不是 0-65535!) ----
    // 依据: POINTER_PEN_INFO.pressure "normalized to a range between 0 and 1024"
    pen.pressure = PressureToWin32(ev.pressure);

    // ---- 旋转 0-359 / 倾斜 -90..+90 ----
    pen.rotation = AngleToWin32(ev.orientation);
    pen.tiltX    = TiltToWin32(ev.tiltX);
    pen.tiltY    = TiltToWin32(ev.tiltY);

    // ---- 注入 ----
    // 依据: InjectSyntheticPointerInput(device, pointerInfo, count)
    //   最低 Windows 10 1809; PT_PEN 时 count 必须为 1。
    ::SetLastError(0);
    if (!::InjectSyntheticPointerInput(m_penDevice, &typeInfo, 1)) {
        m_lastError = ::GetLastError();
        // 注入失败: m_penInContact 保持原值 (A2), 下一帧按真实状态重新组织标志
        return InjectStatus{ InjectResult::ApiFailure, m_lastError };
    }

    // 注入成功后才提交状态 (A2)
    m_penInContact = willBeInContact;
    m_penLastPixel = px;
    m_penHasLastPixel = true;
    m_lastError = 0;
    return InjectStatus{ InjectResult::Ok, 0 };
#endif
}

// ==================== 鼠标降级 ====================

InjectStatus InputInjector::SendMouseInputs(INPUT* inputs, UINT count) {
    if (count == 0) return InjectStatus{ InjectResult::Ok, 0 };
    ::SetLastError(0);
    const UINT sent = ::SendInput(count, inputs, sizeof(INPUT));
    if (sent != count) {
        m_lastError = ::GetLastError();
        // SendInput 失败常见原因: UIPI 拦截 (目标进程完整性级别更高),
        // 注意此情况下返回值与 GetLastError 都可能不反映真实原因。
        return InjectStatus{ InjectResult::ApiFailure, m_lastError };
    }
    m_lastError = 0;
    return InjectStatus{ InjectResult::Ok, 0 };
}

InjectStatus InputInjector::MouseMoveTo(const POINT& pt) {
    INPUT in{};
    FillAbsoluteMove(in, pt);
    return SendMouseInputs(&in, 1);
}

InjectStatus InputInjector::MouseButton(bool down) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    in.mi.mouseData = 0;
    in.mi.time = 0;
    in.mi.dwExtraInfo = 0;
    const InjectStatus st = SendMouseInputs(&in, 1);
    // A2 修复: 注入成功后才提交状态。SendInput 失败 (如 UIPI 拦截) 时保持
    // m_mouseButtonDown 与系统真实状态一致, 避免后续 wantDown/wantUp 判断偏移。
    if (st.Ok()) {
        m_mouseButtonDown = down;
    }
    return st;
}

InjectStatus InputInjector::InjectMouseFromTouch(const protocol::TouchEvent& ev) {
    using protocol::TouchAction;
    const uint8_t action = ev.action;

    if (ev.pointerCount == 0) {
        // 无触点: 等价于全部抬起
        if (m_mouseButtonDown) return MouseButton(false);
        return InjectStatus{ InjectResult::Ok, 0 };
    }

    // 鼠标只有单点: 优先取 actionIndex 指向的触点 (POINTER_UP 时即抬起的那根手指),
    // 其余情况取 0 号触点作为主触点。
    uint32_t idx = 0;
    const bool actPUp = (action == static_cast<uint8_t>(TouchAction::POINTER_UP));
    if (actPUp && ev.actionIndex < ev.pointerCount) {
        idx = ev.actionIndex;
    }
    const protocol::TouchContact& c = ev.contacts[idx];
    const POINT px = m_mapper.ToPixel(c.x, c.y);

    const bool actDown   = (action == static_cast<uint8_t>(TouchAction::DOWN));
    const bool actUp     = (action == static_cast<uint8_t>(TouchAction::UP));
    const bool actCancel = (action == static_cast<uint8_t>(TouchAction::CANCEL));
    const bool actPDown  = (action == static_cast<uint8_t>(TouchAction::POINTER_DOWN));
    // MOVE 只需要移动, 无需按键条目

    const bool wantDown = actDown || actPDown;
    const bool wantUp   = actUp || actCancel || actPUp;

    // 移动 + 按键合成到同一 SendInput 批次, 减少延迟并保证先定位后按键
    INPUT inputs[2]{};
    UINT n = 0;

    FillAbsoluteMove(inputs[n++], px);

    bool buttonState = m_mouseButtonDown;
    if (wantDown) {
        if (!buttonState) {
            INPUT& btn = inputs[n++];
            btn.type = INPUT_MOUSE;
            btn.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
            buttonState = true;
        }
    } else if (wantUp) {
        if (buttonState) {
            INPUT& btn = inputs[n++];
            btn.type = INPUT_MOUSE;
            btn.mi.dwFlags = MOUSEEVENTF_LEFTUP;
            buttonState = false;
        }
    }

    const InjectStatus st = SendMouseInputs(inputs, n);
    // A2 修复: 批次整体成功才提交按键状态, 失败时保持与系统真实状态一致
    if (st.Ok()) {
        m_mouseButtonDown = buttonState;
    }
    return st;
}

InjectStatus InputInjector::InjectMouseFromStylus(const protocol::StylusEvent& ev) {
    using protocol::StylusAction;
    const uint8_t action = ev.action;

    if (action == static_cast<uint8_t>(StylusAction::CANCEL)) {
        if (m_mouseButtonDown) return MouseButton(false);
        return InjectStatus{ InjectResult::Ok, 0 };
    }
    if (action == static_cast<uint8_t>(StylusAction::UP)) {
        return MouseButton(false);
    }

    const POINT px = m_mapper.ToPixel(ev.x, ev.y);
    if (action == static_cast<uint8_t>(StylusAction::DOWN)) {
        // 先移动再按下
        const InjectStatus st = MouseMoveTo(px);
        if (!st.Ok()) return st;
        return MouseButton(true);
    }
    // MOVE / HOVER: 仅移动
    return MouseMoveTo(px);
}

// ==================== 滚轮注入 ====================

InjectStatus InputInjector::InjectScroll(const protocol::ScrollEvent& ev) {
    if (!IsInitialized()) {
        return InjectStatus{ InjectResult::NotInitialized, 0 };
    }

    // 依据 MOUSEINPUT 文档:
    //   MOUSEEVENTF_WHEEL  -> mouseData 为滚动量, 正值 = 向前 (远离用户) = 向上滚
    //   MOUSEEVENTF_HWHEEL -> mouseData 为水平滚动量, 正值 = 向右
    //   一次滚轮刻度 = WHEEL_DELTA (120)
    // 协议 hScroll/vScroll 以 "行" 为单位 (float), 故 * WHEEL_DELTA 取整。
    const POINT px = m_mapper.ToPixel(ev.x, ev.y);

    long vLines = static_cast<long>(lroundf(ev.vScroll * static_cast<float>(WHEEL_DELTA)));
    long hLines = static_cast<long>(lroundf(ev.hScroll * static_cast<float>(WHEEL_DELTA)));

    // DWORD 承载有符号滚动量; 限制范围避免溢出
    if (vLines >  60000) vLines =  60000;
    if (vLines < -60000) vLines = -60000;
    if (hLines >  60000) hLines =  60000;
    if (hLines < -60000) hLines = -60000;

    // 滚轮作用于光标所在窗口, 因此先定位光标
    INPUT inputs[3]{};
    UINT n = 0;

    FillAbsoluteMove(inputs[n++], px);

    // WHEEL 与 HWHEEL 都占用 mouseData, 必须分成两个 INPUT 条目
    if (hLines != 0) {
        INPUT& in = inputs[n++];
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
        in.mi.mouseData = static_cast<DWORD>(hLines);   // 负值按补码传入
    }
    if (vLines != 0) {
        INPUT& in = inputs[n++];
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
        in.mi.mouseData = static_cast<DWORD>(vLines);
    }

    return SendMouseInputs(inputs, n);
}

} // namespace input
} // namespace uss
