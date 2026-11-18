/**
 * USB Second Screen - TCP (ADB 隧道) 传输层
 *
 * 背景: AOA 方案在部分设备上失败 (重枚举失败 / 厂商 ROM 拦截)。本层把同样的
 * 协议帧改走 "本机回环 TCP + adb reverse" 隧道, 即:
 *
 *   Windows 监听 127.0.0.1:27183 (视频) / 127.0.0.1:27184 (控制)
 *        ↓  adb reverse tcp:27183 tcp:27183 (由 AdbBridge 执行)
 *   Android 连接自己的 127.0.0.1:27183 / 27184
 *        ↓  adb (USB 线) 转发
 *
 * 全程不经局域网、不需要两端同一 WiFi、不需要 root; 只要求 "USB 调试" 已授权。
 *
 * 双通道设计 (与 UsbTransport 语义一一对应):
 *   视频通道: 独立 TCP 连接, 本端只 send —— sendVideoFrame()
 *   控制通道: 独立 TCP 连接, 双向     —— sendControlMessage() / ControlHandler 回调
 *
 * 线格式与 AOA 方案**完全一致** (见 uss_protocol.h / protocol_codec.h):
 *   视频帧: [PTS(8B)] [Flags(1B)] [Size(4B)] [Payload]
 *   控制帧: [Type(1B)] [Length(2B, LE)] [Payload]
 * 因此 Android 侧只需换 "读哪里", 帧解析逻辑可完全复用。
 *
 * 线程模型 (与 UsbTransport 保持同构, 便于 session.cpp 迁移):
 *   - connect() 在**调用方线程**完成首次连接 (绑定监听 -> adb reverse -> 等两路
 *     连接到达), 失败原因直接返回给调用方;
 *   - 单一 worker 线程: 控制通道读循环 + 断线重连 (重新 adb reverse + 重新 accept);
 *   - 发送接口在调用线程执行, 按通道各自加锁串行化; 失败路径只置位 + 唤醒状态,
 *     不做任何线程 join, 杜绝并发 join 死锁 (该结论与 usb_transport.cpp 一致)。
 *
 * 与 UsbTransport::Config 的差异 (session.cpp 迁移时必须改):
 *   - 没有 devicePath / accessoryInfo / preferredPid / 端点地址这些 USB 专有字段;
 *   - 新增 adb (AdbBridge::Config: adb 路径 / 端口 / 设备序列号);
 *   - connectTimeoutMs 语义变为 "等待 Android 建立两路连接的上限" (默认 30000)。
 */

#pragma once

#if !defined(_WIN32)
#  error "uss::transport 仅支持 Windows 平台 (Winsock: ws2_32)"
#endif

// 目标系统: Windows 7+ (GetTickCount64 等需要 _WIN32_WINNT >= 0x0600)。
// 与 aoa_host.h 一致用 #ifndef 保护, 避免与上层 (session.h 的 0x0A00) 冲突。
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#  define _WIN32_WINNT 0x0601
#endif
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "adb_bridge.h"

// windows.h (wincon.h) 的 KEY_EVENT 宏与 uss_protocol.h 枚举成员冲突, 先解除
#ifdef KEY_EVENT
#  undef KEY_EVENT
#endif
#include "uss_protocol.h"

namespace uss {
namespace transport {

class TcpTransport {
public:
    // 传输层状态 (与 UsbTransport::State 完全同名同义, 便于 session.cpp 直接替换)
    enum class State {
        Disconnected,  // 未连接
        Connecting,    // 首次连接中 (绑定监听 / adb reverse / 等对端连接)
        Connected,     // 两路连接均已建立, 可收发
        Reconnecting,  // 断线后自动重连中
    };

    // 控制消息回调 (worker 读线程触发; data 指向**完整控制帧**, 生命周期仅限回调期间)
    using ControlHandler =
        std::function<void(protocol::CtrlMsgType, const uint8_t*, uint16_t)>;
    // 状态变化回调 (在触发状态变化的线程上调用)
    using StateHandler = std::function<void(State, const char*)>;

    struct Config {
        AdbBridge::Config adb;          // adb 路径 / 端口 / 设备序列号
        DWORD connectTimeoutMs = 30000; // 等待 Android 建立两路连接的上限
        bool autoReconnect = true;      // 断线自动重连 (会重新执行 adb reverse)

        // ---- 以下为在任务书要求之外补充的可调项 (均有默认值, 不影响既有写法) ----
        DWORD reconnectIntervalMs = 1000;  // 每次重连尝试之间的间隔
        DWORD sendTimeoutMs = 2000;        // 单次 send 的阻塞上限 (超时即判定会话失败)
    };

    TcpTransport();
    ~TcpTransport();

    TcpTransport(const TcpTransport&) = delete;
    TcpTransport& operator=(const TcpTransport&) = delete;

    // 建立连接: 绑定监听 -> 执行 adb reverse -> 等待视频/控制两路连接都到达 -> 启动 worker
    // 首次连接失败直接返回 false 并给出原因; 之后断线由 worker 自动重连
    bool connect(const Config& config, std::string* error = nullptr);

    // 主动断开 (停止 worker, 关闭全部 socket, 移除 reverse 映射, WSACleanup)
    void disconnect();

