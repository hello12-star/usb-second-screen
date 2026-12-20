/**
 * USB Second Screen - 会话编排层实现
 *
 * 见 session.h 的模块说明与线程模型。本文件把采集 / 编码 / 传输串成一个会话,
 * 并对控制消息做统一分发。
 *
 * 关键接口约定 (逐条对照现有头文件确认):
 *   - UsbTransport::sendControlMessage(type, payload, length) 期望【裸 payload】:
 *     该函数内部调用 codec::encodeCtrlFrame() 自行补上 [Type][Length] 帧头
 *     (见 usb_transport.cpp:199)。而 codec::encodeXxx() 返回的是【完整帧】,
 *     故这里必须先用 stripCtrlHeader() 剥掉 3 字节帧头再发送。
 *   - UsbTransport 的 ControlHandler 回调收到的却是【完整帧】(含 3 字节头,
 *     见 usb_transport.cpp:334 的注释), 因此解码时直接把原指针喂 codec::decodeXxx()。
 *   - CapturedFrame.texture 是 ID3D11Texture2D*, 直接交给 NvencEncoder::Encode()。
 *   - EncodedPacket.flags 已是 uss::protocol::FrameFlag, 直接交给 sendVideoFrame()。
 *   - 时间戳统一用微秒 (CapturedFrame.ptsUs / EncodedPacket.ptsUs)。
 *
 * 本文件分段索引 (按 `// ==== 段名 ====` 搜索定位):
 *   输入队列 / 日志工具 / 构造析构 / 启动 / 采集与编码初始化 / 握手 /
 *   控制消息发送 / 主循环 / 统计 / 控制消息处理 / 链路状态回调 / 心跳线程 / 退出
 *   (控制消息处理约 320 行、主循环约 370 行, 是最大的两段)
 */

#include "session.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <utility>
#include <vector>

namespace uss {
namespace app {

namespace {

// 心跳间隔 (毫秒)
constexpr int64_t kHeartbeatIntervalMs = 2000;
// 单次取帧超时 (毫秒): 超时后回到主循环检查停止/重建标志
constexpr uint32_t kAcquireTimeoutMs = 50;
// 首次握手等待超时 (毫秒)
constexpr int64_t kHandshakeTimeoutMs = 5000;
// 统计输出间隔 (微秒)
constexpr int64_t kStatsIntervalUs = 5000000;
// 连续编码失败多少次后重建编码器
constexpr int kMaxEncodeFailures = 3;
// 连续采集异常多少次后重建整条采集管线
constexpr int kMaxCaptureErrors = 10;
// 超过多少个帧周期的时长没有关键帧就主动补发 IDR
constexpr uint32_t kIdrIntervalSeconds = 2;

// 日志输出 (统一走 stdout; main 已在启动时设置 UTF-8 代码页)
void logMessage(const char* level, const char* fmt, va_list args) {
    char body[1024];
    std::vsnprintf(body, sizeof(body), fmt, args);

    SYSTEMTIME st{};
    ::GetLocalTime(&st);

    std::printf("[%02u:%02u:%02u.%03u] %s %s\n", st.wHour, st.wMinute, st.wSecond,
                st.wMilliseconds, level, body);
    std::fflush(stdout);
}

// 单调时钟微秒 (仅用于会话内部统计/超时)
int64_t nowUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

// 当前系统运行时长毫秒 (心跳时间戳字段)
uint64_t nowUptimeMs() {
    return static_cast<uint64_t>(::GetTickCount64());
}

// 编码格式 -> 可读字符串
const char* codecName(protocol::VideoCodec codec) {
    switch (codec) {
    case protocol::VideoCodec::H265:
        return "H.265/HEVC";
    case protocol::VideoCodec::H264:
        return "H.264/AVC";
    case protocol::VideoCodec::AV1:
        return "AV1";
    }
    return "未知";
}

// 传输层状态 -> 可读字符串
const char* transportStateName(TransportBackend::State state) {
    switch (state) {
    case TransportBackend::State::Disconnected:
        return "已断开";
    case TransportBackend::State::Connecting:
        return "连接中";
    case TransportBackend::State::Connected:
        return "已连接";
    case TransportBackend::State::Reconnecting:
        return "重连中";
    }
    return "未知";
}

// 剥掉控制帧的 3 字节头部, 取出裸 payload 指针与长度
// (sendControlMessage 期望 payload, 而 codec::encodeXxx 输出的是完整帧)
bool stripCtrlHeader(const std::vector<uint8_t>& fullFrame, const uint8_t** payload,
                     uint16_t* length) {
    if (fullFrame.size() < sizeof(protocol::CtrlHeader)) {
        return false;
    }
    protocol::CtrlHeader header{};
    if (!codec::decodeCtrlHeader(fullFrame.data(), fullFrame.size(), header)) {
        return false;
    }
    // 完整帧长度必须与头部声明的负载长度严格一致
    if (fullFrame.size() != sizeof(protocol::CtrlHeader) + header.length) {
        return false;
    }
    *payload = fullFrame.data() + sizeof(protocol::CtrlHeader);
    *length = header.length;
    return true;
}

} // namespace

// ==================== 输入队列 (跨线程) ====================

void Session::inputEventQueued(const QueuedInputEvent& ev) {
    // worker 线程调用: 仅入队, 不做任何注入动作
    std::lock_guard<std::mutex> lock(inputQueueMutex_);
    // 防御性上限: 注入跟不上时丢弃最旧的条目, 避免内存无限增长
    constexpr size_t kMaxQueuedInput = 256;
    if (inputQueue_.size() >= kMaxQueuedInput) {
        inputQueue_.pop_front();
    }
    inputQueue_.push_back(ev);
}

void Session::drainInputQueue() {
    // 主线程调用: Win32 要求注入调用与 Initialize 同线程
    if (!inputInjectorReady_) {
        return;
    }
    std::deque<QueuedInputEvent> batch;
    {
        std::lock_guard<std::mutex> lock(inputQueueMutex_);
        if (inputQueue_.empty()) {
            return;
        }
        batch.swap(inputQueue_);
    }
    for (const QueuedInputEvent& ev : batch) {
        switch (ev.type) {
        case protocol::CtrlMsgType::TOUCH_EVENT:
            inputInjector_.InjectTouch(ev.touch);
            break;
        case protocol::CtrlMsgType::TOUCH_CANCEL:
            inputInjector_.CancelAllTouches();
            break;
        case protocol::CtrlMsgType::STYLUS_EVENT:
            inputInjector_.InjectStylus(ev.stylus);
            break;
        case protocol::CtrlMsgType::SCROLL_EVENT:
            inputInjector_.InjectScroll(ev.scroll);
            break;
        default:
            break;
        }
    }
}

// ==================== 日志与字符串工具 ====================

void LogInfo(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logMessage("[信息]", fmt, args);
    va_end(args);
}

void LogWarn(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logMessage("[警告]", fmt, args);
    va_end(args);
}

void LogError(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logMessage("[错误]", fmt, args);
    va_end(args);
}

std::string ToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int length = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                             static_cast<int>(text.size()), nullptr, 0,
                                             nullptr, nullptr);
    if (length <= 0) {
        return std::string();
    }
    std::string out(static_cast<size_t>(length), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                          out.data(), length, nullptr, nullptr);
    return out;
}

std::wstring FromUtf8(const std::string& text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                                             static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return std::wstring();
    }
    std::wstring out(static_cast<size_t>(length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                          out.data(), length);
    return out;
}

// ==================== 构造 / 析构 ====================

Session::Session() = default;

Session::~Session() {
    shutdown();  // 幂等, 保证异常路径下也能释放资源
}

// ==================== 启动 ====================

