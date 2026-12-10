/**
 * USB Second Screen - TCP (ADB 隧道) 传输层实现
 *
 * 连接顺序 (顺序错了会连不上, 这是本文件最关键的一段逻辑):
 *   1) WSAStartup(2,2)
 *   2) 绑定并 listen 127.0.0.1:27183 / 27184 —— 必须先于 adb reverse,
 *      否则 Android 连上后会被立刻拒绝 (表现为 connection reset)
 *   3) adb reverse tcp:27183 tcp:27183 / tcp:27184
 *   4) accept 两路连接 (视频 + 控制), 两路都到齐才算 Connected
 *   5) 启动 worker 线程跑控制通道读循环
 *
 * 线程模型:
 *   - connect() 在调用方线程完成 1~4 (首次连接), 失败原因直接返回给调用方;
 *   - worker 线程负责控制通道读循环与断线重连 (重做 3)+4));
 *   - 发送接口在调用线程执行, 两路各自加锁; 失败路径只置位 + 关闭 socket 唤醒,
 *     不做任何线程 join, 因此不存在并发 join 死锁 (与 usb_transport.cpp 结论一致)。
 *
 * 会话锁 (sessionMutex_) 的作用:
 *   - 发送方持共享锁 -> 保证 send 不会与 "关闭/替换 socket 句柄" 并发 (句柄复用竞态);
 *   - 会话切换 / 关闭连接持独占锁;
 *   - 阻塞的 accept 等待期间**不持锁**, 否则等对端连接时会把发送方一起卡住。
 *
 * 加锁顺序 (全局一致, 不会成环):
 *   通道发送锁 (video/controlSendMutex_) -> sessionMutex_ (共享)
 *   handleIoFailure 只在**释放全部发送锁之后**才去申请 sessionMutex_ (独占)。
 */

// winsock2.h 必须早于 windows.h: 先备好编译宏, 再按正确顺序引入网络头。
// tcp_transport.h 对 WIN32_LEAN_AND_MEAN / _WIN32_WINNT 有 #ifndef 保护, 相容。
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#  define _WIN32_WINNT 0x0601
#endif

#include <winsock2.h>
#include <ws2tcpip.h>

#include "tcp_transport.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

#include "protocol_codec.h"

