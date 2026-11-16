/**
 * USB Second Screen - AOA (Android Open Accessory) Host 通信层
 *
 * 职责:
 *   1. USB 设备枚举 (SetupAPI: SetupDiGetClassDevsW / SetupDiEnumDeviceInterfaces /
 *      SetupDiGetDeviceInterfaceDetailW)
 *   2. AOA 握手 (WinUsb_ControlTransfer 发送 vendor 请求 51/52/53):
 *        51 = Get Protocol     (IN , bmRequestType 0xC0, 返回 AOA 版本 uint16_t)
 *        52 = Send String      (OUT, bmRequestType 0x40, 设置 manufacturer/model/...)
 *        53 = Start Accessory  (OUT, bmRequestType 0x40, 设备切换到 AOA 模式)
 *   3. 等待设备重新枚举为 VID 0x18D1 / PID 0x2D01 (AOA 配件模式)
 *   4. WinUSB 绑定 (CreateFileW -> WinUsb_Initialize -> WinUsb_QueryInterfaceSettings
 *      -> WinUsb_QueryPipe)
 *   5. Bulk 传输 (WinUsb_ReadPipe / WinUsb_WritePipe + Overlapped + 事件)
 *   6. 管道策略 (WinUsb_SetPipePolicy: RAW_IO / PIPE_TRANSFER_TIMEOUT)
 */

#pragma once

#if !defined(_WIN32)
#  error "uss::transport 仅支持 Windows 平台 (WinUSB)"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
// 目标系统版本: Windows 7+ (WinUSB / GetTickCount64 可见)
#ifndef _WIN32_WINNT
#  define _WIN32_WINNT 0x0601
#endif

#include <windows.h>
#include <usb.h>        // USBD_PIPE_TYPE, USB_INTERFACE_DESCRIPTOR (经 usb100.h)
#include <winusbio.h>   // WINUSB_PIPE_INFORMATION
#include <winusb.h>     // WinUsb_* 函数

#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

namespace uss {
namespace transport {

// ==================== 枚举结果 ====================

// 一个 USB 设备接口 (由 SetupAPI 枚举得到)
struct AoaDevice {
    std::wstring devicePath;  // 设备接口路径 (CreateFileW 打开用)
    uint16_t vid = 0;         // 从硬件 ID 解析的 VID
    uint16_t pid = 0;         // 从硬件 ID 解析的 PID
};

// AOA 配件身份字符串 (request 52 下发, Android 侧据此识别配件)
struct AoaAccessoryInfo {
    std::string manufacturer = "DeepSeek Harness";
    std::string model        = "USB Second Screen";
    std::string description  = "USS Display Accessory";
    std::string version      = "1.0.0";
    std::string uri;          // 可空
    std::string serial;       // 可空
};

// WinUSB 管道描述
struct AoaPipe {
    UCHAR  pipeId = 0;          // bEndpointAddress (bit7=1 为 IN)
    bool   isIn = false;
    bool   isBulk = false;
    USHORT maxPacketSize = 0;
    UCHAR  interval = 0;
};

// Bulk 传输结果分类 (用于断线检测)
enum class AoaIoResult {
    Ok,            // 全部字节传输完成
    Timeout,       // 超时, 设备仍在线 (非致命)
    Disconnected,  // 设备断开 / 句柄失效 (需要重连)
    Error,         // 其他错误
};

// ==================== AOA Host ====================

class AoaHost {
public:
    AoaHost();
    ~AoaHost();

    AoaHost(const AoaHost&) = delete;
    AoaHost& operator=(const AoaHost&) = delete;

    // ---------- 设备枚举 (SetupAPI) ----------

    // 枚举当前系统所有 USB 设备接口 (GUID_DEVINTERFACE_USB_DEVICE)
    static std::vector<AoaDevice> enumerateUsbDevices();

    // 从设备路径解析 VID/PID (大小写不敏感, 形如 vid_xxxx&pid_xxxx)
    static bool parseVidPid(const std::wstring& devicePath, uint16_t& vid, uint16_t& pid);

    // 查找已处于 AOA 配件模式的设备 (VID 0x18D1, PID 0x2D00~0x2D05);
    // 优先返回 PID == preferredPid 的设备
    static bool findAoaDevice(AoaDevice& out, uint16_t preferredPid);

    // 轮询等待设备重新枚举为 AOA 配件模式
    static bool waitForAoaDevice(AoaDevice& out, uint16_t preferredPid,
                                 DWORD timeoutMs, DWORD pollIntervalMs = 500);