bool Session::start(const SessionOptions& options, std::string* error) {
    if (started_) {
        if (error != nullptr) {
            *error = "会话已启动, 不可重复调用 start()";
        }
        return false;
    }

    opts_ = options;
    if (opts_.fps == 0) {
        opts_.fps = 60;
    }
    if (opts_.bitrateBps == 0) {
        opts_.bitrateBps = 8000000;
    }
    // gopLength==0 合法: 表示"未显式指定", 由编码器后端选默认值
    // (NVENC=30 / VPL=120), 不在此归一化
    if (opts_.presetLevel < 1 || opts_.presetLevel > 4) {
        opts_.presetLevel = 2;
    }
    bitrateBps_ = opts_.bitrateBps;
    baseBitrateBps_.store(opts_.bitrateBps);
    statsWindowStartUs_ = nowUs();
    statsFrames_ = 0;
    statsSkipped_ = 0;
    statsBytes_ = 0;
    statsIdr_ = 0;
    statsTotalFrames_ = 0;
    sessionStartUs_ = nowUs();  // 启动黑屏对策基准: 2s 内静态帧也编码
    inputEventCount_.store(0);

    // ---- 1. 采集初始化 (必须先做: 编码器要复用采集创建的 D3D11 设备) ----
    if (!initCapture(error)) {
        shutdown();
        return false;
    }

    // ---- 2. 传输连接（后端由 USS_USE_ADB_TRANSPORT 决定）----
    TransportBackend::Config transportConfig;
    transportConfig.autoReconnect = true;
#if USS_USE_ADB_TRANSPORT
    // ADB 隧道: Windows 监听 localhost 端口, 由 adb reverse 暴露给平板
    // 平板连自己的 127.0.0.1:videoPort/controlPort, 数据经 USB 线转发过来
    transportConfig.adb.videoPort = 27183;
    transportConfig.adb.controlPort = 27184;
    transportConfig.adb.deviceSerial = opts_.deviceSerial;
#else
    // AOA 配件模式: devicePath 留空 = 自动发现 (未处于 AOA 模式时自动执行切换)
    transportConfig.accessoryInfo.manufacturer = "DeepSeek Harness";
    transportConfig.accessoryInfo.model = "USB Second Screen";
    transportConfig.accessoryInfo.description = "USS Display Accessory";
    transportConfig.accessoryInfo.version = "1.0.0";
    transportConfig.preferredPid = protocol::AOA_PID_ACCESSORY_ADB;
#endif

    // 回调必须在 connect() 之前设置: connect() 内部会同步触发
    // StateHandler(Connected); worker 线程启动后立即进入控制通道读循环,
    // 早到的控制帧 (如 HandshakeResponse) 也不能丢。
    transport_.setControlHandler(
        [this](protocol::CtrlMsgType type, const uint8_t* data, uint16_t length) {
            onControlMessage(type, data, length);
        });
    transport_.setStateHandler(
        [this](TransportBackend::State state, const char* reason) {
            onLinkState(state, reason);
        });

#if USS_USE_ADB_TRANSPORT
    LogInfo("正在建立 ADB 隧道 (adb reverse → localhost:%u/%u)...",
            static_cast<unsigned>(transportConfig.adb.videoPort),
            static_cast<unsigned>(transportConfig.adb.controlPort));
#else
    LogInfo("正在连接 USB 设备 (AOA 配件模式)...");
#endif
    std::string connectError;
    if (!transport_.connect(transportConfig, &connectError)) {
        if (error != nullptr) {
            *error = connectError.empty() ? "USB 连接失败" : connectError;
        }
        LogError("USB 连接失败: %s", connectError.c_str());
        shutdown();
        return false;
    }
    if (!transport_.isConnected()) {
        // 正常不会走到这里 (connect 成功即 Connected), 防御性处理
        if (error != nullptr) {
            *error = "USB 连接未进入 Connected 状态";
        }
        shutdown();
        return false;
    }
    LogInfo("USB 已连接");

    // ---- 3. 握手: 发 HandshakeRequest -> 等 HandshakeResponse -> 选编码格式 ----
    if (!performHandshake(error)) {
        shutdown();
        return false;
    }

    // ---- 4. 编码器初始化 (与采集共用同一 D3D11 设备) ----
    if (!initEncoder(error)) {
        shutdown();
        return false;
    }

    // ---- 5. 下发 VideoConfig + 编码器配置帧, 并请求首帧 IDR ----
    sendVideoConfig();
    sendEncoderConfigFrame();
    forceIdr_.store(true);

    // ---- 6. 心跳线程 ----
    heartbeatThread_ = std::thread(&Session::heartbeatLoop, this);

    started_ = true;
    LogInfo("会话已启动: %ux%u @ %u fps, %s, 码率 %.2f Mbps, 预设 P%u", videoWidth_,
            videoHeight_, opts_.fps, codecName(videoCodec_),
            static_cast<double>(bitrateBps_) / 1000000.0, opts_.presetLevel);
    return true;
}

// ==================== 采集 / 编码初始化 ====================

bool Session::initCapture(std::string* error) {
    capture::CaptureConfig config;
    config.outputName = opts_.monitorName;
    config.targetFps = opts_.fps;
    config.detectStatic = true;  // 静态画面跳过编码, 省 GPU 与带宽
    config.enableCursorOverlay = opts_.cursorOverlay;  // --cursor 开关
    captureConfig_ = config;
    targetFps_ = opts_.fps;      // 帧率上限保护用 (见主循环)

    // Initialize() 内部先 Shutdown(), 可安全用于重建
    const HRESULT hr = capture_.Initialize(captureConfig_);
    if (FAILED(hr)) {
        const std::string monitorText =
            opts_.monitorName.empty() ? std::string("主显示器") : ToUtf8(opts_.monitorName);
        char buffer[512];
        std::snprintf(buffer, sizeof(buffer),
                      "采集初始化失败 (目标显示器: %s, HRESULT=0x%08lX); "
                      "请确认设备名 (--list-monitors 可列出) 且未被其他复制会话占用",
                      monitorText.c_str(), static_cast<unsigned long>(hr));
        if (error != nullptr) {
            *error = buffer;
        }
        LogError("%s", buffer);
        return false;
    }

    // 注意: capture_.GetWidth()/GetHeight() 来自 DXGI_OUTPUT_DESC.DesktopCoordinates,
    // 显示器被旋转 (竖屏) 后该值仍是旋转前的横向尺寸, 而真实纹理已旋转。
    // 因此只在首次初始化时采用它; 重建时若已有「实测帧尺寸」(videoWidth_ 非 0 且
    // 来自上一轮真实帧), 则保留实测值, 避免被错误的缓存值覆盖。
    const uint32_t reportedW = capture_.GetWidth();
    const uint32_t reportedH = capture_.GetHeight();
    if (reportedW == 0 || reportedH == 0) {
        if (error != nullptr) {
            *error = "采集初始化后分辨率为 0";
        }
        LogError("采集初始化后分辨率为 0x0");
        return false;
    }
    if (videoWidth_ == 0 || videoHeight_ == 0) {
        // 首次初始化: 采用 DXGI 报告的尺寸
        videoWidth_ = reportedW;
        videoHeight_ = reportedH;
    }

    LogInfo("采集已初始化: 报告尺寸 %ux%u, 采用尺寸 %ux%u @ %u fps, 目标显示器: %s",
            reportedW, reportedH, videoWidth_, videoHeight_, capture_.GetTargetFps(),
            opts_.monitorName.empty() ? "主显示器" : ToUtf8(opts_.monitorName).c_str());

    // ---- 输入注入器初始化 (粘性: 一旦就绪, 管线重建不需要重来) ----
    if (!inputInjectorReady_) {
        // 目标显示器在虚拟桌面中的矩形; 归一化坐标 (1,1) 映射到 right-1/bottom-1
        RECT target{};
        target.left = 0;
        target.top = 0;
        target.right = static_cast<LONG>(videoWidth_);
        target.bottom = static_cast<LONG>(videoHeight_);
        bool rectResolved = true;   // 默认 (主显示器 / 原点) 可接受

        if (!opts_.monitorName.empty()) {
            // 关键: 副屏场景下必须拿到该显示器在虚拟桌面中的**真实偏移**。
            // 若这里失败却静默退化成 (0,0)-(w,h), 触摸会被打到主屏左上角 ——
            // 表现为"能生效但位置错", 比完全不生效更难排查 (REVIEW2 M-5)。
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            const std::wstring deviceName =
                opts_.monitorName.rfind(L"\\\\.\\", 0) == 0
                    ? opts_.monitorName
                    : (L"\\\\.\\" + opts_.monitorName);
            if (EnumDisplaySettingsW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm)) {
                target.left = dm.dmPosition.x;
                target.top = dm.dmPosition.y;
                target.right = dm.dmPosition.x + static_cast<LONG>(dm.dmPelsWidth);
                target.bottom = dm.dmPosition.y + static_cast<LONG>(dm.dmPelsHeight);
            } else {
                // 退而求其次: 从桌面坐标原点枚举, 找到尺寸匹配的显示器
                rectResolved = false;
                const DWORD err = ::GetLastError();
                LogWarn("无法通过 EnumDisplaySettings 取得显示器 %s 的桌面矩形 (错误 %lu), "
                        "尝试用 EnumDisplayMonitors 匹配 %ux%u",
                        ToUtf8(opts_.monitorName).c_str(), static_cast<unsigned long>(err),
                        videoWidth_, videoHeight_);
                struct Ctx {
                    uint32_t w;
                    uint32_t h;
                    bool found;
                    RECT rect;
                } ctx{videoWidth_, videoHeight_, false, RECT{0, 0, 0, 0}};
                ::EnumDisplayMonitors(
                    nullptr, nullptr,
                    [](HMONITOR, HDC, LPRECT lprc, LPARAM data) -> BOOL {
                        Ctx* c = reinterpret_cast<Ctx*>(data);
                        const LONG w = lprc->right - lprc->left;
                        const LONG h = lprc->bottom - lprc->top;
                        if (static_cast<uint32_t>(w) == c->w &&
                            static_cast<uint32_t>(h) == c->h) {
                            c->rect = *lprc;
                            c->found = true;
                            return FALSE;   // 已找到, 停止枚举
                        }
                        return TRUE;
                    },
                    reinterpret_cast<LPARAM>(&ctx));
                if (ctx.found) {
                    target = ctx.rect;
                    rectResolved = true;
                }
            }
        }

        if (!rectResolved) {
            // 拿不到真实偏移就**不启用**输入注入:
            // 宁可明确不可用, 也不要让触摸静默打到错误位置。
            LogError("无法确定目标显示器在虚拟桌面中的位置, "
                     "为避免触摸坐标错位, 本次会话不启用输入注入 (画面不受影响)");
        } else {
            input::InjectorConfig injectorConfig;
            injectorConfig.targetRect = target;
            const input::InjectStatus st = inputInjector_.Initialize(injectorConfig);
            if (st.result == input::InjectResult::Ok) {
                inputInjectorReady_ = true;
                LogInfo("输入注入已就绪: 后端=%s, 目标矩形=(%ld,%ld)-(%ld,%ld)",
                        input::BackendName(inputInjector_.Backend()), target.left, target.top,
                        target.right, target.bottom);
            } else {
                LogWarn("输入注入初始化失败 (触摸/笔不可用), 远端触摸将不会生效");
            }
        }
    }
    return true;
}