namespace uss {
namespace transport {

namespace {

// 单次 recv 缓冲区 (与 AOA 方案一致: 16384, 见 uss_protocol.h 的 USB_BUFFER_SIZE)
constexpr uint32_t kRecvChunkSize = protocol::USB_BUFFER_SIZE;
// 可中断睡眠分片: 保证 stop_ 置位后 worker 能快速退出
constexpr DWORD kSleepSliceMs = 50;
// select 轮询粒度 (不用阻塞 accept/recv, 才能被 stop_ 及时打断)
constexpr DWORD kPollSliceMs = 100;
// 单次 send 切片上限 (避免 size_t -> int 溢出)
constexpr size_t kMaxSendChunk = static_cast<size_t>(1) << 20;

// 调试日志 (OutputDebugStringA), 风格与 usb_transport.cpp 一致
void logLine(const char* text) {
    ::OutputDebugStringA("[uss::tcp] ");
    ::OutputDebugStringA(text);
    ::OutputDebugStringA("\n");
}

void logLine(const std::string& text) {
    ::OutputDebugStringA("[uss::tcp] ");
    ::OutputDebugStringA(text.c_str());
    ::OutputDebugStringA("\n");
}

// 断线重连是唯一需要事后定位的路径, 而 OutputDebugStringA 在用户现场看不到,
// 故重连关键事件额外写 stdout (进 dist/uss_app.log), 格式对齐 session.cpp。
void logStdout(const char* level, const std::string& text) {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    std::printf("[%02u:%02u:%02u.%03u] %s %s\n", st.wHour, st.wMinute, st.wSecond,
                st.wMilliseconds, level, text.c_str());
    std::fflush(stdout);
}

// WSA 错误码 -> "错误码 N (中文说明)"
std::string wsaErrorText(int code) {
    std::string text = "错误码 " + std::to_string(code);
    const char* hint = nullptr;
    switch (code) {
    case WSAEADDRINUSE:
        hint = "端口已被占用";
        break;
    case WSAEADDRNOTAVAIL:
        hint = "地址不可用";
        break;
    case WSAECONNREFUSED:
        hint = "连接被拒绝";
        break;
    case WSAECONNRESET:
        hint = "连接被对端重置";
        break;
    case WSAENETRESET:
        hint = "网络连接被重置";
        break;
    case WSAECONNABORTED:
        hint = "连接被中止";
        break;
    case WSAETIMEDOUT:
        hint = "操作超时";
        break;
    case WSAENOTCONN:
        hint = "socket 未连接";
        break;
    case WSAENOTSOCK:
        hint = "句柄不是 socket";
        break;
    case WSAEWOULDBLOCK:
        hint = "非阻塞操作尚未就绪";
        break;
    case WSAEINVAL:
        hint = "参数非法";
        break;
    case WSANOTINITIALISED:
        hint = "WSAStartup 尚未调用";
        break;
    default:
        break;
    }
    if (hint != nullptr) {
        text += " (";
        text += hint;
        text += ")";
    }
    return text;
}

// 关闭 socket 并复位句柄 (幂等): 先 shutdown 断开双向数据流,
// 让其他线程阻塞中的 send/recv 立即返回, 再 closesocket。
bool closeSocket(intptr_t& handle) {
    if (handle == -1) {
        return false;
    }
    const SOCKET sock = static_cast<SOCKET>(handle);
    handle = -1;
    ::shutdown(sock, SD_BOTH);
    ::closesocket(sock);
    return true;
}

} // namespace

// ==================== 构造 / 析构 ====================

TcpTransport::TcpTransport() = default;

TcpTransport::~TcpTransport() {
    disconnect();
}

// ==================== Winsock 生命周期 ====================

bool TcpTransport::startWinsock(std::string* error) {
    if (wsaStarted_) {
        return true;
    }
    WSADATA wsaData{};
    // MAKEWORD(2,2): 请求 Winsock 2.2
    const int result = ::WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (result != 0) {
        if (error != nullptr) {
            *error = "WSAStartup(2,2) 失败, " + wsaErrorText(result);
        }
        return false;
    }
    wsaStarted_ = true;
    return true;
}

void TcpTransport::stopWinsock() {
    if (!wsaStarted_) {
        return;
    }
    wsaStarted_ = false;
    ::WSACleanup();
}

// ==================== 连接 ====================

bool TcpTransport::connect(const Config& config, std::string* error) {
    disconnect();  // 幂等: 释放旧会话

    config_ = config;
    stop_.store(false);
    ioFailed_.store(false);
    setState(State::Connecting, "connecting");

    // ---- 1. Winsock ----
    if (!startWinsock(error)) {
        setState(State::Disconnected, "wsa startup failed");
        return false;
    }

    // ---- 2. 绑定监听 (必须先于 adb reverse) ----
    if (!openListeners(error)) {
        closeListeners();
        stopWinsock();
        setState(State::Disconnected, "bind failed");
        return false;
    }

    // ---- 3+4. adb reverse + 等待两路连接 (首次连接在调用方线程执行) ----
    if (!openSession(error)) {
        closeSession();
        closeListeners();
        stopWinsock();
        setState(State::Disconnected, "connect failed");
        return false;
    }

    // ---- 5. 启动 worker (控制通道读循环 + 断线重连) ----
    setState(State::Connected, "connected");
    workerThread_ = std::thread(&TcpTransport::workerLoop, this);
    return true;
}

TcpTransport::SocketHandle TcpTransport::createListener(uint16_t port, std::string* error) {
    if (port == 0) {
        if (error != nullptr) {
            *error = "监听端口不能为 0";
        }
        return kInvalidSocket;
    }

    const SOCKET sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        if (error != nullptr) {
            *error = "创建监听 socket 失败, " + wsaErrorText(::WSAGetLastError());
        }
        return kInvalidSocket;
    }

