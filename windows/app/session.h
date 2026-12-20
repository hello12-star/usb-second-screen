/**
 * USB Second Screen - 会话编排层 (Session)
 *
 * 职责: 把已有的三大模块串成一个可运行的会话:
 *   capture/   DXGI Desktop Duplication 采集 (ID3D11Texture2D)
 *   encoder/   NVENC 硬件编码 (H.265 / H.264)
 *   transport/ WinUSB + AOA 双通道传输 (视频 Bulk OUT / 控制 Bulk IN+OUT)
 *
 * 会话流程:
 *   采集初始化 -> transport.connect -> 发 HandshakeRequest -> 等 HandshakeResponse
 *     -> 按响应 supportsH265 选编码格式 -> encoder.Initialize(复用采集的 D3D11 设备)
 *     -> 发 VideoConfig + VPS/SPS/PPS 配置帧 -> 强制首帧 IDR
 *     -> 主循环: AcquireFrame -> Encode -> sendVideoFrame -> ReleaseFrame
 *
 * 支持的控制消息:
 *   REQUEST_IDR        下一帧强制关键帧
 *   HEARTBEAT          立即回发 Heartbeat
 *   ORIENTATION_CHANGE 重建采集 + 编码 (分辨率可能变化), 重发 VideoConfig
 *   BITRATE_ADAPT      调整码率 (重建编码器)
 *   DISCONNECT         停止会话
 *
 * 断线重连: setStateHandler 监听传输状态, 断线时暂停采集, 重连后重新握手并重建编码器。
 * 优雅退出: requestStop() -> Flush 编码器 -> 发 DISCONNECT -> disconnect USB。
 *
 * 线程模型:
 *   - 采集/编码类均非线程安全, 只允许在 run() 所在的主线程访问;
 *   - 控制消息与状态回调运行在 transport worker 线程, 只做解析与置原子标志;
 *   - 心跳线程独立, 每 2 秒发一次 Heartbeat;
 *   - requestStop() 可从任意线程调用 (只置标志 + 唤醒)。
 */

#pragma once

// 本层必须带 NVENC 编码模块一起构建 (USS_ENABLE_NVENC=OFF 时编译会缺符号)
#if defined(USS_ENABLE_NVENC) && (USS_ENABLE_NVENC == 0)
#  error "app 会话编排层依赖 NVENC 编码模块, 请使用 -DUSS_ENABLE_NVENC=ON 构建"
#endif

// 目标系统: Windows 10。必须在任何 Windows 头文件之前定义:
//   - Desktop Duplication 需要 DXGI 1.2 (Windows 8+)
//   - 本层使用 GetTickCount64 (Vista+, 受 _WIN32_WINNT >= 0x0600 保护)
#ifndef _WIN32_WINNT
#  define _WIN32_WINNT 0x0A00
#endif

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// 采集 / 编码 / 传输 / 输入模块 (相对路径包含, 不依赖 CMake include 目录设置)
#include "../capture/dxgi_capture.h"
#include "../encoder/encoder.h"
#include "../input/input_injector.h"
#include "../transport/protocol_codec.h"

// ---------------------------------------------------------------------------
// 传输后端选择
//   USS_USE_ADB_TRANSPORT = 1 (默认): ADB 隧道 (adb reverse + localhost TCP)
//   USS_USE_ADB_TRANSPORT = 0        : AOA 配件模式 (WinUSB, 需替换设备驱动)
//
// 为什么默认 ADB:
//   AOA 要求设备接口由 WinUSB 接管才能发控制请求, 但 Android 设备插入 Windows 后
//   系统会自动绑定 MTP/WPD 驱动, WinUsb_Initialize 返回 ERROR_NOT_SUPPORTED(50),
//   AOA 握手在第一步即失败。实测 OPPO Pad 3 (WUDFWpdMtp) 即如此。
//   ADB 隧道不影响 MTP、不换驱动, 且同样只走 USB 数据线。
// ---------------------------------------------------------------------------
#ifndef USS_USE_ADB_TRANSPORT
#  define USS_USE_ADB_TRANSPORT 1
#endif

#if USS_USE_ADB_TRANSPORT
#  include "../transport/tcp_transport.h"
#else
#  include "../transport/usb_transport.h"
#endif