bool Session::initEncoder(std::string* error) {
    encoder_.reset();  // 幂等; 重建时复用本函数

    encoder::EncoderConfig config;
    config.width = videoWidth_;
    config.height = videoHeight_;
    config.fpsNum = opts_.fps;
    config.fpsDen = 1;
    config.bitrateBps = bitrateBps_;

    // GOP: 未显式指定 --gop 时传 0 (= "后端默认"), 由实际创建的后端决定:
    //   NVENC -> 30 (残影最多持续 0.5s, 既有默认)
    //   核显 VPL -> 120 (IDR 成本显著更高: GOP=30 时 PC 段比 NVENC 慢 ~11ms,
    //     每 0.5s 一个 IDR 是主因; 60fps 下 2s 一个 IDR)
    // 注意勿在此层预判后端: NvEncodeAPI64.dll 纯核显模式下仍能加载
    // (真正失败在 OpenSession), 按 DLL 存在性预判会选错默认值 (实测踩过)。
    config.gopLength = opts_.gopLengthExplicit ? opts_.gopLength : 0;

    config.qualityLevel = opts_.presetLevel;
    config.codec = videoCodec_;
    config.vbvFrameCount = 2;  // VBV=2帧: 给复杂帧突发空间, 避免拖窗口时马赛克 (延迟仅增1帧)

    // 关键: 与采集共用同一块 D3D11 设备 (同一 GPU, CopyResource 零拷贝)
    // QSV 跨卡场景下此设备仅作共享句柄来源 (后端内部处理)
    ID3D11Device* device = capture_.GetDevice();
    if (device == nullptr) {
        if (error != nullptr) {
            *error = "采集未初始化, 无法取得 D3D11 设备";
        }
        LogError("采集未初始化, 无法取得 D3D11 设备");
        return false;
    }

    encoder::CreateResult created =
        encoder::CreateEncoder(opts_.encoderBackend, config, device);
    if (created.encoder == nullptr) {
        if (error != nullptr) {
            *error = created.failReason;
        }
        LogError("%s", created.failReason.c_str());
        return false;
    }
    encoder_ = std::move(created.encoder);
    encoderBackendName_ = created.backendName;

    encoderWidth_ = config.width;
    encoderHeight_ = config.height;

    // gopLength==0 时后端内部已回填实际生效值; VPL 后端持有独立的
    // EncoderConfig 副本, 从会话侧读不到回填结果, 这里按后端名展示
    const uint32_t effectiveGop =
        (config.gopLength != 0) ? config.gopLength
                                : (encoderBackendName_ == "QSV" ? 120 : 30);
    LogInfo("编码器已初始化: [%s] %s %ux%u, %u fps, 码率 %.2f Mbps, GOP %u, 预设 P%u",
            encoderBackendName_.c_str(), codecName(videoCodec_), encoderWidth_,
            encoderHeight_, config.fpsNum,
            static_cast<double>(bitrateBps_) / 1000000.0, effectiveGop,
            opts_.presetLevel);
    return true;
}

bool Session::rebuildPipeline(bool recreateCapture, std::string* error) {
    // 重建期间不能持有未释放的采集帧 (ReleaseFrame 要求先释放纹理引用)
    capture_.ReleaseFrame();

    // 先销毁编码器: 它持有 D3D11 设备引用与编码会话, 必须早于采集设备销毁
    encoder_.reset();

    if (recreateCapture) {
        // 完整重建采集: 重新定位显示器并取得最新分辨率
        // (Initialize 内部已 Shutdown, 可直接调用)
        if (!initCapture(error)) {
            return false;
        }
    }

    // 编码器重新绑定 (可能是全新的 D3D11 设备)
    if (!initEncoder(error)) {
        return false;
    }
    return true;
}

// ==================== 握手 ====================

bool Session::sendHandshakeRequest() {
    protocol::HandshakeRequest request{};
    request.protoMajor = protocol::PROTOCOL_VERSION_MAJOR;
    request.protoMinor = protocol::PROTOCOL_VERSION_MINOR;
    request.screenWidth = videoWidth_;
    request.screenHeight = videoHeight_;
    request.refreshRate = opts_.fps;
    // 首个提案: Auto 时按 H.265 提案, 最终格式由响应 supportsH265 决定
    request.codec = static_cast<uint8_t>((opts_.codec == CodecPreference::H264)
                                             ? protocol::VideoCodec::H264
                                             : protocol::VideoCodec::H265);
    // 取当前目标码率而非启动参数: 重新握手后平板端靠它显示"目标码率",
    // 用启动参数会把用户通过 BITRATE_ADAPT 设定的目标冲掉。
    request.maxBitrate = baseBitrateBps_.load();

    // v0.4.1: 附上笔记本主屏分辨率 (平板端 letterbox 基准比例)。
    // 主屏 = 虚拟桌面原点 (0,0) 所在显示器; 找不到则填 0 (平板端降级用视频比例)。
    for (const auto& m : capture::DxgiCapture::EnumMonitors()) {
        if (m.primary) {
            request.primaryWidth = static_cast<uint32_t>(m.desktopRect.right - m.desktopRect.left);
            request.primaryHeight = static_cast<uint32_t>(m.desktopRect.bottom - m.desktopRect.top);
            break;
        }
    }

    // codec::encodeXxx 输出完整帧; sendCtrlFrame 会剥掉 3 字节头再交给传输层
    const std::vector<uint8_t> fullFrame = codec::encodeHandshakeRequest(request);
    return sendCtrlFrame(protocol::CtrlMsgType::HANDSHAKE_REQUEST, fullFrame);
}

bool Session::performHandshake(std::string* error) {
    {
        std::lock_guard<std::mutex> lock(handshakeMutex_);
        handshakeReceived_ = false;
        handshakeResponse_ = protocol::HandshakeResponse{};
    }

    LogInfo("正在握手...");
    if (!sendHandshakeRequest()) {
        if (error != nullptr) {
            *error = "发送 HandshakeRequest 失败";
        }
        LogError("发送 HandshakeRequest 失败");
        return false;
    }

    // 等待 HandshakeResponse (由 transport worker 线程写入)
    protocol::HandshakeResponse response{};
    {
        std::unique_lock<std::mutex> lock(handshakeMutex_);
        const bool ok = handshakeCv_.wait_for(
            lock, std::chrono::milliseconds(kHandshakeTimeoutMs), [this] {
                return handshakeReceived_ || stopRequested_.load() || !linkUp_.load();
            });
        if (!ok || !handshakeReceived_) {
            if (error != nullptr) {
                *error = "等待 HandshakeResponse 超时 (Android 端未响应)";
            }
            LogError("等待 HandshakeResponse 超时 (%lld ms)",
                     static_cast<long long>(kHandshakeTimeoutMs));
            return false;
        }
        response = handshakeResponse_;
    }

    if (response.status != 0) {
        char buffer[256];
        if (response.status == 1) {
            // Android 端在 protoMajor 不一致时回 status=1 (IMPROVEMENT-PLAN A3)
            std::snprintf(buffer, sizeof(buffer),
                          "握手被拒: 协议版本不匹配 (本端 v%u.%u, 对端 v%u.%u), "
                          "请将两端升级到相同协议版本",
                          static_cast<unsigned>(protocol::PROTOCOL_VERSION_MAJOR),
                          static_cast<unsigned>(protocol::PROTOCOL_VERSION_MINOR),
                          static_cast<unsigned>(response.protoMajor),
                          static_cast<unsigned>(response.protoMinor));
        } else {
            std::snprintf(buffer, sizeof(buffer),
                          "对端拒绝握手: status=%u (0=OK, 1=版本不匹配, 2=错误)",
                          response.status);
        }
        if (error != nullptr) {
            *error = buffer;
        }
        LogError("%s", buffer);
        return false;
    }

    LogInfo("握手完成: 对端协议 %u.%u, 屏幕 %ux%u, density=%.2f, H.265=%s, AV1=%s",
            response.protoMajor, response.protoMinor, response.screenWidth,
            response.screenHeight, static_cast<double>(response.density),
            response.supportsH265 != 0 ? "支持" : "不支持",
            response.supportsAV1 != 0 ? "支持" : "不支持");

    // ---- 按响应里 supportsH265 选择编码格式 ----
    selectCodec(response.supportsH265);

    // 握手已完成, 主循环无需再握手
    needsHandshake_.store(false);
    return true;
}