    // SO_EXCLUSIVEADDRUSE: 禁止其他进程抢占同一端口。
    // 注意: Windows 上不要指望用 SO_REUSEADDR 达成本意 —— 它在 Windows 的语义是
    // "允许重复绑定", 反而会让别的进程把连接接走。
    BOOL exclusive = TRUE;
    if (::setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                     reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) ==
        SOCKET_ERROR) {
        // 不致命 (受限账户可能拒绝该选项), 继续 bind
        logLine("SO_EXCLUSIVEADDRUSE 设置失败, 继续尝试绑定");
    }

    // 只监听回环地址 127.0.0.1: adb reverse 从本机连入, 绝不暴露给局域网
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);                   // 端口: 主机序 -> 网络序
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);  // 127.0.0.1

    if (::bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) ==
        SOCKET_ERROR) {
        const int err = ::WSAGetLastError();
        if (error != nullptr) {
            *error = "绑定 127.0.0.1:" + std::to_string(port) + " 失败, " +
                     wsaErrorText(err) +
                     "。请确认该端口未被其他程序 (含上一次未退出的 uss_app) 占用";
        }
        ::closesocket(sock);
        return kInvalidSocket;
    }

    // SOMAXCONN: 系统允许的最大等待队列 (默认 5 太小, Android 重连时可能连发两次)
    if (::listen(sock, SOMAXCONN) == SOCKET_ERROR) {
        const int err = ::WSAGetLastError();
        if (error != nullptr) {
            *error = "listen(127.0.0.1:" + std::to_string(port) + ") 失败, " +
                     wsaErrorText(err);
        }
        ::closesocket(sock);
        return kInvalidSocket;
    }

    logLine("已监听 127.0.0.1:" + std::to_string(port));
    return static_cast<SocketHandle>(sock);
}

bool TcpTransport::openListeners(std::string* error) {
    closeListeners();

    const SocketHandle video = createListener(config_.adb.videoPort, error);
    if (video == kInvalidSocket) {
        return false;
    }
    videoListener_ = video;

    const SocketHandle control = createListener(config_.adb.controlPort, error);
    if (control == kInvalidSocket) {
        closeListeners();
        return false;
    }
    controlListener_ = control;
    return true;
}

void TcpTransport::closeListeners() {
    closeSocket(videoListener_);
    closeSocket(controlListener_);
}

void TcpTransport::drainBacklog() {
    // 丢弃监听队列里的残留连接。必须在 "上一次会话的 reverse 已移除" 之后调用:
    // 此时不会再有新连接进来, 队列中剩下的一定是上一轮 Android 多连/重连留下的,
    // 若不清理会被误当成新会话的通道, 导致视频/控制两路错位。
    SocketHandle listeners[2] = {videoListener_, controlListener_};
    for (int i = 0; i < 2; ++i) {
        if (listeners[i] == kInvalidSocket) {
            continue;
        }
        const SOCKET listener = static_cast<SOCKET>(listeners[i]);
        for (;;) {
            // 零超时 select: 只探测 "当前是否已有排队连接"
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(listener, &readSet);
            timeval zero{};
            const int ready = ::select(0, &readSet, nullptr, nullptr, &zero);
            if (ready <= 0) {
                break;  // 无排队连接 (或 select 出错, 留给后续 accept 报错)
            }
            const SOCKET stale = ::accept(listener, nullptr, nullptr);
            if (stale == INVALID_SOCKET) {
                break;
            }
            ::shutdown(stale, SD_BOTH);
            ::closesocket(stale);
            logLine("已丢弃上一个会话的残留连接");
        }
    }
}

bool TcpTransport::openTunnel(std::string* error) {
    // adb reverse 必须绑定到已 listen 的本机端口, 且每次设备重连 / 授权变化 /
    // adb server 重启后都会失效, 所以每次建立会话都要重新执行一次
    // (AdbBridge::setup 内部先 teardown 再建立, 因此是幂等的)。
    if (!bridge_.setup(config_.adb, error)) {
        return false;
    }
    if (!bridge_.isSetup()) {
        if (error != nullptr) {
            *error = "adb reverse 映射未生效 (AdbBridge 内部状态异常)";
        }
        return false;
    }
    return true;
}