    // ---------- AOA 握手 (WinUsb_ControlTransfer) ----------

    // request 51: Get Protocol, 返回 AOA 协议版本 (1 = accessory, 2 = +audio)
    static bool getProtocol(const std::wstring& devicePath, uint16_t& version);

    // request 52: Send String, index 见 AOA_STRING_* (uss_protocol.h)
    static bool sendString(const std::wstring& devicePath, uint16_t index,
                           const std::string& utf8);

    // request 53: Start Accessory (设备随后重新枚举为 AOA 模式)
    static bool startAccessory(const std::wstring& devicePath);

    // 完整切换流程: 探测协议版本 -> 下发身份字符串 -> 启动配件模式
    static bool switchToAccessoryMode(const AoaDevice& device,
                                      const AoaAccessoryInfo& info,
                                      std::string* error = nullptr);

    // ---------- WinUSB 绑定 ----------

    // CreateFileW + WinUsb_Initialize + 查询接口/管道 + 配置 RAW_IO
    bool open(const std::wstring& devicePath, std::string* error = nullptr);
    // 中止挂起 IO, WinUsb_Free + CloseHandle
    void close();
    bool isOpen() const;

    const std::wstring& devicePath() const { return devicePath_; }
    const std::vector<AoaPipe>& pipes() const { return pipes_; }
    // 查找第一个 Bulk 管道 (in=true 找 Bulk IN, false 找 Bulk OUT)
    const AoaPipe* findBulkPipe(bool in) const;

    // ---------- 管道策略 ----------

    // RAW_IO: WinUsb_SetPipePolicy(handle, pipe, RAW_IO, ...), bypass WinUSB 内部缓冲
    bool setRawIo(UCHAR pipeId, bool enable);
    // PIPE_TRANSFER_TIMEOUT (毫秒)
    bool setPipeTimeout(UCHAR pipeId, ULONG timeoutMs);

    // ---------- Bulk 传输 (Overlapped + 事件) ----------
    // 内部按 USB_BUFFER_SIZE 分块; 写缓冲 16384 字节

    AoaIoResult bulkWrite(UCHAR pipeId, const uint8_t* data, ULONG length, DWORD timeoutMs);
    AoaIoResult bulkRead(UCHAR pipeId, uint8_t* buffer, ULONG length,
                         ULONG& transferred, DWORD timeoutMs);

    // 中止指定管道上所有挂起传输 (用于停止阻塞中的读写)
    void abortPipe(UCHAR pipeId);
    // 中止全部管道的挂起传输
    void cancelPendingIo();

    // ---------- 控制传输 (AOA vendor 请求, 同步) ----------
    // requestType: 0x40 (Host-to-device) / 0xC0 (Device-to-host)
    bool controlTransfer(uint8_t requestType, uint8_t request,
                         uint16_t value, uint16_t index,
                         uint8_t* data, uint16_t length, ULONG& transferred);

    WINUSB_INTERFACE_HANDLE handle() const { return winusb_; }

private:
    // 在给定 WinUSB 句柄上执行控制传输 (静态辅助, 供 AOA 握手使用)
    static bool controlTransferOn(WINUSB_INTERFACE_HANDLE handle,
                                  uint8_t requestType, uint8_t request,
                                  uint16_t value, uint16_t index,
                                  uint8_t* data, uint16_t length, ULONG& transferred);

    bool queryPipes();
    USHORT maxPacketSizeOf(UCHAR pipeId) const;
    static AoaIoResult classifyError(DWORD err);

    // 不加锁内部版本 (仅在已持有 handleMutex_ 时调用, 避免自死锁)
    bool isOpenUnlocked() const;
    bool setRawIoUnlocked(UCHAR pipeId, bool enable);
    bool setPipeTimeoutUnlocked(UCHAR pipeId, ULONG timeoutMs);

    // 句柄生命周期锁: IO 操作持共享锁, close() 持独占锁,
    // 保证 WinUsb_Free/CloseHandle 不会与在途传输并发
    mutable std::shared_mutex handleMutex_;
    std::mutex writeMutex_;   // 串行化写路径 (RAW_IO 切换需要原子性)

    HANDLE deviceHandle_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE winusb_ = nullptr;
    std::wstring devicePath_;
    std::vector<AoaPipe> pipes_;
    bool rawIoEnabled_ = true;  // bulk 管道当前是否启用 RAW_IO
};

} // namespace transport
} // namespace uss
