/**
 * USB Second Screen - USB Transport (双通道传输层)
 *
 * 基于 AoaHost (WinUSB) 提供协议级传输能力:
 *   - 双通道:
 *       视频通道: Bulk OUT —— 大块数据, 高吞吐 (sendVideoFrame)
 *       控制通道: Bulk IN / Bulk OUT —— 小包低延迟 (sendControlMessage / 回调)
 *   - 异步 IO: OVERLAPPED + 事件 (WinUsb_ReadPipe / WinUsb_WritePipe)
 *   - 断线检测与自动重连 (含重新执行 AOA 握手)
 *
 * 线程模型: 单一 worker 线程负责 控制通道读循环 + 断线重连;
 *           发送接口在调用方线程执行 (内部串行化); 失败处理只置位唤醒,
 *           不做线程 join, 杜绝并发 join 死锁。
 *
 * 线格式严格遵循 uss_protocol.h:
 *   视频帧: [PTS(8B)] [Flags(1B)] [Size(4B)] [Payload]
 *   控制帧: [Type(1B)] [Length(2B, LE)] [Payload]
 */

#pragma once

#if !defined(_WIN32)
#  error "uss::transport 仅支持 Windows 平台 (WinUSB)"
#endif

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "aoa_host.h"

// windows.h (wincon.h) 的 KEY_EVENT 宏与 uss_protocol.h 枚举成员冲突, 先解除
#ifdef KEY_EVENT
#  undef KEY_EVENT
#endif
#include "uss_protocol.h"

namespace uss {
namespace transport {

class UsbTransport {
public:
    // 传输层状态
    enum class State {
        Disconnected,  // 未连接
        Connecting,    // 首次连接中
        Connected,     // 已连接, 可收发
        Reconnecting,  // 断线后自动重连中
    };

    // 控制消息回调 (worker 读线程触发; payload 生命周期仅限回调期间)
    using ControlHandler =
        std::function<void(protocol::CtrlMsgType, const uint8_t*, uint16_t)>;
    // 状态变化回调
    using StateHandler = std::function<void(State, const char*)>;

    struct Config {
        std::wstring devicePath;   // 空 = 自动发现 (必要时执行 AOA 切换)
        AoaAccessoryInfo accessoryInfo;                 // AOA 握手身份字符串
        uint16_t preferredPid = protocol::AOA_PID_ACCESSORY_ADB;  // 0x2D01
        DWORD connectTimeoutMs = 15000;                 // AOA 重枚举等待上限
        DWORD ioTimeoutMs = protocol::USB_BULK_TIMEOUT_MS;        // 单次传输超时
        DWORD reconnectIntervalMs = 1000;               // 重连尝试间隔
        bool autoReconnect = true;                      // 断线自动重连

        // 双通道端点地址约定 (bEndpointAddress); 0 = 自动分配:
        //   视频 = 第 1 个 Bulk OUT, 控制 OUT = 第 2 个 Bulk OUT (无则共用),
        //   控制 IN = 第 1 个 Bulk IN
        uint8_t videoOutEndpoint = 0;
        uint8_t controlOutEndpoint = 0;
        uint8_t controlInEndpoint = 0;
    };

    UsbTransport();
    ~UsbTransport();

    UsbTransport(const UsbTransport&) = delete;
    UsbTransport& operator=(const UsbTransport&) = delete;

    // 建立连接: 自动发现/切换 AOA -> WinUSB 绑定 -> 解析双通道 -> 启动 worker
    // 首次连接失败直接返回 false 并给出原因; 断线后由 worker 自动重连
    bool connect(const Config& config, std::string* error = nullptr);
    // 主动断开 (停止 worker, 释放 WinUSB)
    void disconnect();

    // 发送视频帧: 序列化 [PTS][Flags][Size][Payload] 后写视频 Bulk OUT
    bool sendVideoFrame(uint64_t pts, uint8_t flags, const uint8_t* data, uint32_t size);

    // 发送控制消息: 序列化 [Type][Length][Payload] 后写控制 Bulk OUT
    bool sendControlMessage(protocol::CtrlMsgType type, const uint8_t* payload, uint16_t length);

    void setControlHandler(ControlHandler handler);
    void setStateHandler(StateHandler handler);

    State state() const { return state_.load(); }
    bool isConnected() const { return state_.load() == State::Connected; }
    // 阻塞等待进入 Connected 状态
    bool waitConnected(DWORD timeoutMs);

private:
    // 一次完整连接尝试 (枚举/切换 AOA/绑定/解析管道)
    bool tryConnectOnce(std::string* error);
    // 选择 视频 Bulk OUT / 控制 Bulk OUT / 控制 Bulk IN
    bool resolvePipes();
    void workerLoop();    // worker 线程: 读循环 + 断线重连
    void sessionLoop();   // 控制 Bulk IN 读循环 (一次会话)
    void waitInterval();  // 可中断的重连间隔等待
    void handleIoFailure(const char* where);
    void setState(State s, const char* reason);

    Config config_;
    AoaHost host_;

    // 双通道管道 (bEndpointAddress)
    UCHAR videoOutPipe_ = 0;
    UCHAR controlOutPipe_ = 0;
    UCHAR controlInPipe_ = 0;

    std::atomic<State> state_{State::Disconnected};
    std::atomic<bool> stop_{false};      // 全局停止 (disconnect / 析构)
    std::atomic<bool> ioFailed_{false};  // 当前会话 IO 失败标记

    std::thread workerThread_;
    std::mutex sendMutex_;    // 串行化发送
    std::mutex handlerMutex_; // 保护回调
    std::mutex stateMutex_;   // 保护状态等待 (stateCv_)
    std::condition_variable stateCv_;

    ControlHandler controlHandler_;
    StateHandler stateHandler_;
};

} // namespace transport
} // namespace uss