bool TcpTransport::acceptBoth(std::string* error) {
    // 两路连接共享同一个超时窗口 (从开始等待算起, 而不是每路各等一次)
    const DWORD timeoutMs =
        (config_.connectTimeoutMs == 0) ? 30000 : config_.connectTimeoutMs;
    const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);

    SocketHandle video = kInvalidSocket;
    SocketHandle control = kInvalidSocket;

    while (video == kInvalidSocket || control == kInvalidSocket) {
        if (stop_.load()) {
            if (error != nullptr) {
                *error = "等待 Android 连接期间收到停止请求";
            }
            closeSocket(video);
            closeSocket(control);
            return false;
        }

        const ULONGLONG now = ::GetTickCount64();
        if (now >= deadline) {
            if (error != nullptr) {
                std::string missing;
                if (video == kInvalidSocket) {
                    missing = "视频端口 " + std::to_string(config_.adb.videoPort);
                }
                if (control == kInvalidSocket) {
                    if (!missing.empty()) {
                        missing += " 与 ";
                    }
                    missing += "控制端口 " + std::to_string(config_.adb.controlPort);
                }
                *error = "等待 Android 建立通道超时 (" + std::to_string(timeoutMs) +
                         " ms), 未收到: " + missing +
                         "。请确认: (1) 设备上的 USB 屏幕 App 已启动, "
                         "(2) adb reverse 已生效 (可用 adb reverse --list 自查), "
                         "(3) 设备仍处于已授权在线状态";
            }
            closeSocket(video);
            closeSocket(control);
            return false;
        }

        // ---- select 等待任一监听 socket 可 accept ----
        fd_set readSet;
        FD_ZERO(&readSet);
        bool monitored = false;
        if (video == kInvalidSocket && videoListener_ != kInvalidSocket) {
            FD_SET(static_cast<SOCKET>(videoListener_), &readSet);
            monitored = true;
        }
        if (control == kInvalidSocket && controlListener_ != kInvalidSocket) {
            FD_SET(static_cast<SOCKET>(controlListener_), &readSet);
            monitored = true;
        }
        if (!monitored) {
            if (error != nullptr) {
                *error = "监听 socket 已失效, 无法继续等待连接";
            }
            closeSocket(video);
            closeSocket(control);
            return false;
        }

        // 等待时长取 "剩余时间" 与 "轮询分片" 的较小者, 便于及时响应 stop_
        DWORD waitMs = kPollSliceMs;
        const ULONGLONG remaining = deadline - now;
        if (remaining < waitMs) {
            waitMs = static_cast<DWORD>(remaining == 0 ? 1 : remaining);
        }
        timeval tv{};
        tv.tv_sec = static_cast<long>(waitMs / 1000);
        tv.tv_usec = static_cast<long>((waitMs % 1000) * 1000);

        const int ready = ::select(0, &readSet, nullptr, nullptr, &tv);
        if (ready == SOCKET_ERROR) {
            const int err = ::WSAGetLastError();
            if (err == WSAEINTR) {
                continue;  // 被中断, 重试
            }
            if (error != nullptr) {
                *error = "select 等待连接失败, " + wsaErrorText(err);
            }
            closeSocket(video);
            closeSocket(control);
            return false;
        }
        if (ready == 0) {
            continue;  // 轮询超时, 回到循环检查 deadline / stop_
        }

        // ---- 有连接到达: 每路每个会话只 accept 一次 ----
        if (video == kInvalidSocket && videoListener_ != kInvalidSocket &&
            FD_ISSET(static_cast<SOCKET>(videoListener_), &readSet)) {
            const SOCKET accepted =
                ::accept(static_cast<SOCKET>(videoListener_), nullptr, nullptr);
            if (accepted != INVALID_SOCKET) {
                video = static_cast<SocketHandle>(accepted);
                logLine("视频通道已连接");
            }
        }
        if (control == kInvalidSocket && controlListener_ != kInvalidSocket &&
            FD_ISSET(static_cast<SOCKET>(controlListener_), &readSet)) {
            const SOCKET accepted =
                ::accept(static_cast<SOCKET>(controlListener_), nullptr, nullptr);
            if (accepted != INVALID_SOCKET) {
                control = static_cast<SocketHandle>(accepted);
                logLine("控制通道已连接");
            }
        }
    }

    // ---- 连接选项: 先设置再挂到会话上, 避免发送方拿到未配置的 socket ----
    // TCP_NODELAY: 本地隧道小包多 (心跳/触摸), 关掉 Nagle 显著降低控制消息延迟
    BOOL noDelay = TRUE;
    ::setsockopt(static_cast<SOCKET>(video), IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
    ::setsockopt(static_cast<SOCKET>(control), IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));

    // SO_SNDTIMEO: 对端停止读取时让 send 及时失败, 而不是永久阻塞调用线程
    // (语义对齐 usb_transport 的 PIPE_TRANSFER_TIMEOUT: 超时即判定会话失败)
    if (config_.sendTimeoutMs > 0) {
        timeval sndTimeout{};
        sndTimeout.tv_sec = static_cast<long>(config_.sendTimeoutMs / 1000);
        sndTimeout.tv_usec = static_cast<long>((config_.sendTimeoutMs % 1000) * 1000);
        ::setsockopt(static_cast<SOCKET>(video), SOL_SOCKET, SO_SNDTIMEO,
                     reinterpret_cast<const char*>(&sndTimeout), sizeof(sndTimeout));
        ::setsockopt(static_cast<SOCKET>(control), SOL_SOCKET, SO_SNDTIMEO,
                     reinterpret_cast<const char*>(&sndTimeout), sizeof(sndTimeout));
    }

    // ---- 两路都到齐后一起挂到会话上, 避免出现 "半连接" 可见状态 ----
    {
        std::unique_lock<std::shared_mutex> lock(sessionMutex_);
        closeSocket(videoSock_);
        closeSocket(controlSock_);
        videoSock_ = video;
        controlSock_ = control;
    }
    return true;
}