namespace uss {
namespace app {

// 传输层类型别名: 两种后端接口一致, 切换只需改上面的宏
#if USS_USE_ADB_TRANSPORT
using TransportBackend = transport::TcpTransport;
#else
using TransportBackend = transport::UsbTransport;
#endif

// ==================== 日志与字符串工具 ====================

// 带本地时间戳前缀输出到 stdout (中文日志, 需控制台 UTF-8 代码页)
void LogInfo(const char* fmt, ...);
void LogWarn(const char* fmt, ...);
void LogError(const char* fmt, ...);

// 宽字符 <-> UTF-8 转换 (显示器设备名是 wstring, 命令行参数按 UTF-8 处理)
std::string ToUtf8(const std::wstring& text);
std::wstring FromUtf8(const std::string& text);

// ==================== 会话参数 ====================

// 编码格式偏好
enum class CodecPreference : uint8_t {
    Auto = 0,  // 优先 H.265, 对端不支持则回退 H.264
    H265 = 1,  // 强制 H.265
    H264 = 2,  // 强制 H.264
};

struct SessionOptions {
    std::wstring monitorName;         // 采集目标显示器设备名 (如 \\.\DISPLAY47); 空 = 主显示器
    std::wstring deviceSerial;        // 目标 Android 设备序列号 (空 = 取首个在线设备)
    uint32_t fps = 60;                // 目标帧率
    // 以下默认值为实测调优结果 (2560x1440 @60fps 场景):
    //   40Mbps: 光标/文字的细节在编码后仍清晰 (20M 时高动态内容易块效应)
    //   P1    : 编码最快, 为高负载留余量 (P2 单帧耗时约 +40%)
    //   GOP30 : 关键帧更密, 丢包/拖动窗口造成的残影最多持续 0.5 秒
    //   (NVENC 路径); 核显 (VPL) 路径 IDR 成本更高, 未显式指定 --gop 时
    //   会话层按后端改用 GOP120 (initEncoder, 见 gopLengthExplicit)
    uint32_t bitrateBps = 40000000;   // CBR 目标码率 (bps)
    uint32_t gopLength = 30;          // IDR 间隔 (帧数)
    bool gopLengthExplicit = false;   // 用户是否显式传过 --gop (main.cpp 维护)
    uint32_t presetLevel = 1;         // 质量预设 1..4 (NVENC->P1..P4; QSV->按能力映射)
    CodecPreference codec = CodecPreference::Auto;
    // 编码后端选择 (v0.4): auto = 先 NVENC 后 QSV; nvenc/qsv 强制指定
    encoder::Backend encoderBackend = encoder::Backend::Auto;
    // 把鼠标指针合成进视频帧。开启后光标与画面严格同帧, 不会出现
    // "叠加层与视频不同步"导致的闪烁/错位。
    bool cursorOverlay = true;
    // v0.4.2: 画面填充方式, 经 CONFIG_VIDEO 下发到平板端显示层。
    // 1 = FILL 铺满 (默认); 0 = FIT 按主屏比例 letterbox
    uint8_t fillMode = 1;
};

// ==================== 会话 ====================

class Session {
public:
    Session();
    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // 启动会话: 采集初始化 -> USB 连接 -> 握手 -> 编码器初始化 -> 下发 VideoConfig
    // (成功返回后启动心跳线程, 调用方应随后进入 run() 主循环)
    bool start(const SessionOptions& options, std::string* error = nullptr);

    // 主循环: 采集 -> 编码 -> 发送; 返回进程退出码 (0 = 正常退出)
    int run();

    // 请求退出: 任意线程可调用 (仅置标志 + 唤醒), 供 SetConsoleCtrlHandler 使用
    void requestStop();

    bool isRunning() const { return started_ && !stopRequested_.load(); }

private:
    // ---- transport 回调 (transport worker 线程) ----
    void onControlMessage(protocol::CtrlMsgType type, const uint8_t* data, uint16_t length);
    void onLinkState(TransportBackend::State state, const char* reason);

    // ---- 初始化与重建 ----
    bool initCapture(std::string* error);
    bool initEncoder(std::string* error);
    // recreateCapture=true 重建采集 + 编码; false 只重建编码器 (码率/编码格式变化)
    bool rebuildPipeline(bool recreateCapture, std::string* error);

    // ---- 握手 ----
    bool performHandshake(std::string* error);
    bool sendHandshakeRequest();
    void selectCodec(uint8_t supportsH265);

    // ---- 发送 ----
    bool sendCtrlFrame(protocol::CtrlMsgType type, const std::vector<uint8_t>& fullFrame);
    bool sendHeartbeat();
    void sendVideoConfig();
    bool sendEncoderConfigFrame();

    // ---- 线程 / 统计 / 收尾 ----
    void heartbeatLoop();
    void shutdown();
    void logStats(int64_t nowUsValue);