    // 发送视频帧: 序列化 [PTS][Flags][Size][Payload] 后写视频通道
    bool sendVideoFrame(uint64_t pts, uint8_t flags, const uint8_t* data, uint32_t size);

    // 发送视频帧 (含指针坐标): 指针与画面严格同帧。
    // cursorX/Y 为 -1 表示本帧无指针信息。
    bool sendVideoFrameEx(uint64_t pts, uint8_t flags, const uint8_t* data, uint32_t size,
                          int16_t cursorX, int16_t cursorY, uint8_t cursorVisible);

    // 发送控制消息: 序列化 [Type][Length][Payload] 后写控制通道
    bool sendControlMessage(protocol::CtrlMsgType type, const uint8_t* payload,
                            uint16_t length);

    // 发送控制消息 (尽力而为): 用于 CURSOR_POS 这类"丢了也不影响可用性"的
    // 高频提示性消息。与 sendControlMessage 的唯一区别是**发送失败不断链**——
    // 指针消息失败不应把整条投屏连接判死。
    bool sendControlMessageBestEffort(protocol::CtrlMsgType type, const uint8_t* payload,
                                      uint16_t length);

    void setControlHandler(ControlHandler handler);
    void setStateHandler(StateHandler handler);

    State state() const { return state_.load(); }
    bool isConnected() const { return state_.load() == State::Connected; }
    // 阻塞等待进入 Connected 状态
    bool waitConnected(DWORD timeoutMs);

    // 只读访问 AdbBridge (诊断/日志用: 可查已定位的 adb 路径与设备序列号)
    const AdbBridge& bridge() const { return bridge_; }

private:
    // ---- Winsock 句柄封装 ----
    // 头文件**不引入** winsock2.h: 它必须早于 windows.h, 而这个头文件会被
    // session.h 等已包含 windows.h 的单元包含。SOCKET 本质是 UINT_PTR,
    // 这里用 intptr_t 保存, 具体转换放在 .cpp 内 (INVALID_SOCKET == (intptr_t)-1)。
    using SocketHandle = intptr_t;
    static constexpr SocketHandle kInvalidSocket = -1;

    // ---- 会话生命周期 ----
    bool startWinsock(std::string* error);  // WSAStartup(2,2), 幂等
    void stopWinsock();                     // WSACleanup, 幂等

    bool openListeners(std::string* error);  // 绑定 127.0.0.1 的两个监听 socket (全生命周期保留)
    void closeListeners();
    // 创建单个监听 socket: socket + SO_EXCLUSIVEADDRUSE + bind(127.0.0.1) + listen
    SocketHandle createListener(uint16_t port, std::string* error);
    bool openTunnel(std::string* error);  // adb reverse (重新) 建立两条映射
    bool acceptBoth(std::string* error);  // 等待两路连接都到达 (共享一个超时窗口)
    bool openSession(std::string* error); // drainBacklog + openTunnel + acceptBoth
    void closeSession();                  // 关闭两路连接 + 移除 reverse 映射
    void drainBacklog();                  // 丢弃监听队列里上个会话的残留连接

    void workerLoop();     // worker 线程: 控制通道读循环 + 断线重连
    void sessionLoop();    // 控制通道读循环 (一次会话)
    void waitInterval();   // 可中断的重连间隔等待

    bool sendAll(SocketHandle handle, const uint8_t* data, size_t size, const char* what);
    void handleIoFailure(const char* where);
    void setState(State s, const char* reason);

    Config config_;
    AdbBridge bridge_;

    // ---- socket 句柄 ----
    // 监听 socket 在全生命周期内保持打开: 避免反复 bind 时撞上 TIME_WAIT,
    // 重连只需重新 adb reverse + 重新 accept。
    SocketHandle videoListener_ = kInvalidSocket;
    SocketHandle controlListener_ = kInvalidSocket;
    SocketHandle videoSock_ = kInvalidSocket;
    SocketHandle controlSock_ = kInvalidSocket;

    std::atomic<State> state_{State::Disconnected};
    std::atomic<bool> stop_{false};      // 全局停止 (disconnect / 析构)
    std::atomic<bool> ioFailed_{false};  // 当前会话 IO 失败标记
    bool wsaStarted_ = false;            // WSAStartup 是否已成功 (仅连接线程写)

    std::thread workerThread_;

    // 会话锁: 发送方持共享锁 (保证不会与 "关闭/新建连接" 并发), 会话切换持独占锁。
    // 阻塞的 accept 期间**不持锁**, 避免等对端连接时卡住发送方。
    std::shared_mutex sessionMutex_;
    // 两路各自串行化发送。与 usb_transport 的单一 sendMutex_ 不同: 这里是两个独立的
    // TCP 连接, 分开加锁可避免大视频帧阻塞心跳等控制消息 (字节流之间互不影响)。
    std::mutex videoSendMutex_;
    std::mutex controlSendMutex_;

    std::mutex handlerMutex_;  // 保护回调
    std::mutex stateMutex_;    // 保护状态等待 (stateCv_)
    std::condition_variable stateCv_;

    ControlHandler controlHandler_;
    StateHandler stateHandler_;
};

} // namespace transport
} // namespace uss