bool TcpTransport::openSession(std::string* error) {
    // 顺序很重要: 先清残留连接 (此时 reverse 刚被上一轮 teardown 移除, 不会误杀新连接),
    // 再执行 adb reverse, 最后等待两路连接到达。
    drainBacklog();
    if (!openTunnel(error)) {
        return false;
    }
    if (!acceptBoth(error)) {
        return false;
    }
    ioFailed_.store(false);
    return true;
}

void TcpTransport::closeSession() {
    {
        std::unique_lock<std::shared_mutex> lock(sessionMutex_);
        closeSocket(videoSock_);
        closeSocket(controlSock_);
    }
    // 移除 reverse 映射 (设备可能已拔出, 失败忽略)
    bridge_.teardown();
}

void TcpTransport::disconnect() {
    stop_.store(true);
    stateCv_.notify_all();

    // ---- 1. 关闭会话连接, 让 worker 的 select/recv 立即返回 ----
    // (join 之前必须先释放 sessionMutex_, 否则可能与 worker 内的加锁路径互等)
    {
        std::unique_lock<std::shared_mutex> lock(sessionMutex_);
        closeSocket(videoSock_);
        closeSocket(controlSock_);
    }

    // ---- 2. 等 worker 退出 ----
    if (workerThread_.joinable()) {
        workerThread_.join();
    }

    // ---- 3. 收尾: 移除 reverse 映射 + 关闭监听 + WSACleanup ----
    closeSession();
    closeListeners();
    stopWinsock();
    setState(State::Disconnected, "disconnect");
}

// ==================== 发送 ====================

bool TcpTransport::sendAll(SocketHandle handle, const uint8_t* data, size_t size,
                           const char* what) {
    if (handle == kInvalidSocket || data == nullptr) {
        return false;
    }
    const SOCKET sock = static_cast<SOCKET>(handle);
    size_t offset = 0;
    while (offset < size) {
        const int chunk = static_cast<int>((std::min)(size - offset, kMaxSendChunk));
        const int sent =
            ::send(sock, reinterpret_cast<const char*>(data + offset), chunk, 0);
        if (sent == SOCKET_ERROR) {
            logLine(std::string(what) + " 发送失败: " +
                    wsaErrorText(::WSAGetLastError()));
            return false;
        }
        if (sent == 0) {
            // 发送 0 字节通常意味着连接已关闭
            logLine(std::string(what) + " 发送返回 0, 连接可能已关闭");
            return false;
        }
        offset += static_cast<size_t>(sent);
    }
    return true;
}