    SessionOptions opts_;
    capture::CaptureConfig captureConfig_;

    capture::DxgiCapture capture_;
    std::unique_ptr<encoder::IEncoder> encoder_;   // 所选后端 (NVENC/QSV)
    std::string encoderBackendName_;               // 当前后端名 (日志/诊断)
    TransportBackend transport_;

    bool started_ = false;       // start() 成功
    bool shutdownDone_ = false;  // shutdown() 幂等标记
    bool fatalError_ = false;    // 主循环因致命错误退出
    bool firstFrameSent_ = false;

    // ---- 跨线程标志 ----
    std::atomic<bool> stopRequested_{false};        // 请求退出 (Ctrl+C / 对端 DISCONNECT)
    std::atomic<bool> linkUp_{false};               // USB 链路是否可收发
    std::atomic<bool> needsHandshake_{true};        // 需要 (重新) 握手
    std::atomic<bool> forceIdr_{false};             // 下一帧强制 IDR
    std::atomic<bool> requestConfigFrameOnIdr_{false}; // 收到 REQUEST_IDR 时补发 SPS/PPS
    std::atomic<bool> pendingEncoderRebuild_{false}; // 只需重建编码器 (码率/编码格式变化)
    std::atomic<bool> pendingPipelineRebuild_{false}; // 需重建采集 + 编码 (旋转/分辨率变化)
    std::atomic<uint32_t> pendingBitrateBps_{0};    // 待生效码率 (0 = 无请求)
    std::atomic<uint32_t> pendingFps_{0};           // 待生效帧率 (0 = 无请求)
    std::atomic<bool> peerHeartbeatSeen_{false};    // 是否收到过对端心跳
    std::atomic<uint64_t> peerLastHeartbeatMs_{0};  // 对端最近心跳时间戳 (对端时钟)

    // ---- 端到端延迟标定 (A6) ----
    std::atomic<uint32_t> rttEmaUs_{0};             // 心跳回显 RTT 的 EMA (us)
    std::atomic<bool> rttSeen_{false};              // 是否收到过回显心跳 (direction=2)
    std::atomic<uint32_t> peerDecodeP50Us_{0};      // Android 渲染延迟 P50 (us)
    std::atomic<uint32_t> peerDecodeP95Us_{0};      // Android 渲染延迟 P95 (us)
    std::atomic<uint32_t> peerQueueDepth_{0};       // Android 解码输入队列深度 (帧)
    std::atomic<uint32_t> peerDroppedFrames_{0};    // Android 累计丢帧

    // ---- 码率自适应闭环 (worker 线程基于 VIDEO_STATS 评估) ----
    // 防自激振荡 (2026-11-30 真机日志实证: 回升后 5s 内又被下调):
    //  1) 每次变更后进入静默期, 忽略重建/IDR 造成的瞬时拥塞;
    //  2) 连续 2 个统计周期 (10s) 拥塞才下调;
    //  3) 下调后 60s 内不允许回升;
    //  4) 长期低于目标时输出一次警告 (而非无限静默降速)。
    std::atomic<uint32_t> baseBitrateBps_{0};       // 用户设定的目标码率上限
    bool adaptDroppedBaselineInit_ = false;
    uint32_t prevAdaptDroppedFrames_ = 0;
    uint32_t healthyStatsStreak_ = 0;               // 连续健康周期数 (回升用)
    uint32_t congestedStreak_ = 0;                  // 连续拥塞周期数 (下调用)
    uint64_t adaptHoldUntilMs_ = 0;                 // 变更后静默期截止 (uptime ms)
    uint64_t lastDownMs_ = 0;                       // 上次下调时刻 (回升驻留用)
    uint64_t lowBitrateSinceMs_ = 0;                // 低于目标的起始时刻 (0=正常)
    bool lowBitrateWarned_ = false;                 // 本次低码率是否已告警

    std::mutex linkMutex_;
    std::condition_variable linkCv_;

    // ---- 握手响应 (transport worker 线程写入) ----
    std::mutex handshakeMutex_;
    std::condition_variable handshakeCv_;
    bool handshakeReceived_ = false;
    protocol::HandshakeResponse handshakeResponse_{};

