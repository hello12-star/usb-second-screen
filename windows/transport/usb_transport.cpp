/**
 * USB Second Screen - USB Transport 实现
 *
 * 线程模型: 单一 worker 线程 (workerLoop) 负责控制通道读循环与断线重连;
 * 发送接口在调用方线程执行, 通过 sendMutex_ 串行化; 失败路径只做置位 +
 * 唤醒 (handleIoFailure), 不涉及线程 join, 不存在并发 join 死锁。
 */

#include "usb_transport.h"

#include <algorithm>
#include <chrono>

#include "protocol_codec.h"

namespace uss {
namespace transport {

namespace {

// 调试日志 (OutputDebugStringA)
void logLine(const char* text) {
    ::OutputDebugStringA("[uss::transport] ");
    ::OutputDebugStringA(text);
    ::OutputDebugStringA("\n");
}

} // namespace

UsbTransport::UsbTransport() = default;

UsbTransport::~UsbTransport() {
    disconnect();
}

// ==================== 连接 ====================

bool UsbTransport::connect(const Config& config, std::string* error) {
    disconnect();  // 幂等: 释放旧会话

    config_ = config;
    stop_.store(false);
    ioFailed_.store(false);
    setState(State::Connecting, "connecting");

    // 首次连接在调用方线程执行, 失败原因直接返回给调用方
    if (!tryConnectOnce(error)) {
        setState(State::Disconnected, "connect failed");
        return false;
    }

    setState(State::Connected, "connected");
    workerThread_ = std::thread(&UsbTransport::workerLoop, this);
    return true;
}

bool UsbTransport::tryConnectOnce(std::string* error) {
    AoaDevice device;
    if (!config_.devicePath.empty()) {
        // 调用方显式指定设备路径
        device.devicePath = config_.devicePath;
        AoaHost::parseVidPid(device.devicePath, device.vid, device.pid);
    } else if (!AoaHost::findAoaDevice(device, config_.preferredPid)) {
        // 未发现 AOA 配件模式设备: 尝试把支持 AOA 的设备切换到配件模式
        // (request 51 探测 -> 52 写入身份字符串 -> 53 启动; 失败则试下一个设备)
        bool switched = false;
        std::string switchError;
        const std::vector<AoaDevice> devices = AoaHost::enumerateUsbDevices();
        for (const AoaDevice& candidate : devices) {
            std::string err;
            if (AoaHost::switchToAccessoryMode(candidate, config_.accessoryInfo, &err)) {
                switched = true;
                break;
            }
            switchError = err;
        }
        if (!switched) {
            if (error != nullptr) {
                *error = switchError.empty() ? "未找到支持 AOA 的 USB 设备" : switchError;
            }
            return false;
        }

        // 等待设备重新枚举为 AOA 配件模式 (VID 0x18D1 / PID 0x2D01)
        if (!AoaHost::waitForAoaDevice(device, config_.preferredPid,
                                       config_.connectTimeoutMs)) {
            if (error != nullptr) {
                *error = "等待设备重新枚举为 AOA 模式超时";
            }
            return false;
        }
    }

    // WinUSB 绑定 (CreateFileW + WinUsb_Initialize + 查询管道 + RAW_IO)
    if (!host_.open(device.devicePath, error)) {
        return false;
    }

    if (!resolvePipes()) {
        if (error != nullptr) {
            *error = "设备缺少可用的 Bulk 端点 (需要视频 Bulk OUT + 控制 Bulk IN/OUT)";
        }
        host_.close();
        return false;
    }
    return true;
}

bool UsbTransport::resolvePipes() {
    // 会话刚建立, 尚无并发 IO, 直接读取管道表
    const std::vector<AoaPipe>& pipes = host_.pipes();
    std::vector<const AoaPipe*> bulkOut;
    std::vector<const AoaPipe*> bulkIn;
    for (const AoaPipe& pipe : pipes) {
        if (!pipe.isBulk) {
            continue;
        }
        (pipe.isIn ? bulkIn : bulkOut).push_back(&pipe);
    }
    if (bulkOut.empty() || bulkIn.empty()) {
        return false;
    }

    // 选择策略: 配置了端点地址则精确匹配 (不存在视为失败);
    // 否则按约定顺序分配 (fallbackIdx 越界时取最后一个)
    auto pick = [](const std::vector<const AoaPipe*>& list, uint8_t addr,
                   size_t fallbackIdx) -> UCHAR {
        if (addr != 0) {
            for (const AoaPipe* pipe : list) {
                if (pipe->pipeId == addr) {
                    return pipe->pipeId;
                }
            }
            return 0;
        }
        const size_t index = (std::min)(fallbackIdx, list.size() - 1);
        return list[index]->pipeId;
    };

    videoOutPipe_ = pick(bulkOut, config_.videoOutEndpoint, 0);     // 视频: 第 1 个 Bulk OUT
    controlOutPipe_ = pick(bulkOut, config_.controlOutEndpoint, 1); // 控制: 第 2 个 Bulk OUT
    controlInPipe_ = pick(bulkIn, config_.controlInEndpoint, 0);    // 控制: 第 1 个 Bulk IN

    return videoOutPipe_ != 0 && controlOutPipe_ != 0 && controlInPipe_ != 0;
}

void UsbTransport::disconnect() {
    stop_.store(true);
    stateCv_.notify_all();
    host_.cancelPendingIo();  // 唤醒阻塞中的读

    if (workerThread_.joinable()) {
        workerThread_.join();
    }
    host_.close();
    setState(State::Disconnected, "disconnect");
}

// ==================== 发送 ====================

bool UsbTransport::sendVideoFrame(uint64_t pts, uint8_t flags,
                                  const uint8_t* data, uint32_t size) {
    if (state_.load() != State::Connected || ioFailed_.load()) {
        return false;
    }

    // 序列化: [PTS(8B)][Flags(1B)][Size(4B)][Payload]
    const std::vector<uint8_t> frame = codec::encodeVideoFrame(pts, flags, data, size);

    std::lock_guard<std::mutex> lock(sendMutex_);
    if (state_.load() != State::Connected || ioFailed_.load()) {
        return false;
    }

    // 按 USB_BUFFER_SIZE (16384) 分块写入视频 Bulk OUT
    size_t offset = 0;
    while (offset < frame.size()) {
        const ULONG chunk = static_cast<ULONG>(
            (std::min)(frame.size() - offset, static_cast<size_t>(protocol::USB_BUFFER_SIZE)));
        const AoaIoResult result =
            host_.bulkWrite(videoOutPipe_, frame.data() + offset, chunk, config_.ioTimeoutMs);
        if (result != AoaIoResult::Ok) {
            // 写超时可能已有部分字节上线, 重试会破坏字节流, 一律按会话失败处理
            handleIoFailure("video bulk write");
            return false;
        }
        offset += chunk;
    }
    return true;
}

bool UsbTransport::sendControlMessage(protocol::CtrlMsgType type,
                                      const uint8_t* payload, uint16_t length) {
    if (state_.load() != State::Connected || ioFailed_.load()) {
        return false;
    }

    // 序列化: [Type(1B)][Length(2B, LE)][Payload]
    const std::vector<uint8_t> frame = codec::encodeCtrlFrame(type, payload, length);
    if (frame.empty()) {
        return false;  // 超出 CTRL_MSG_MAX_SIZE 或序列化失败
    }

    std::lock_guard<std::mutex> lock(sendMutex_);
    if (state_.load() != State::Connected || ioFailed_.load()) {
        return false;
    }

    const AoaIoResult result =
        host_.bulkWrite(controlOutPipe_, frame.data(),
                        static_cast<ULONG>(frame.size()), config_.ioTimeoutMs);
    if (result != AoaIoResult::Ok) {
        handleIoFailure("control bulk write");
        return false;
    }
    return true;
}

// ==================== 回调 ====================

void UsbTransport::setControlHandler(ControlHandler handler) {
    std::lock_guard<std::mutex> lock(handlerMutex_);
    controlHandler_ = std::move(handler);
}

void UsbTransport::setStateHandler(StateHandler handler) {
    std::lock_guard<std::mutex> lock(handlerMutex_);
    stateHandler_ = std::move(handler);
}

void UsbTransport::setState(State s, const char* reason) {
    const State prev = state_.exchange(s);
    if (prev == s) {
        return;
    }
    stateCv_.notify_all();
    StateHandler handler;
    {
        std::lock_guard<std::mutex> lock(handlerMutex_);
        handler = stateHandler_;
    }
    if (handler) {
        handler(s, reason);
    }
}

bool UsbTransport::waitConnected(DWORD timeoutMs) {
    std::unique_lock<std::mutex> lock(stateMutex_);
    return stateCv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                             [this] { return state_.load() == State::Connected; });
}

// ==================== worker 线程 ====================

void UsbTransport::workerLoop() {
    while (!stop_.load()) {
        // ---- 会话: 控制通道读循环 (本线程内) ----
        ioFailed_.store(false);
        sessionLoop();

        // ---- 会话结束, 关闭 WinUSB ----
        host_.close();
        if (stop_.load()) {
            break;
        }
        if (!config_.autoReconnect) {
            setState(State::Disconnected, "session closed");
            break;
        }

        // ---- 断线重连 (含重新执行 AOA 握手) ----
        setState(State::Reconnecting, "session lost");
        logLine("会话断开, 开始自动重连");
        while (!stop_.load()) {
            waitInterval();
            if (stop_.load()) {
                break;
            }
            std::string error;
            if (tryConnectOnce(&error)) {
                setState(State::Connected, "reconnected");
                logLine("重连成功");
                break;
            }
            logLine("重连失败, 稍后重试");
        }
    }
    setState(State::Disconnected, "worker exit");
}

void UsbTransport::sessionLoop() {
    std::vector<uint8_t> rx;                                // 控制帧重组缓冲
    std::vector<uint8_t> chunk(protocol::USB_BUFFER_SIZE);  // 16384, 对齐任意 wMaxPacketSize

    while (!stop_.load() && !ioFailed_.load()) {
        ULONG transferred = 0;
        const AoaIoResult result =
            host_.bulkRead(controlInPipe_, chunk.data(),
                           static_cast<ULONG>(chunk.size()), transferred,
                           config_.ioTimeoutMs);

        if (result == AoaIoResult::Timeout) {
            continue;  // 超时无数据, 非致命 (发送路径失败时 ioFailed_ 会终止循环)
        }
        if (result != AoaIoResult::Ok) {
            logLine("控制通道读失败, 会话终止");
            handleIoFailure("control bulk read");
            return;
        }

        rx.insert(rx.end(), chunk.begin(),
                  chunk.begin() + static_cast<std::ptrdiff_t>(transferred));

        // 重组并分发控制帧: [Type(1B)][Length(2B, LE)][Payload]
        size_t offset = 0;
        bool desync = false;
        while (rx.size() - offset >= sizeof(protocol::CtrlHeader)) {
            protocol::CtrlHeader header;
            if (!codec::decodeCtrlHeader(rx.data() + offset, rx.size() - offset, header)) {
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
                        rx.data() + offset,
                        static_cast<uint16_t>(total));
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

void UsbTransport::waitInterval() {
    std::unique_lock<std::mutex> lock(stateMutex_);
    stateCv_.wait_for(lock, std::chrono::milliseconds(config_.reconnectIntervalMs),
                      [this] { return stop_.load(); });
}

// ==================== 断线检测 ====================

void UsbTransport::handleIoFailure(const char* where) {
    // 仅置位 + 状态通知 + 唤醒阻塞中的读; 不做任何线程 join/spawn
    if (!ioFailed_.exchange(true)) {
        const bool willReconnect = config_.autoReconnect && !stop_.load();
        setState(willReconnect ? State::Reconnecting : State::Disconnected, where);
    }
    host_.cancelPendingIo();  // 让 sessionLoop 尽快退出
}

} // namespace transport
} // namespace uss