void Session::selectCodec(uint8_t supportsH265) {
    switch (opts_.codec) {
    case CodecPreference::H264:
        videoCodec_ = protocol::VideoCodec::H264;
        return;
    case CodecPreference::H265:
        if (supportsH265 == 0) {
            LogWarn("已强制指定 H.265, 但 Android 端报告不支持 (对端可能无法解码)");
        }
        videoCodec_ = protocol::VideoCodec::H265;
        return;
    case CodecPreference::Auto:
    default:
        // Auto: 优先 H.265, 不支持则回退 H.264
        videoCodec_ = (supportsH265 != 0) ? protocol::VideoCodec::H265
                                          : protocol::VideoCodec::H264;
        return;
    }
}

// ==================== 控制消息发送 ====================

bool Session::sendCtrlFrame(protocol::CtrlMsgType type,
                            const std::vector<uint8_t>& fullFrame) {
    // 剥离 [Type][Length] 头, 只把 payload 交给 sendControlMessage,
    // 由传输层内部重新编码完整帧 (见文件头说明)
    const uint8_t* payload = nullptr;
    uint16_t length = 0;
    if (!stripCtrlHeader(fullFrame, &payload, &length)) {
        LogError("控制帧序列化结果非法 (type=0x%02X, size=%zu)",
                 static_cast<unsigned int>(type), fullFrame.size());
        return false;
    }
    return transport_.sendControlMessage(type, payload, length);
}

bool Session::sendHeartbeat() {
    protocol::Heartbeat heartbeat{};
    heartbeat.timestamp = nowUptimeMs();
    heartbeat.direction = 0;  // 0 = PC -> Android
    const std::vector<uint8_t> fullFrame = codec::encodeHeartbeat(heartbeat);
    return sendCtrlFrame(protocol::CtrlMsgType::HEARTBEAT, fullFrame);
}

void Session::sendVideoConfig() {
    protocol::VideoConfig config{};
    config.width = videoWidth_;
    config.height = videoHeight_;
    config.bitrate = bitrateBps_;
    config.fps = opts_.fps;
    config.codec = static_cast<uint8_t>(videoCodec_.load());
    config.lowLatency = 1;
    config.fillMode = opts_.fillMode;  // v0.4.2: GUI 填充屏幕选项下发

    const std::vector<uint8_t> fullFrame = codec::encodeVideoConfig(config);
    if (sendCtrlFrame(protocol::CtrlMsgType::CONFIG_VIDEO, fullFrame)) {
        LogInfo("已下发 VideoConfig: %ux%u, %s, %u fps, %.2f Mbps, lowLatency=1, fill=%s",
                config.width, config.height, codecName(videoCodec_), config.fps,
                static_cast<double>(config.bitrate) / 1000000.0,
                config.fillMode ? "FILL" : "FIT");
    } else {
        LogWarn("下发 VideoConfig 失败");
    }
}

bool Session::sendEncoderConfigFrame() {
    encoder::EncodedPacket configPacket;
    if (!encoder_->GetConfigPacket(configPacket)) {
        // VPL (oneVPL) 后端无独立序列头查询接口, 设计内返回 false:
        // 首帧 IDR 自带 VPS/SPS/PPS, 对端按流内解析初始化, 无需告警。
        if (encoderBackendName_ == "QSV") {
            LogInfo("核显编码器不单独提供配置帧 (首帧 IDR 自带 VPS/SPS/PPS), 由流内解析初始化");
        } else {
            LogWarn("未能取得编码器配置数据 (VPS/SPS/PPS)");
        }
        return false;
    }
    if (configPacket.data.empty()) {
        LogWarn("编码器配置数据为空");
        return false;
    }
    // 配置包按 flags=CONFIG_FRAME 的视频帧发送, 供对端初始化解码器
    const bool ok = transport_.sendVideoFrame(
        configPacket.ptsUs, configPacket.flags, configPacket.data.data(),
        static_cast<uint32_t>(configPacket.data.size()));
    if (ok) {
        LogInfo("已发送编码器配置帧 (VPS/SPS/PPS, %zu 字节)", configPacket.data.size());
    } else {
        LogWarn("发送编码器配置帧失败");
    }
    return ok;
}

// ==================== 主循环 ====================