    // ---- 已协商的会话参数 ----
    // videoCodec_: 主线程写 (selectCodec) / transport worker 写 (CODEC_FALLBACK),
    // 双方读。枚举底层为 uint8_t, 用 atomic 消除数据竞争 (审查确认);
    // 读写点统一 .load()/.store(), 无复合操作不涉及原子序问题。
    std::atomic<protocol::VideoCodec> videoCodec_{protocol::VideoCodec::H265};
    uint32_t videoWidth_ = 0;    // 采集源/上报宽度
    uint32_t videoHeight_ = 0;
    uint32_t encoderWidth_ = 0;  // 编码器当前配置的分辨率 (用于检测变化)
    uint32_t encoderHeight_ = 0;
    std::atomic<uint32_t> bitrateBps_{0};    // 编码器当前生效码率 (主线程写 / worker 线程读日志)

    // ---- 管线重建防抖 (防止分辨率抖动导致无限重建) ----
    // 旋转后 DXGI_OUTPUT_DESC 尺寸不变但纹理已旋转, 若以缓存尺寸判断会永远不等。
    // 这里记录上次重建的目标尺寸与时间, 在冷却窗口内对同一目标只重建一次。
    uint32_t lastRebuildWidth_ = 0;
    uint32_t lastRebuildHeight_ = 0;
    int64_t lastRebuildMs_ = 0;
    static constexpr int64_t kRebuildCooldownMs = 1500;

    // ---- 心跳线程 ----
    std::thread heartbeatThread_;
    std::mutex heartbeatMutex_;
    std::condition_variable heartbeatCv_;

    // ---- 统计 (仅主线程写) ----
    uint64_t statsFrames_ = 0;      // 本统计窗口内发送帧数
    uint64_t statsSkipped_ = 0;     // 本统计窗口内跳过的静态帧数
    uint64_t statsBytes_ = 0;       // 本统计窗口内发送字节数
    uint64_t statsIdr_ = 0;         // 累计 IDR 帧数
    uint64_t statsTotalFrames_ = 0; // 累计发送帧数
    int64_t statsWindowStartUs_ = 0;
    int64_t sessionStartUs_ = 0;    // 会话主循环进入时刻 (启动黑屏对策: 2s 内静态帧也编码)

    // ---- 帧率上限保护 (见主循环注释) ----
    // 采集层在 120Hz 屏上可跑 86fps, 但平板解码+刷新锁在 60fps,
    // 多出的帧会导致平板输入队列溢出, 丢 P 帧 -> H.265 参考链断裂 -> 花屏。
    //
    // 节拍器改为「绝对截止时刻」: 下一帧最早在 nextEmitUs_ 发出, 每次 +interval,
    // 不随编码/发送耗时漂移。与旧的「时间槽取整」相比, 绝不会因为一帧略早
    // 落入上一个槽就整槽丢掉 (旧方案实测 40-50fps)。
    uint32_t targetFps_ = 60;        // 目标帧率 (来自 --fps)
    int64_t nextEmitUs_ = 0;         // 下一帧最早发出时刻 (0 = 尚未开始)
    int64_t profPaceWaitUs_ = 0;     // 节拍器等待累计 (us, 诊断)
    uint64_t profPaceWaitCount_ = 0; // 节拍器等待次数 (诊断)

    // ---- 分段耗时剖析 (定位帧率瓶颈; 仅主线程写) ----
    int64_t profAcquireUs_ = 0;      // 采集等待累计 (us)
    uint64_t profAcquireCount_ = 0;
    int64_t profEncodeUs_ = 0;       // 编码累计 (us)
    uint64_t profEncodeCount_ = 0;
    int64_t profSendUs_ = 0;         // 发送累计 (us)
    uint64_t profSendCount_ = 0;
    std::atomic<uint64_t> inputEventCount_{0};  // 输入类控制消息计数 (worker 线程写)

    // ---- 输入注入 (Win32 要求注入与 Initialize 同线程 -> 只在主线程调用) ----
    // worker 线程解析出的输入事件放入队列, 主循环每轮取出并注入。
    struct QueuedInputEvent {
        protocol::CtrlMsgType type = protocol::CtrlMsgType::TOUCH_EVENT;
        protocol::TouchEvent touch{};
        protocol::StylusEvent stylus{};
        protocol::ScrollEvent scroll{};
    };
    std::mutex inputQueueMutex_;
    std::deque<QueuedInputEvent> inputQueue_;
    input::InputInjector inputInjector_;   // 主线程独占
    bool inputInjectorReady_ = false;      // Initialize 成功标志

    void drainInputQueue();                // 主线程: 取出并注入队列中的输入事件
    void inputEventQueued(const QueuedInputEvent& ev);  // worker 线程: 入队
};

} // namespace app
} // namespace uss