bool TcpTransport::sendVideoFrame(uint64_t pts, uint8_t flags, const uint8_t* data,
                                  uint32_t size) {
    // 无指针信息的旧路径: 指针字段填 -1 (解码端保持上次状态)
    return sendVideoFrameEx(pts, flags, data, size, -1, -1, 0);
}

bool TcpTransport::sendVideoFrameEx(uint64_t pts, uint8_t flags, const uint8_t* data,
                                    uint32_t size, int16_t cursorX, int16_t cursorY,
                                    uint8_t cursorVisible) {
    if (state_.load() != State::Connected || ioFailed_.load()) {
        return false;
    }
    // 单帧负载上限预检 (IMPROVEMENT-PLAN A4): 超限帧即使送达也会被 Android
    // 解复用/解码器丢弃, 并触发 REQUEST_IDR 循环; 在发送侧直接拒绝并记日志。
    if (size > protocol::MAX_VIDEO_PAYLOAD) {
        logLine("视频帧负载 " + std::to_string(size) +
                " 字节超过 MAX_VIDEO_PAYLOAD, 拒绝发送 (建议降低码率/分辨率)");
        return false;
    }

    // 序列化: [PTS(8)][Flags(1)][Size(4)][CursorX(2)][CursorY(2)][CursorVisible(1)][Payload]
    // 指针坐标并入视频帧头: 控制通道与视频通道是两条独立 TCP 连接, 无时序保证,
    // 指针若走控制通道会与画面差数帧, 表现为"指针位置和内容对不上"。
    const std::vector<uint8_t> frame =
        codec::encodeVideoFrameEx(pts, flags, data, size, cursorX, cursorY, cursorVisible);
    if (frame.empty()) {
        return false;
    }

    bool sent = false;
    {
        // 先通道发送锁, 再会话共享锁 (全局加锁顺序, 不会成环)
        std::lock_guard<std::mutex> sendLock(videoSendMutex_);
        std::shared_lock<std::shared_mutex> sessionLock(sessionMutex_);
        if (state_.load() == State::Connected && !ioFailed_.load()) {
            const SocketHandle sock = videoSock_;
            if (sock != kInvalidSocket) {
                sent = sendAll(sock, frame.data(), frame.size(), "视频通道");
            }
        }
    }  // 两把锁在此释放

    if (!sent) {
        // TCP 是字节流: 部分写入后无法回退, 只能按会话失败处理 (重新 reverse + 重连)
        handleIoFailure("video tcp send");
        return false;
    }
    return true;
}

bool TcpTransport::sendControlMessage(protocol::CtrlMsgType type, const uint8_t* payload,
                                      uint16_t length) {
    if (state_.load() != State::Connected || ioFailed_.load()) {
        return false;
    }

    // 序列化: [Type(1B)][Length(2B, LE)][Payload]
    const std::vector<uint8_t> frame = codec::encodeCtrlFrame(type, payload, length);
    if (frame.empty()) {
        return false;  // 超出 CTRL_MSG_MAX_SIZE 或序列化失败
    }

    bool sent = false;
    {
        std::lock_guard<std::mutex> sendLock(controlSendMutex_);
        std::shared_lock<std::shared_mutex> sessionLock(sessionMutex_);
        if (state_.load() == State::Connected && !ioFailed_.load()) {
            const SocketHandle sock = controlSock_;
            if (sock != kInvalidSocket) {
                sent = sendAll(sock, frame.data(), frame.size(), "控制通道");
            }
        }
    }

    if (!sent) {
        handleIoFailure("control tcp send");
        return false;
    }
    return true;
}