int Session::run() {
    if (!started_) {
        LogError("会话未启动, 请先调用 start()");
        return 1;
    }

    int encodeFailures = 0;
    int captureErrors = 0;
    uint64_t framesSinceIdr = 0;
    const uint64_t idrFrameBudget =
        static_cast<uint64_t>(opts_.fps) * static_cast<uint64_t>(kIdrIntervalSeconds);
    bool linkLostLogged = false;

    LogInfo("进入采集编码主循环 (按 Ctrl+C 退出)");

    while (!stopRequested_.load()) {
        logStats(nowUs());

        // ---- 输入注入: 必须在主线程执行 (Win32 要求与 Initialize 同线程) ----
        drainInputQueue();

        // ---- 链路断开: 暂停采集, 等重连 (条件等待, 不空转 CPU) ----
        if (!linkUp_.load()) {
            if (!linkLostLogged) {
                LogWarn("USB 链路不可用, 暂停采集, 等待重连...");
                linkLostLogged = true;
            }
            {
                std::unique_lock<std::mutex> lock(linkMutex_);
                linkCv_.wait_for(lock, std::chrono::milliseconds(100), [this] {
                    return linkUp_.load() || stopRequested_.load();
                });
            }
            continue;
        }
        if (linkLostLogged) {
            LogInfo("USB 链路已恢复, 重新握手...");
            linkLostLogged = false;
            // 重连后必须重新握手 (对方是新的 USB 会话)
            needsHandshake_.store(true);
        }

        // ---- 重连后: 重新握手 + 按新协商结果重建编码器 ----
        if (needsHandshake_.load()) {
            std::string error;
            if (!performHandshake(&error)) {
                LogError("重新握手失败: %s", error.c_str());
                // 对端可能已断开, 交给状态回调处理; 稍后重试
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
            // 重新握手后编码格式可能变化 -> 只重建编码器 (采集不受影响)
            pendingEncoderRebuild_.store(true);
            forceIdr_.store(true);
            continue;  // 下一轮先去重建
        }

        // ---- 应用待生效的码率 / 帧率调整 ----
        const uint32_t requestedBitrate = pendingBitrateBps_.exchange(0);
        if (requestedBitrate > 0 && requestedBitrate != bitrateBps_) {
            bitrateBps_ = requestedBitrate;
            // 码率是编码器初始化参数 -> 只需重建编码器
            pendingEncoderRebuild_.store(true);
        }
        const uint32_t requestedFps = pendingFps_.exchange(0);
        if (requestedFps > 0 && requestedFps != opts_.fps) {
            opts_.fps = requestedFps;
            targetFps_ = requestedFps;
            nextEmitUs_ = 0;  // 重置节拍器 (按新周期重新对齐)
            pendingEncoderRebuild_.store(true);
        }

        // ---- 重建采集 + 编码 (旋转 / 分辨率变化 / 采集持续失败) ----
        if (pendingPipelineRebuild_.exchange(false)) {
            std::string error;
            LogInfo("正在重建采集/编码管线 (%s)...", codecName(videoCodec_));
            if (!rebuildPipeline(true, &error)) {
                LogError("重建采集/编码失败: %s", error.c_str());
                fatalError_ = true;
                break;
            }
            sendVideoConfig();
            sendEncoderConfigFrame();
            forceIdr_.store(true);
            firstFrameSent_ = false;
            framesSinceIdr = 0;
            encodeFailures = 0;
            captureErrors = 0;
            LogInfo("采集/编码已重建: %ux%u, %.2f Mbps", videoWidth_, videoHeight_,
                    static_cast<double>(bitrateBps_) / 1000000.0);
            continue;
        }

        // ---- 只重建编码器 (码率调整 / 重新握手后的编码格式变化 / 降级请求) ----
        if (pendingEncoderRebuild_.exchange(false)) {
            std::string error;
            const protocol::VideoCodec prevCodec = videoCodec_.load();
            LogInfo("正在重建编码器 (%s, %.2f Mbps)...", codecName(videoCodec_),
                    static_cast<double>(bitrateBps_) / 1000000.0);
            if (!rebuildPipeline(false, &error)) {
                LogError("重建编码器失败 (%s): %s", codecName(prevCodec), error.c_str());
                // 降级请求触发的重建失败不直接判死 (审查确认): 平板已降级 AVC
                // 在等 H.264, 进程退出 = 会话死亡。HEVC 路径刚刚是成功的, 若
                // 本轮 videoCodec_ 与重建前不同 (即降级切换过), 回退旧格式重建
                // 一次; 回退后仍失败才 fatal。码率/帧率触发的重建 (格式未变)
                // 保持原 fatal 语义。
                if (videoCodec_.load() != prevCodec) {
                    LogWarn("回退编码格式 %s -> %s 重试重建", codecName(videoCodec_),
                            codecName(prevCodec));
                    videoCodec_.store(prevCodec);
                    pendingEncoderRebuild_.store(true);
                    continue;
                }
                fatalError_ = true;
                break;
            }
            // 新的编码器需要重新下发配置与 IDR
            sendVideoConfig();
            sendEncoderConfigFrame();
            forceIdr_.store(true);
            firstFrameSent_ = false;
            framesSinceIdr = 0;
            encodeFailures = 0;
            continue;
        }

        // ---- 采集一帧 ----
        const int64_t tAcquireStart = nowUs();
        capture::CapturedFrame frame;
        const capture::CaptureStatus status = capture_.AcquireFrame(kAcquireTimeoutMs, frame);
        if (status != capture::CaptureStatus::Ok) {
            profAcquireUs_ += (nowUs() - tAcquireStart);
            profAcquireCount_++;
        }

        if (status == capture::CaptureStatus::NoFrame) {
            continue;  // 超时无新帧, 回到循环检查标志
        }
        if (status == capture::CaptureStatus::FrameUnchanged) {
            // 静态画面: 跳过编码, 但仍需释放帧 (内部已持有帧资源)
            ++statsSkipped_;
            capture_.ReleaseFrame();
            captureErrors = 0;
            // 启动后 2s 内不跳过静态帧: VDD 刚被切换/刚连上时桌面渲染滞后,
            // 首帧可能采到纯黑, 若此后全部跳过, 平板会一直黑屏到用户把鼠标
            // 移入副屏才出画面 (GUI 真机验证发现的体验问题)。持续编码 2s
            // 静态帧, 平板在桌面渲染完成后立即拿到真实内容 (真机实测副屏
            // 此时壁纸已渲染, 像素非黑, 修复后应直接显示壁纸)。
            if (nowUs() - sessionStartUs_ < 2000000LL) {
                goto encode_frame;  // 带着已采集的帧走编码路径
            }
            continue;
        }
        if (status == capture::CaptureStatus::AccessLost) {
            // 模式切换/全屏/锁屏: AcquireFrame 内部已重建 duplication, 无需额外处理
            ++captureErrors;
            LogWarn("桌面复制会话失效 (模式切换/锁屏), 已尝试重建 duplication (%d/%d)",
                    captureErrors, kMaxCaptureErrors);
            if (captureErrors >= kMaxCaptureErrors) {
                // 反复失效: 整条管线重建 (含显示器重新定位)
                pendingPipelineRebuild_.store(true);
                captureErrors = 0;
            }
            continue;
        }
        if (status == capture::CaptureStatus::NotInitialized) {
            LogError("采集未初始化, 无法继续");
            fatalError_ = true;
            break;
        }
        if (status != capture::CaptureStatus::Ok) {
            ++captureErrors;
            LogWarn("采集返回错误状态 (%d/%d)", captureErrors, kMaxCaptureErrors);
            if (captureErrors >= kMaxCaptureErrors) {
                pendingPipelineRebuild_.store(true);
                captureErrors = 0;
            }
            continue;
        }
        captureErrors = 0;

        // ---- 采集纹理格式守卫 (IMPROVEMENT-PLAN A1) ----
        // HDR 桌面 (R16G16B16A16_FLOAT) 与 NVENC 输入 (B8G8R8A8_UNORM) 格式
        // 不一致时 CopyResource 静默失败, 表现为"日志全绿、画面全黑"。
        // 这里显式拒绝并给出可读原因, 避免用户对黑屏无从排查。
        if (frame.format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            capture_.ReleaseFrame();
            LogError("采集纹理格式不受支持: 0x%08X (预期 DXGI_FORMAT_B8G8R8A8_UNORM)。"
                     "常见原因: 系统开启了 HDR, 请关闭 HDR 后重试。",
                     static_cast<unsigned int>(frame.format));
            fatalError_ = true;
            break;
        }

        // ---- 分辨率变化检查 (显示器设置变更 / 旋转): 重建后再编码 ----
        //
        // 重要: 必须用「实际捕获帧的尺寸」而非 capture_.GetWidth()/GetHeight()。
        // 显示器被旋转 (如竖屏 1600x2560) 后, DXGI_OUTPUT_DESC 的 DesktopCoordinates
        // 仍是旋转前的横向尺寸 (桌面坐标系不随旋转改变), 但真实纹理已是竖向。
        // 若以 GetWidth() 为基准, 会与帧尺寸永远不等, 导致无限重建循环
        // (实测: "采集分辨率变化: 2560x1600 -> 1600x2560" 每秒刷屏数十次)。
        if (frame.width != encoderWidth_ || frame.height != encoderHeight_) {
            // 加冷却: 短时间内同一目标尺寸只重建一次, 防止抖动造成死循环
            const int64_t nowMs = nowUs() / 1000;
            const bool sameTarget =
                (frame.width == lastRebuildWidth_ && frame.height == lastRebuildHeight_);
            if (sameTarget && (nowMs - lastRebuildMs_) < kRebuildCooldownMs) {
                // 冷却期内: 不重建, 直接按新尺寸继续编码 (编码器尺寸不匹配时跳过本帧)
                ++statsSkipped_;
                capture_.ReleaseFrame();
                continue;
            }
            LogInfo("采集分辨率变化: %ux%u -> %ux%u, 触发管线重建", encoderWidth_,
                    encoderHeight_, frame.width, frame.height);
            videoWidth_ = frame.width;
            videoHeight_ = frame.height;
            lastRebuildWidth_ = frame.width;
            lastRebuildHeight_ = frame.height;
            lastRebuildMs_ = nowMs;
            capture_.ReleaseFrame();
            pendingPipelineRebuild_.store(true);
            continue;
        }

        // ---- 鼠标指针已并入视频帧头, 无需单独发送 ----
        // (原 CURSOR_POS 控制通道方案已废弃: 控制/视频两条 TCP 无时序保证,
        //  指针会滞后画面数帧; 且它与触摸事件抢 controlSendMutex_, 频繁点击时卡顿)

        // ---- 帧率上限保护 (放在编码之前, 跳过整帧不做无用功) ----
        //
        // 为什么需要: 采集层在 120Hz 虚拟屏上能跑到 86fps, 而平板端
        // MediaCodec 解码 + 屏幕刷新锁在 60fps。多出的帧会在平板输入队列
        // 堆积并溢出 -> 丢 P 帧 -> H.265 参考链断裂 -> 持续花屏。
        //
        // ===== 节拍器: 绝对截止时刻 (nextEmitUs_) =====
        // 只在地板时刻之前等待, 绝不丢帧; 每帧码流按固定周期推进截止时刻。
        //
        // 为什么不能用「距上次发送间隔」或「按发送完成时刻推进」:
        //   发送完成时刻含编码耗时 (5~11ms), nextDue 会被不断后推, 实际间隔
        //   变成 16.6+5.5=22ms (45fps) —— 实测正是卡在 40~50 的老问题。
        //
        // 为什么不能「落后 > 1 周期就重置基准」(上一版写法):
        //   编码+发送耗时本身就在周期里, 源稍有抖动下一帧的 now 就会超过
        //   nextEmit+interval -> 每帧重置 -> 有效周期 = interval + 编码耗时
        //   (11.1+10 = 21ms ≈ 48fps), 90fps 目标实测掉到 48~62。改为落后
        //   <= 2 周期时保持原节拍, 把误差交给下一帧的等待吸收 (不丢帧、不累积);
        //   超过 2 周期 (长暂停/卡顿) 才重新对齐, 避免追赶补帧挤爆平板队列。
        //
        // 说明: 90fps 时的真正上限是「单线程采集+编码」的吞吐: 有效帧率
        //   ≈ 1/(源帧间隔 + 编码耗时)。编码 10ms + 源 10ms -> ~50~65fps;
        //   编码 4~5ms -> 90fps 可达。要再宽裕需把采集与编码拆线程流水线。
        {
            const int64_t minIntervalUs =
                std::max<int64_t>(1, 1000000LL / static_cast<int64_t>(targetFps_));
            const int64_t nowForPace = nowUs();
            if (nextEmitUs_ == 0 || nowForPace > nextEmitUs_ + 2 * minIntervalUs) {
                nextEmitUs_ = nowForPace;
            }
            if (nextEmitUs_ > nowForPace) {
                const int64_t waitUs = nextEmitUs_ - nowForPace;
                std::this_thread::sleep_for(std::chrono::microseconds(waitUs));
                profPaceWaitUs_ += waitUs;
                ++profPaceWaitCount_;
            }
            nextEmitUs_ += minIntervalUs;
        }

        // ---- 编码 ----
encode_frame:
        // 若对端请求了 IDR, 补发一次 SPS/PPS 配置帧 (解码器初始化所需)
        if (requestConfigFrameOnIdr_.exchange(false)) {
            sendEncoderConfigFrame();
        }
        const bool wantIdr = forceIdr_.exchange(false);
        const int64_t tEncodeStart = nowUs();
        encoder::EncodedPacket packet;
        if (!encoder_->Encode(frame.texture, static_cast<uint64_t>(frame.ptsUs), wantIdr,
                             packet)) {
            // 先释放采集帧, 再决定是否重建
            capture_.ReleaseFrame();
            ++encodeFailures;
            // 诊断走 LogInfo (stdout 行缓冲, 进程被强杀也不丢)
            LogInfo("[诊断] Encode 失败: 帧=%ux%u 编码器配置=%ux%u 原因=%s",
                    frame.width, frame.height, encoderWidth_, encoderHeight_,
                    encoder_->GetLastErrorText());
            LogWarn("编码失败 (%d/%d), 编码器状态: %s", encodeFailures, kMaxEncodeFailures,
                    encoder_->GetLastErrorText());
            if (encodeFailures >= kMaxEncodeFailures) {
                encodeFailures = 0;
                // Encode 返回 false 表示会话已不可靠 -> 重建编码器
                pendingEncoderRebuild_.store(true);
            }
            continue;
        }
        encodeFailures = 0;
        profEncodeUs_ += (nowUs() - tEncodeStart);
        profEncodeCount_++;

        // ---- 发送视频帧 (packet.flags 已是 FrameFlag, 直接透传) ----
        // 指针坐标随视频帧一起发送, 保证指针位置与画面内容严格同帧。
        const int64_t tSendStart = nowUs();
        const POINT cursorPos = capture_.GetCursorPos();
        const bool cursorVis = capture_.IsCursorVisible();
        const bool sent = transport_.sendVideoFrameEx(
            packet.ptsUs, packet.flags, packet.data.data(),
            static_cast<uint32_t>(packet.data.size()),
            static_cast<int16_t>(cursorPos.x), static_cast<int16_t>(cursorPos.y),
            cursorVis ? 1 : 0);
        profSendUs_ += (nowUs() - tSendStart);
        profSendCount_++;
        // (帧率上限由上方的时间槽控制, 发送后无需推进任何时刻表)

        // 发送成功与否都必须释放采集帧 (Desktop Duplication API 要求)
        capture_.ReleaseFrame();

        if (!sent) {
            if (linkUp_.load()) {
                LogWarn("视频帧发送失败 (%zu 字节), 丢弃本帧", packet.data.size());
            }
            // 链路断开时由状态回调切走, 本帧直接丢弃
            continue;
        }

        ++statsFrames_;
        ++statsTotalFrames_;
        statsBytes_ += packet.data.size();

        const bool isKeyFrame = (packet.flags & protocol::FrameFlag::KEY_FRAME) != 0;
        if (isKeyFrame) {
            ++statsIdr_;
            framesSinceIdr = 0;
        } else {
            ++framesSinceIdr;
        }

        if (!firstFrameSent_) {
            firstFrameSent_ = true;
            LogInfo("首帧已发送: %zu 字节, flags=0x%02X%s, pts=%llu us", packet.data.size(),
                    static_cast<unsigned int>(packet.flags), isKeyFrame ? " (IDR)" : "",
                    static_cast<unsigned long long>(packet.ptsUs));
        }

        // 长时间没有关键帧时主动补发 IDR (对端丢帧后可快速恢复)
        if (!isKeyFrame && framesSinceIdr >= idrFrameBudget) {
            framesSinceIdr = 0;
            forceIdr_.store(true);
        }
    }

    // ---- 主循环结束: 优雅退出 ----
    if (stopRequested_.load()) {
        LogInfo("收到退出请求, 正在关闭会话...");
    } else {
        LogError("主循环异常结束, 正在关闭会话...");
    }
    shutdown();
    return fatalError_ ? 2 : 0;
}

// ==================== 统计 ====================

void Session::logStats(int64_t nowUsValue) {
    const int64_t elapsedUs = nowUsValue - statsWindowStartUs_;
    if (elapsedUs < kStatsIntervalUs) {
        return;
    }
    const double seconds = static_cast<double>(elapsedUs) / 1000000.0;
    const double fps = static_cast<double>(statsFrames_) / seconds;
    const double mbps = static_cast<double>(statsBytes_) * 8.0 / seconds / 1000000.0;

    LogInfo("状态: %.1f fps, %.2f Mbps, 累计 %llu 帧 (IDR %llu, 跳过静态帧 %llu), "
            "输入事件 %llu, 编码器%s, 链路%s",
            fps, mbps, static_cast<unsigned long long>(statsTotalFrames_),
            static_cast<unsigned long long>(statsIdr_),
            static_cast<unsigned long long>(statsSkipped_),
            static_cast<unsigned long long>(inputEventCount_.load()),
            encoder_->IsInitialized() ? "正常" : "未初始化", linkUp_.load() ? "正常" : "断开");

    // 分段耗时 (本次统计窗口内的平均值), 用于定位帧率瓶颈
    {
        const double acqAvg = profAcquireCount_ ? (profAcquireUs_ / 1000.0 / profAcquireCount_) : 0.0;
        const double encAvg = profEncodeCount_ ? (profEncodeUs_ / 1000.0 / profEncodeCount_) : 0.0;
        const double sndAvg = profSendCount_ ? (profSendUs_ / 1000.0 / profSendCount_) : 0.0;
        LogInfo("  耗时: 采集等待 %.1fms(n=%llu), 编码 %.2fms(n=%llu), 发送 %.2fms(n=%llu), "
                "节拍等待 %.2fms(n=%llu)",
                acqAvg, static_cast<unsigned long long>(profAcquireCount_), encAvg,
                static_cast<unsigned long long>(profEncodeCount_), sndAvg,
                static_cast<unsigned long long>(profSendCount_),
                profPaceWaitCount_ ? (profPaceWaitUs_ / 1000.0 / profPaceWaitCount_) : 0.0,
                static_cast<unsigned long long>(profPaceWaitCount_));
    }
    // ---- 端到端延迟估计 (A6): PC 段(编码+发送) + 链路(RTT/2) + Android 段(渲染) ----
    // 三段来自不同时钟域, 只能分段测量求和; P95 用 Android 段的 P95 近似。
    {
        const double pcMs =
            (profEncodeCount_ ? (profEncodeUs_ / 1000.0 / profEncodeCount_) : 0.0) +
            (profSendCount_ ? (profSendUs_ / 1000.0 / profSendCount_) : 0.0);
        const double linkMs = rttSeen_.load() ? (rttEmaUs_.load() / 2000.0) : 0.0;
        const double aP50Ms = peerDecodeP50Us_.load() / 1000.0;
        const double aP95Ms = peerDecodeP95Us_.load() / 1000.0;
        LogInfo("  延迟: PC段(编码+发送) %.1fms + 链路(RTT/2) %.1fms + 解码 P50 %.1fms / "
                "P95 %.1fms => 端到端估计 %.0f / %.0f ms (P50/P95), 对端队列 %u, 对端累计丢帧 %u",
                pcMs, linkMs, aP50Ms, aP95Ms,
                pcMs + linkMs + aP50Ms, pcMs + linkMs + aP95Ms,
                static_cast<unsigned>(peerQueueDepth_.load()),
                static_cast<unsigned>(peerDroppedFrames_.load()));
    }

    profAcquireUs_ = 0;
    profAcquireCount_ = 0;
    profEncodeUs_ = 0;
    profEncodeCount_ = 0;
    profSendUs_ = 0;
    profSendCount_ = 0;
    profPaceWaitUs_ = 0;
    profPaceWaitCount_ = 0;

    statsFrames_ = 0;
    statsSkipped_ = 0;
    statsBytes_ = 0;
    statsWindowStartUs_ = nowUsValue;
}

// ==================== 控制消息处理 (transport worker 线程) ====================

void Session::onControlMessage(protocol::CtrlMsgType type, const uint8_t* data,
                               uint16_t length) {
    // 注意: data 指向【完整控制帧】(含 3 字节头), length 是完整帧长度,
    // 与 codec::decodeXxx() 的输入要求一致; 指针仅在回调期间有效, 不可保存。
    if (data == nullptr || length < sizeof(protocol::CtrlHeader)) {
        return;
    }

    switch (type) {
    case protocol::CtrlMsgType::HANDSHAKE_RESPONSE: {
        protocol::HandshakeResponse response{};
        if (!codec::decodeHandshakeResponse(data, length, response)) {
            LogWarn("解析 HandshakeResponse 失败");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(handshakeMutex_);
            handshakeResponse_ = response;
            handshakeReceived_ = true;
        }
        handshakeCv_.notify_all();
        break;
    }

    case protocol::CtrlMsgType::REQUEST_IDR:
        // 下一帧强制 IDR (主线程在 Encode 前 exchange 该标志)
        LogInfo("收到 IDR 请求, 下一帧强制关键帧");
        forceIdr_.store(true);
        // 同时补发 SPS/PPS: 对端解码器若是在流开始后才就绪, 初始配置帧已错过,
        // 仅有 IDR 无法初始化 H.265 解码器 (无输出帧 -> 黑屏)。
        requestConfigFrameOnIdr_.store(true);
        break;

    case protocol::CtrlMsgType::HEARTBEAT: {
        // 只记录对端心跳, **绝不回发**。
        // 历史上这里会回发一次心跳, 而 Android 端也回发, 两端互为"回执的回执",
        // 形成不衰减的心跳回声, 占满控制通道并与视频帧抢 sendMutex_。
        // 两端各自有周期性心跳线程, 收到对方心跳只需刷新"对端存活"状态即可。
        protocol::Heartbeat peerHeartbeat{};
        if (codec::decodeHeartbeat(data, length, peerHeartbeat)) {
            peerHeartbeatSeen_.store(true);
            peerLastHeartbeatMs_.store(peerHeartbeat.timestamp);
            // A6: direction=2 是对端对我方心跳的回显 (timestamp 为我方发送时的
            // GetTickCount64 值), 差值即 RTT; 以 EMA (alpha=1/4) 平滑。
            if (peerHeartbeat.direction == 2) {
                const uint64_t now = nowUptimeMs();
                if (now >= peerHeartbeat.timestamp) {
                    const uint64_t rttUs = (now - peerHeartbeat.timestamp) * 1000ULL;
                    const uint64_t prev =
                        rttSeen_.load() ? rttEmaUs_.load() : rttUs;
                    rttEmaUs_.store(static_cast<uint32_t>((prev * 3 + rttUs) / 4));
                    rttSeen_.store(true);
                }
            }
        }
        break;
    }

    case protocol::CtrlMsgType::ORIENTATION_CHANGE: {
        // Android 端已锁定横屏 (D6), 此消息默认不会到达;
        // 保留分支以维持协议兼容与虚拟屏被动变化场景。
        protocol::OrientationChange change{};
        if (!codec::decodeOrientationChange(data, length, change)) {
            LogWarn("解析 OrientationChange 失败");
            return;
        }
        LogInfo("收到旋转变化: rotation=%u, 对端屏幕 %ux%u -> 重建采集与编码", change.rotation,
                change.screenWidth, change.screenHeight);
        // 恢复: 虚拟屏方向确实会随旋转变化, 必须重建才能匹配帧尺寸
        pendingPipelineRebuild_.store(true);
        forceIdr_.store(true);
        break;
    }

    case protocol::CtrlMsgType::CODEC_FALLBACK: {
        // 平板解码器运行时降级请求 (v0.4.3 阶段三): HEVC 解码器初始化失败,
        // 平板已本地降级 AVC 解码, 请求 PC 端切换编码格式重建编码器。
        protocol::VideoCodec codec = protocol::VideoCodec::H264;
        if (!codec::decodeCodecFallback(data, length, codec)) {
            LogWarn("解析 CodecFallback 失败");
            return;
        }
        if (videoCodec_.load() == codec) {
            LogInfo("收到降级请求但当前已是 %s, 忽略", codecName(codec));
            break;
        }
        LogWarn("收到解码器降级请求: %s -> %s, 将重建编码器",
                codecName(videoCodec_), codecName(codec));
        videoCodec_.store(codec);
        pendingEncoderRebuild_.store(true);
        break;
    }

    case protocol::CtrlMsgType::BITRATE_ADAPT: {
        // 协议未定义该消息的结构体: 约定 payload 前 4 字节为 uint32 小端新码率 (bps)。
        // 负载不足时忽略, 保持当前码率。
        size_t offset = sizeof(protocol::CtrlHeader);  // 跳过帧头, 读的是 payload
        uint32_t bitrate = 0;
        if (!codec::getU32LE(data, length, offset, bitrate) || bitrate == 0) {
            LogWarn("收到 BITRATE_ADAPT 但负载无效 (帧长 %u), 保持当前码率", length);
            return;
        }
        LogInfo("收到码率调整请求: %.2f Mbps (原 %.2f Mbps), 将重建编码器",
                static_cast<double>(bitrate) / 1000000.0,
                static_cast<double>(bitrateBps_) / 1000000.0);
        baseBitrateBps_.store(bitrate);
        healthyStatsStreak_ = 0;
        congestedStreak_ = 0;
        lastDownMs_ = 0;                 // 用户新目标: 解除回升驻留
        lowBitrateSinceMs_ = 0;
        lowBitrateWarned_ = false;
        // 用户改码率同样会触发重建/IDR, 给静默期, 避免把自身扰动当成拥塞
        adaptHoldUntilMs_ = nowUptimeMs() + 20000;
        pendingBitrateBps_.store(bitrate);
        break;
    }

    case protocol::CtrlMsgType::FPS_ADAPT: {
        size_t offset = sizeof(protocol::CtrlHeader);
        uint32_t fps = 0;
        if (!codec::getU32LE(data, length, offset, fps) || fps < 15 || fps > 240) {
            LogWarn("收到 FPS_ADAPT 但负载无效 (帧长 %u, fps=%u)", length, fps);
            return;
        }
        LogInfo("收到帧率调整请求: %u fps (原 %u fps), 将重建编码器",
                fps, opts_.fps);
        pendingFps_.store(fps);
        break;
    }

    case protocol::CtrlMsgType::DISCONNECT:
        LogInfo("收到对端 DISCONNECT, 停止会话");
        requestStop();
        break;

    case protocol::CtrlMsgType::CONFIG_RESPONSE:
        // 协议未定义结构体: 仅确认对端已接受配置
        LogInfo("收到对端 CONFIG_RESPONSE");
        break;

    case protocol::CtrlMsgType::TOUCH_EVENT: {
        inputEventCount_.fetch_add(1);
        protocol::TouchEvent ev{};
        if (!codec::decodeTouchEvent(data, length, ev)) {
            LogWarn("触摸事件解析失败 (帧长 %u)", static_cast<unsigned int>(length));
            break;
        }
        QueuedInputEvent q;
        q.type = type;
        q.touch = ev;
        inputEventQueued(q);
        break;
    }
    case protocol::CtrlMsgType::TOUCH_CANCEL: {
        inputEventCount_.fetch_add(1);
        QueuedInputEvent q;
        q.type = protocol::CtrlMsgType::TOUCH_CANCEL;
        inputEventQueued(q);
        break;
    }
    case protocol::CtrlMsgType::STYLUS_EVENT: {
        inputEventCount_.fetch_add(1);
        protocol::StylusEvent ev{};
        if (!codec::decodeStylusEvent(data, length, ev)) {
            LogWarn("手写笔事件解析失败 (帧长 %u)", static_cast<unsigned int>(length));
            break;
        }
        QueuedInputEvent q;
        q.type = type;
        q.stylus = ev;
        inputEventQueued(q);
        break;
    }
    case protocol::CtrlMsgType::SCROLL_EVENT: {
        inputEventCount_.fetch_add(1);
        protocol::ScrollEvent ev{};
        if (!codec::decodeScrollEvent(data, length, ev)) {
            LogWarn("滚轮事件解析失败 (帧长 %u)", static_cast<unsigned int>(length));
            break;
        }
        QueuedInputEvent q;
        q.type = type;
        q.scroll = ev;
        inputEventQueued(q);
        break;
    }
    case protocol::CtrlMsgType::KEY_EVENT:
        // 键盘注入尚未实现 (需先定义协议负载结构), 仅计数避免静默丢弃
        inputEventCount_.fetch_add(1);
        break;

    case protocol::CtrlMsgType::VIDEO_STATS: {
        // A6: 对端解码侧延迟统计 (每 5s 一条), 存原子量供 logStats 合成端到端估计
        protocol::VideoStats stats{};
        if (codec::decodeVideoStats(data, length, stats)) {
            peerDecodeP50Us_.store(stats.decodeDelayP50Us);
            peerDecodeP95Us_.store(stats.decodeDelayP95Us);
            peerQueueDepth_.store(stats.queueDepth);
            peerDroppedFrames_.store(stats.droppedFrames);

            // ---- Phase C: 码率自适应闭环 (带静默期/滞回, 防自激振荡) ----
            // 真机日志实证: 原实现回升后 5s 内又被下调, 形成 15~20s 的升降循环。
            // 根因是"改码率 -> 重建编码器 + 强制 IDR -> 大关键帧灌满对端队列 ->
            // 下一条统计判定拥塞 -> 再降"。以下四条约束切断该正反馈:
            //   1) 变更后 20s/15s 静默期, 忽略重建与 IDR 造成的瞬时尖峰;
            //   2) 连续 2 个周期 (10s) 拥塞才下调;
            //   3) 下调后 60s 内禁止回升;
            //   4) 长期低于目标时告警一次。
            if (!adaptDroppedBaselineInit_ || stats.droppedFrames < prevAdaptDroppedFrames_) {
                prevAdaptDroppedFrames_ = stats.droppedFrames;
                adaptDroppedBaselineInit_ = true;
                healthyStatsStreak_ = 0;
                congestedStreak_ = 0;
            } else {
                const uint32_t deltaDropped = stats.droppedFrames - prevAdaptDroppedFrames_;
                prevAdaptDroppedFrames_ = stats.droppedFrames;

                const uint32_t current = bitrateBps_;
                const uint32_t maxBps = baseBitrateBps_.load();
                const uint32_t minBps = std::max<uint32_t>(4000000u, maxBps / 4u);
                const uint64_t nowMs = nowUptimeMs();

                if (nowMs < adaptHoldUntilMs_) {
                    // 静默期: 统计受上一次变更的残余影响, 不参与决策
                    healthyStatsStreak_ = 0;
                    congestedStreak_ = 0;
                } else {
                    const bool congested =
                        (deltaDropped > 0 || stats.queueDepth >= 4);

                    if (congested) {
                        healthyStatsStreak_ = 0;
                        ++congestedStreak_;
                        // 需连续 2 个周期确认, 避免单次抖动误判
                        if (congestedStreak_ >= 2 && current > minBps &&
                            pendingBitrateBps_.load() == 0) {
                            uint32_t nextBps = (current * 3u / 4u / 1000000u) * 1000000u;
                            if (nextBps < minBps) {
                                nextBps = minBps;
                            }
                            if (nextBps + 1000000u <= current) {
                                LogInfo("码率自适应下调: %.2f -> %.2f Mbps "
                                        "(新增丢帧=%u, 对端队列=%u, 连续拥塞 %u 周期)",
                                        static_cast<double>(current) / 1000000.0,
                                        static_cast<double>(nextBps) / 1000000.0,
                                        deltaDropped,
                                        static_cast<unsigned>(stats.queueDepth),
                                        congestedStreak_);
                                pendingBitrateBps_.store(nextBps);
                                adaptHoldUntilMs_ = nowMs + 20000;  // 变更后静默 20s
                                lastDownMs_ = nowMs;
                                congestedStreak_ = 0;
                            }
                        }
                    } else {
                        congestedStreak_ = 0;
                        const bool healthy =
                            (stats.queueDepth <= 1 && stats.decodeDelayP95Us < 80000u);
                        if (healthy) {
                            ++healthyStatsStreak_;
                        } else {
                            healthyStatsStreak_ = 0;
                        }
                        // 回升: 连续 3 个健康周期, 且距上次下调 >= 60s (驻留),
                        // 目标值取自用户设定 (baseBitrateBps_)
                        const bool holdOk =
                            (lastDownMs_ == 0 || nowMs - lastDownMs_ >= 60000);
                        if (current < maxBps && healthyStatsStreak_ >= 3 && holdOk &&
                            pendingBitrateBps_.load() == 0) {
                            healthyStatsStreak_ = 0;
                            const uint32_t step =
                                std::max<uint32_t>(2000000u, maxBps / 8u);
                            uint32_t nextBps = std::min(maxBps, current + step);
                            nextBps = (nextBps / 1000000u) * 1000000u;
                            if (nextBps > maxBps) {
                                nextBps = maxBps;
                            }
                            if (nextBps >= current + 1000000u) {
                                LogInfo("码率自适应回升: %.2f -> %.2f Mbps "
                                        "(连续健康 3 周期, 目标 %.2f Mbps)",
                                        static_cast<double>(current) / 1000000.0,
                                        static_cast<double>(nextBps) / 1000000.0,
                                        static_cast<double>(maxBps) / 1000000.0);
                                pendingBitrateBps_.store(nextBps);
                                adaptHoldUntilMs_ = nowMs + 15000;
                            }
                        }
                    }

                    // ---- 长期达不到目标: 告警一次 (用户可见的"实在不行"提示) ----
                    if (current * 10u < maxBps * 7u) {   // 当前 < 目标 70%
                        if (lowBitrateSinceMs_ == 0) {
                            lowBitrateSinceMs_ = nowMs;
                        } else if (!lowBitrateWarned_ &&
                                   nowMs - lowBitrateSinceMs_ >= 60000) {
                            lowBitrateWarned_ = true;
                            LogWarn("码率自适应已持续 60s 低于目标: 当前 %.1f / 目标 %.1f Mbps。"
                                    "可能受平板解码能力或 USB 链路限制; 若画面仍不流畅, "
                                    "建议降低分辨率或调低 --bitrate 目标值",
                                    static_cast<double>(current) / 1000000.0,
                                    static_cast<double>(maxBps) / 1000000.0);
                        }
                    } else {
                        lowBitrateSinceMs_ = 0;
                        lowBitrateWarned_ = false;
                    }
                }
            }
        }
        break;
    }

    default:
        LogWarn("收到未知控制消息: 0x%02X (帧长 %u)", static_cast<unsigned int>(type),
                length);
        break;
    }
}

// ==================== 链路状态回调 (transport worker 线程) ====================

void Session::onLinkState(TransportBackend::State state, const char* reason) {
    LogInfo("传输状态: %s (%s)", transportStateName(state),
            reason != nullptr ? reason : "");

    switch (state) {
    case TransportBackend::State::Connected:
        // 每次进入 Connected 都视为新链路的开始 (首次连接时会被 start() 的
        // 握手流程消费; 断线重连后由主循环重新握手)
        linkUp_.store(true);
        needsHandshake_.store(true);
        linkCv_.notify_all();
        break;

    case TransportBackend::State::Reconnecting:
        // 断线: 暂停采集 (主循环会等待 linkUp_), 并中止在途的握手等待
        linkUp_.store(false);
        {
            std::lock_guard<std::mutex> lock(handshakeMutex_);
            handshakeReceived_ = false;
        }
        handshakeCv_.notify_all();
        linkCv_.notify_all();
        break;

    case TransportBackend::State::Disconnected:
        linkUp_.store(false);
        {
            std::lock_guard<std::mutex> lock(handshakeMutex_);
            handshakeReceived_ = false;
        }
        handshakeCv_.notify_all();
        linkCv_.notify_all();
        break;

    case TransportBackend::State::Connecting:
        linkUp_.store(false);
        break;
    }
}

// ==================== 心跳线程 ====================

void Session::heartbeatLoop() {
    std::unique_lock<std::mutex> lock(heartbeatMutex_);
    while (!stopRequested_.load()) {
        heartbeatCv_.wait_for(lock, std::chrono::milliseconds(kHeartbeatIntervalMs),
                              [this] { return stopRequested_.load(); });
        if (stopRequested_.load()) {
            break;
        }
        if (!linkUp_.load()) {
            continue;  // 链路断开时不发心跳
        }
        if (!sendHeartbeat()) {
            // 失败通常意味着链路已断, 由状态回调负责重连
            LogWarn("心跳发送失败");
        }
    }
}

// ==================== 退出 ====================

void Session::requestStop() {
    // 仅置标志 + 唤醒, 绝不阻塞 (可能由 ConsoleCtrlHandler 或 worker 线程调用)
    stopRequested_.store(true);
    heartbeatCv_.notify_all();
    linkCv_.notify_all();
    handshakeCv_.notify_all();
}

void Session::shutdown() {
    if (shutdownDone_) {
        return;
    }
    shutdownDone_ = true;

    // 0. 置停止标志, 避免收尾期间还有线程尝试发送
    stopRequested_.store(true);

    // 1. 停止心跳线程
    heartbeatCv_.notify_all();
    if (heartbeatThread_.joinable()) {
        heartbeatThread_.join();
    }

    // 2. Flush 编码器: 输出队列剩余码流 (末包带 END_OF_STREAM 标志)
    if (encoder_->IsInitialized() && transport_.isConnected()) {
        std::vector<encoder::EncodedPacket> tail;
        if (encoder_->Flush(tail)) {
            uint64_t sentPackets = 0;
            for (const encoder::EncodedPacket& packet : tail) {
                if (packet.data.empty()) {
                    continue;
                }
                if (transport_.sendVideoFrame(packet.ptsUs, packet.flags,
                                              packet.data.data(),
                                              static_cast<uint32_t>(packet.data.size()))) {
                    ++sentPackets;
                }
            }
            if (sentPackets > 0) {
                LogInfo("已冲刷编码器: 发送 %llu 个尾部码流包",
                        static_cast<unsigned long long>(sentPackets));
            }
        } else {
            LogWarn("冲刷编码器失败: %s", encoder_->GetLastErrorText());
        }
    }

    // 3. 发送 DISCONNECT (该消息无负载, payload 长度 0)
    if (transport_.isConnected()) {
        if (transport_.sendControlMessage(protocol::CtrlMsgType::DISCONNECT, nullptr, 0)) {
            LogInfo("已发送 DISCONNECT");
        } else {
            LogWarn("发送 DISCONNECT 失败");
        }
    }

    // 4. 断开 USB (停止 worker 线程并释放 WinUSB)
    transport_.disconnect();

    // 5. 释放输入注入器 (取消悬挂触点 + 销毁合成笔设备)
    if (inputInjectorReady_) {
        inputInjector_.CancelAllTouches();
        inputInjector_.Shutdown();
        inputInjectorReady_ = false;
    }

    // 6. 释放编码器与采集 (顺序: 编码器先于采集设备)
    encoder_.reset();
    capture_.ReleaseFrame();
    capture_.Shutdown();

    LogInfo("会话已关闭 (累计发送 %llu 帧)",
            static_cast<unsigned long long>(statsTotalFrames_));
}

} // namespace app
} // namespace uss