bool TcpTransport::sendControlMessageBestEffort(protocol::CtrlMsgType type,
                                                const uint8_t* payload,
                                                uint16_t length) {
    if (state_.load() != State::Connected || ioFailed_.load()) {
        return false;
    }

    const std::vector<uint8_t> frame = codec::encodeCtrlFrame(type, payload, length);
    if (frame.empty()) {
        return false;
    }

    {
        std::lock_guard<std::mutex> sendLock(controlSendMutex_);
        std::shared_lock<std::shared_mutex> sessionLock(sessionMutex_);
        if (state_.load() == State::Connected && !ioFailed_.load()) {
            const SocketHandle sock = controlSock_;
            if (sock != kInvalidSocket) {
                // 失败时不调用 handleIoFailure: 指针是提示性数据,
                // 单次发送失败不能把整条投屏连接判死。
                return sendAll(sock, frame.data(), frame.size(), "控制通道");
            }
        }
    }
    return false;
}

// ==================== 回调 ====================
void TcpTransport::setControlHandler(ControlHandler handler) {
    std::lock_guard<std::mutex> lock(handlerMutex_);
    controlHandler_ = std::move(handler);
}

void TcpTransport::setStateHandler(StateHandler handler) {
    std::lock_guard<std::mutex> lock(handlerMutex_);
    stateHandler_ = std::move(handler);
}

void TcpTransport::setState(State s, const char* reason) {
    {
        // 状态切换与 notify 都在 stateMutex_ 内完成, 避免 waitConnected 丢唤醒
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (state_.exchange(s) == s) {
            return;
        }
        stateCv_.notify_all();
    }
    // 回调在锁外执行 (回调里可能再次调用本类接口, 持锁会死锁)
    StateHandler handler;
    {
        std::lock_guard<std::mutex> lock(handlerMutex_);
        handler = stateHandler_;
    }
    if (handler) {
        handler(s, reason);
    }
}

bool TcpTransport::waitConnected(DWORD timeoutMs) {
    std::unique_lock<std::mutex> lock(stateMutex_);
    return stateCv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                             [this] { return state_.load() == State::Connected; });
}

// ==================== worker 线程 ====================

void TcpTransport::workerLoop() {
    while (!stop_.load()) {
        // ---- 会话: 控制通道读循环 (本线程内); 视频通道只由发送方使用 ----
        ioFailed_.store(false);
        sessionLoop();

        // ---- 会话结束 ----
        closeSession();
        if (stop_.load()) {
            break;
        }
        if (!config_.autoReconnect) {
            setState(State::Disconnected, "session closed");
            break;
        }

        // ---- 断线重连: 重新 adb reverse + 重新 accept (监听 socket 一直持有) ----
        setState(State::Reconnecting, "session lost");
        logLine("会话断开, 开始自动重连");
        logStdout("[警告]", "会话断开, 开始自动重连");
        bool reconnected = false;
        int attempt = 0;
        while (!stop_.load()) {
            waitInterval();
            if (stop_.load()) {
                break;
            }
            std::string error;
            ++attempt;
            if (openSession(&error)) {
                setState(State::Connected, "reconnected");
                logLine("重连成功");
                logStdout("[信息]",
                          "重连成功 (第 " + std::to_string(attempt) + " 次尝试)");
                reconnected = true;
                break;
            }
            logLine("重连失败: " + error);
            // 重试间隔 1s, 只在首次与每 10 次写 stdout, 避免刷屏
            if (attempt == 1 || attempt % 10 == 0) {
                logStdout("[警告]",
                          "重连失败 (第 " + std::to_string(attempt) + " 次): " + error);
            }
        }
        if (!reconnected) {
            break;
        }
    }
    setState(State::Disconnected, "worker exit");
}

void TcpTransport::sessionLoop() {
    // 在共享锁内取句柄副本: 避免与 disconnect()/closeSession() 写句柄并发 (数据竞争)
    SocketHandle sock = kInvalidSocket;
    {
        std::shared_lock<std::shared_mutex> lock(sessionMutex_);
        sock = controlSock_;
    }
    if (sock == kInvalidSocket) {
        return;
    }
    const SOCKET s = static_cast<SOCKET>(sock);

    std::vector<uint8_t> rx;                     // 控制帧重组缓冲
    std::vector<uint8_t> chunk(kRecvChunkSize);  // 16384

    while (!stop_.load() && !ioFailed_.load()) {
        // 用 select 等可读 (100ms 粒度) 而不是直接阻塞 recv:
        // 这样 stop_ 置位后最多 100ms 就能退出, 不依赖 shutdown 的唤醒时机。
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(s, &readSet);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = static_cast<long>(kPollSliceMs) * 1000;

        const int ready = ::select(0, &readSet, nullptr, nullptr, &tv);
        if (ready == SOCKET_ERROR) {
            const int err = ::WSAGetLastError();
            if (err == WSAEINTR) {
                continue;
            }
            logLine("控制通道 select 失败: " + wsaErrorText(err));
            handleIoFailure("control select");
            return;
        }
        if (ready == 0) {
            continue;  // 无数据, 回到循环检查 stop_ / ioFailed_
        }

        const int received =
            ::recv(s, reinterpret_cast<char*>(chunk.data()),
                   static_cast<int>(chunk.size()), 0);
        if (received == SOCKET_ERROR) {
            const int err = ::WSAGetLastError();
            if (err == WSAEINTR) {
                continue;
            }
            logLine("控制通道读失败: " + wsaErrorText(err));
            handleIoFailure("control tcp recv");
            return;
        }
        if (received == 0) {
            // 对端正常关闭 (Android 退出 / adb 隧道断开)
            logLine("控制通道收到 FIN, 会话终止");
            handleIoFailure("control tcp eof");
            return;
        }

        rx.insert(rx.end(), chunk.begin(),
                  chunk.begin() + static_cast<std::ptrdiff_t>(received));

        // 重组并分发控制帧: [Type(1B)][Length(2B, LE)][Payload]
        // (与 usb_transport.cpp::sessionLoop 完全一致的解析逻辑)
        size_t offset = 0;
        bool desync = false;
        while (rx.size() - offset >= sizeof(protocol::CtrlHeader)) {
            protocol::CtrlHeader header;
            if (!codec::decodeCtrlHeader(rx.data() + offset, rx.size() - offset,
                                         header)) {
                desync = true;  // 长度非法, 无法再定位帧边界
                break;
            }
            const size_t total = sizeof(protocol::CtrlHeader) + header.length;
            if (rx.size() - offset < total) {
                break;  // 帧未收全, 等待后续数据
            }

            ControlHandler handler;
            {
                std::lock_guard<std::mutex> lock(handlerMutex_);
                handler = controlHandler_;
            }
            if (handler) {
                // 传递完整帧 (含 3 字节 CtrlHeader), 与 codec::decode* 的输入要求一致
                handler(static_cast<protocol::CtrlMsgType>(header.type),
                        rx.data() + offset, static_cast<uint16_t>(total));
            }
            offset += total;
        }
        if (offset > 0) {
            rx.erase(rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(offset));
        }
        if (desync) {
            rx.clear();
            logLine("控制帧失步, 会话终止");
            handleIoFailure("control frame desync");
            return;
        }
    }
}

void TcpTransport::waitInterval() {
    const DWORD interval =
        (config_.reconnectIntervalMs == 0) ? 1000 : config_.reconnectIntervalMs;
    // 分片睡眠: 保证 stop_ 置位后能快速退出 (不依赖条件变量被通知)
    DWORD slept = 0;
    while (slept < interval && !stop_.load()) {
        const DWORD slice = (std::min)(kSleepSliceMs, interval - slept);
        ::Sleep(slice);
        slept += slice;
    }
}

// ==================== 断线检测 ====================

void TcpTransport::handleIoFailure(const char* where) {
    // 仅置位 + 状态通知 + 关闭会话连接以唤醒阻塞中的 select/recv;
    // 绝不 join/spawn 线程 (该函数可能由发送方线程与控制读线程先后进入)
    if (!ioFailed_.exchange(true)) {
        const bool willReconnect = config_.autoReconnect && !stop_.load();
        setState(willReconnect ? State::Reconnecting : State::Disconnected, where);
    }
    // 调用方 (sendVideoFrame / sendControlMessage / sessionLoop) 均已释放
    // 通道锁与会话共享锁, 因此这里可以安全地申请独占锁。
    std::unique_lock<std::shared_mutex> lock(sessionMutex_);
    closeSocket(videoSock_);
    closeSocket(controlSock_);
}

} // namespace transport
} // namespace uss
