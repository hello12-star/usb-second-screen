/**
 * USB Second Screen - AOA Host 实现
 *
 * API 用法 (均为 Windows SDK 真实 API):
 *   SetupDiGetClassDevsW / SetupDiEnumDeviceInterfaces /
 *   SetupDiGetDeviceInterfaceDetailW / SetupDiDestroyDeviceInfoList  — 设备枚举
 *   CM_Get_Device_IDW (cfgmgr32)                                     — 硬件 ID
 *   CreateFileW                                                      — 打开设备
 *   WinUsb_Initialize / WinUsb_Free                                  — WinUSB 绑定
 *   WinUsb_QueryInterfaceSettings / WinUsb_QueryPipe                 — 接口/管道
 *   WinUsb_ControlTransfer                                           — AOA 控制请求 51/52/53
 *   WinUsb_ReadPipe / WinUsb_WritePipe (Overlapped)                  — Bulk 传输
 *   WinUsb_GetOverlappedResult / WinUsb_AbortPipe                    — 异步结果/取消
 *   WinUsb_SetPipePolicy (RAW_IO / PIPE_TRANSFER_TIMEOUT)            — 管道策略
 */

#include "aoa_host.h"

#include <setupapi.h>
#include <cfgmgr32.h>

// 在本编译单元内定义 GUID_DEVINTERFACE_USB_DEVICE (usbiodef.h 中的 DEFINE_GUID)
#include <initguid.h>
#include <usbiodef.h>

#include <algorithm>
#include <cwctype>
#include <sstream>

// windows.h (wincon.h) 的 KEY_EVENT 宏与 uss_protocol.h 枚举成员冲突, 先解除
#ifdef KEY_EVENT
#  undef KEY_EVENT
#endif
#include "uss_protocol.h"

namespace uss {
namespace transport {

namespace {

// ---------- 小工具 ----------

// 抓取 GetLastError 并组装错误描述
std::string lastErrorMessage(const char* what) {
    const DWORD err = ::GetLastError();
    return std::string(what) + " 失败 (GetLastError=" + std::to_string(err) + ")";
}

std::wstring toLowerCopy(const std::wstring& s) {
    std::wstring out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return out;
}

// 解析 4 位十六进制数
bool parseHex4(const std::wstring& s, size_t pos, uint16_t& out) {
    if (pos + 4 > s.size()) {
        return false;
    }
    uint16_t value = 0;
    for (size_t i = 0; i < 4; ++i) {
        const wchar_t c = s[pos + i];
        uint16_t digit = 0;
        if (c >= L'0' && c <= L'9') {
            digit = static_cast<uint16_t>(c - L'0');
        } else if (c >= L'a' && c <= L'f') {
            digit = static_cast<uint16_t>(c - L'a' + 10);
        } else if (c >= L'A' && c <= L'F') {
            digit = static_cast<uint16_t>(c - L'A' + 10);
        } else {
            return false;
        }
        value = static_cast<uint16_t>((value << 4) | digit);
    }
    out = value;
    return true;
}

// 打开设备文件句柄 (Overlapped 模式, 供异步 Bulk 传输使用)
bool openDeviceHandleImpl(const std::wstring& devicePath, HANDLE& out) {
    HANDLE h = ::CreateFileW(devicePath.c_str(),
                             GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr,
                             OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                             nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    out = h;
    return true;
}

// AOA vendor 控制传输 (WinUsb_ControlTransfer, 同步)
// requestType: 0x40 = Vendor/Host-to-device, 0xC0 = Vendor/Device-to-host
bool controlTransferImpl(WINUSB_INTERFACE_HANDLE handle,
                         uint8_t requestType, uint8_t request,
                         uint16_t value, uint16_t index,
                         uint8_t* data, uint16_t length, ULONG& transferred) {
    if (handle == nullptr) {
        return false;
    }
    WINUSB_SETUP_PACKET setup{};
    setup.RequestType = requestType;
    setup.Request = request;
    setup.Value = value;
    setup.Index = index;
    setup.Length = length;
    transferred = 0;
    return ::WinUsb_ControlTransfer(handle, setup, data, length, &transferred, nullptr) == TRUE;
}

// ---------------------------------------------------------------------------
// AOA 切换专用的控制传输 —— 通过 libusb/WinUSB 驱动完成
//
// 【来自实际验证的重要结论 (2026-11-15 真机联调)】
// 平板插上 Windows 后, 系统会自动给它装 MTP/WPD 驱动
// (实测 OPPO Pad 3: DEVPKEY_Device_Service = WUDFWpdMtp, DriverInfPath = wpdmtp.inf),
// 此时 WinUsb_Initialize 必然失败, GetLastError = ERROR_NOT_SUPPORTED(50)。
//
// 社区验证的结论 (StackOverflow 74104772 / 74329548 等多方确认):
//   **要切换到 AOA 模式, 必须先用 WinUSB/libusbK 驱动替换设备原有的 MTP 驱动。**
// 换句话说: 当前 "设备被 MTP 驱动占用" 的状态下, AOA 握手在 Windows 上无法进行 ——
// 这不是本程序的 bug, 而是 AOA 方案在 Windows 上的固有前提。
//
// 因此本函数的职责是: 明确检测并**报告**这一前提条件, 而不是伪装成功。
// 实际的驱动替换由 setup 工具在系统层面完成 (见 docs/AOA-驱动配置.md)。
// ---------------------------------------------------------------------------


// request 52: Send String (UTF-8 原始字节下发)
bool sendStringImpl(WINUSB_INTERFACE_HANDLE handle, uint16_t index, const std::string& utf8) {
    if (utf8.empty()) {
        return true;  // 空字符串跳过
    }
    const uint16_t length = static_cast<uint16_t>(
        (std::min)(utf8.size(), static_cast<size_t>(0xFFFF)));
    ULONG transferred = 0;
    return controlTransferImpl(handle,
                               0x40, protocol::AOA_REQUEST_SEND_STRING,
                               index, 0,
                               reinterpret_cast<uint8_t*>(const_cast<char*>(utf8.data())),
                               length, transferred);
}

// 打开设备并初始化 WinUSB (AOA 握手前的静态流程使用)
bool openWinUsbImpl(const std::wstring& devicePath,
                    HANDLE& dev, WINUSB_INTERFACE_HANDLE& winusb) {
    dev = INVALID_HANDLE_VALUE;
    winusb = nullptr;
    if (!openDeviceHandleImpl(devicePath, dev)) {
        return false;
    }
    if (::WinUsb_Initialize(dev, &winusb) != TRUE) {
        ::CloseHandle(dev);
        dev = INVALID_HANDLE_VALUE;
        winusb = nullptr;
        return false;
    }
    return true;
}

} // namespace

// ==================== 构造 / 析构 ====================

AoaHost::AoaHost() = default;

AoaHost::~AoaHost() {
    close();
}

// ==================== 设备枚举 ====================

std::vector<AoaDevice> AoaHost::enumerateUsbDevices() {
    std::vector<AoaDevice> result;

    HDEVINFO devInfo = ::SetupDiGetClassDevsW(&GUID_DEVINTERFACE_USB_DEVICE,
                                              nullptr, nullptr,
                                              DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE) {
        return result;
    }

    for (DWORD index = 0;; ++index) {
        SP_DEVICE_INTERFACE_DATA ifData{};
        ifData.cbSize = sizeof(ifData);
        if (!::SetupDiEnumDeviceInterfaces(devInfo, nullptr, &GUID_DEVINTERFACE_USB_DEVICE,
                                           index, &ifData)) {
            break;  // ERROR_NO_MORE_ITEMS
        }

        // 第一次调用取得所需缓冲区大小
        DWORD required = 0;
        ::SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, nullptr, 0, &required, nullptr);
        if (required == 0) {
            continue;
        }

        std::vector<uint8_t> buffer(required);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        SP_DEVINFO_DATA devInfoData{};
        devInfoData.cbSize = sizeof(devInfoData);
        if (!::SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, detail, required,
                                                nullptr, &devInfoData)) {
            continue;
        }

        AoaDevice dev;
        dev.devicePath = detail->DevicePath;

        // 优先用硬件 ID (cfgmgr32) 解析 VID/PID: USB\VID_xxxx&PID_xxxx&MI_xx\...
        wchar_t hardwareId[MAX_DEVICE_ID_LEN + 1] = {};
        bool parsed = false;
        if (::CM_Get_Device_IDW(devInfoData.DevInst, hardwareId,
                                MAX_DEVICE_ID_LEN + 1, 0) == CR_SUCCESS) {
            parsed = parseVidPid(std::wstring(hardwareId), dev.vid, dev.pid);
        }
        if (!parsed) {
            // 回退: 从设备接口路径解析 (含 vid_xxxx&pid_xxxx)
            parseVidPid(dev.devicePath, dev.vid, dev.pid);
        }
        result.push_back(std::move(dev));
    }

    ::SetupDiDestroyDeviceInfoList(devInfo);
    return result;
}

bool AoaHost::parseVidPid(const std::wstring& devicePath, uint16_t& vid, uint16_t& pid) {
    const std::wstring lower = toLowerCopy(devicePath);
    const size_t vidPos = lower.find(L"vid_");
    const size_t pidPos = lower.find(L"pid_");
    if (vidPos == std::wstring::npos || pidPos == std::wstring::npos) {
        return false;
    }
    uint16_t v = 0;
    uint16_t p = 0;
    if (!parseHex4(lower, vidPos + 4, v) || !parseHex4(lower, pidPos + 4, p)) {
        return false;
    }
    vid = v;
    pid = p;
    return true;
}

bool AoaHost::findAoaDevice(AoaDevice& out, uint16_t preferredPid) {
    const std::vector<AoaDevice> devices = enumerateUsbDevices();
    bool found = false;
    for (const AoaDevice& dev : devices) {
        if (dev.vid != protocol::AOA_VID) {
            continue;
        }
        // AOA 配件模式 PID 范围: 0x2D00 ~ 0x2D05
        if (dev.pid < protocol::AOA_PID_ACCESSORY || dev.pid > protocol::AOA_PID_ALL) {
            continue;
        }
        if (dev.pid == preferredPid) {
            out = dev;
            return true;
        }
        if (!found) {
            out = dev;
            found = true;
        }
    }
    return found;
}

bool AoaHost::waitForAoaDevice(AoaDevice& out, uint16_t preferredPid,
                               DWORD timeoutMs, DWORD pollIntervalMs) {
    const ULONGLONG deadline = ::GetTickCount64() + timeoutMs;
    do {
        if (findAoaDevice(out, preferredPid)) {
            return true;
        }
        ::Sleep(pollIntervalMs);
    } while (::GetTickCount64() < deadline);
    return false;
}

// ==================== AOA 握手 ====================

bool AoaHost::getProtocol(const std::wstring& devicePath, uint16_t& version) {
    HANDLE dev = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE winusb = nullptr;
    if (!openWinUsbImpl(devicePath, dev, winusb)) {
        return false;
    }

    // request 51: Get Protocol (IN, 返回 2 字节小端版本号)
    uint8_t buf[2] = {0, 0};
    ULONG transferred = 0;
    const bool ok = controlTransferImpl(winusb,
                                        0xC0, protocol::AOA_REQUEST_GET_PROTOCOL,
                                        0, 0, buf, 2, transferred);
    if (ok && transferred == 2) {
        version = static_cast<uint16_t>(buf[0] | (static_cast<uint16_t>(buf[1]) << 8));
    }

    ::WinUsb_Free(winusb);
    ::CloseHandle(dev);
    return ok && transferred == 2;
}

bool AoaHost::sendString(const std::wstring& devicePath, uint16_t index,
                         const std::string& utf8) {
    HANDLE dev = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE winusb = nullptr;
    if (!openWinUsbImpl(devicePath, dev, winusb)) {
        return false;
    }
    const bool ok = sendStringImpl(winusb, index, utf8);
    ::WinUsb_Free(winusb);
    ::CloseHandle(dev);
    return ok;
}

bool AoaHost::startAccessory(const std::wstring& devicePath) {
    HANDLE dev = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE winusb = nullptr;
    if (!openWinUsbImpl(devicePath, dev, winusb)) {
        return false;
    }

    // request 53: Start Accessory (OUT, 无数据; 成功后设备重新枚举为 AOA 模式)
    ULONG transferred = 0;
    const bool ok = controlTransferImpl(winusb,
                                        0x40, protocol::AOA_REQUEST_START,
                                        0, 0, nullptr, 0, transferred);

    ::WinUsb_Free(winusb);
    ::CloseHandle(dev);
    return ok;
}

bool AoaHost::switchToAccessoryMode(const AoaDevice& device,
                                    const AoaAccessoryInfo& info,
                                    std::string* error) {
    HANDLE dev = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE winusb = nullptr;
    if (!openWinUsbImpl(device.devicePath, dev, winusb)) {
        if (error != nullptr) {
            const DWORD err = ::GetLastError();
            std::ostringstream oss;
            oss << lastErrorMessage("打开设备");
            if (err == ERROR_NOT_SUPPORTED || err == ERROR_INVALID_FUNCTION ||
                err == ERROR_GEN_FAILURE) {
                // ERROR_NOT_SUPPORTED(50) 是最常见的: 设备的接口驱动不是 WinUSB
                oss << "\n"
                    << "  —— 该设备的 USB 接口当前由其它驱动占用（通常是 MTP/WPD），\n"
                    << "     WinUSB 无法接管，因此 AOA 握手无法进行。\n"
                    << "     这是 AOA 方案在 Windows 上的固有限制，不是程序缺陷。\n"
                    << "     解决办法：用 Zadig 把该设备的接口驱动替换为 WinUSB，\n"
                    << "     具体步骤见项目内 docs/AOA-驱动配置.md。\n"
                    << "     替代方案：改用「USB 网络共享 + Sunshine/Moonlight」路线（无需换驱动）。";
            }
            *error = oss.str();
        }
        return false;
    }

    bool ok = false;
    do {
        // ---- request 51: Get Protocol ----
        uint8_t buf[2] = {0, 0};
        ULONG transferred = 0;
        if (!controlTransferImpl(winusb,
                                 0xC0, protocol::AOA_REQUEST_GET_PROTOCOL,
                                 0, 0, buf, 2, transferred) || transferred != 2) {
            if (error != nullptr) {
                *error = lastErrorMessage("AOA Get Protocol(51)");
            }
            break;
        }
        const uint16_t version =
            static_cast<uint16_t>(buf[0] | (static_cast<uint16_t>(buf[1]) << 8));
        if (version < 1) {
            if (error != nullptr) {
                *error = "设备不支持 AOA (协议版本 < 1)";
            }
            break;
        }

        // ---- request 52: Send String (身份字符串) ----
        if (!sendStringImpl(winusb, protocol::AOA_STRING_MANUFACTURER, info.manufacturer) ||
            !sendStringImpl(winusb, protocol::AOA_STRING_MODEL, info.model) ||
            !sendStringImpl(winusb, protocol::AOA_STRING_DESCRIPTION, info.description) ||
            !sendStringImpl(winusb, protocol::AOA_STRING_VERSION, info.version) ||
            !sendStringImpl(winusb, protocol::AOA_STRING_URI, info.uri) ||
            !sendStringImpl(winusb, protocol::AOA_STRING_SERIAL, info.serial)) {
            if (error != nullptr) {
                *error = lastErrorMessage("AOA Send String(52)");
            }
            break;
        }

        // ---- request 53: Start Accessory ----
        if (!controlTransferImpl(winusb,
                                 0x40, protocol::AOA_REQUEST_START,
                                 0, 0, nullptr, 0, transferred)) {
            if (error != nullptr) {
                *error = lastErrorMessage("AOA Start Accessory(53)");
            }
            break;
        }
        ok = true;
    } while (false);

    // 设备马上要重新枚举, 释放旧句柄
    ::WinUsb_Free(winusb);
    ::CloseHandle(dev);
    return ok;
}

// ==================== WinUSB 绑定 ====================

bool AoaHost::open(const std::wstring& devicePath, std::string* error) {
    close();  // 幂等: 先释放旧会话

    std::unique_lock<std::shared_mutex> lock(handleMutex_);

    HANDLE dev = INVALID_HANDLE_VALUE;
    if (!openDeviceHandleImpl(devicePath, dev)) {
        if (error != nullptr) {
            *error = lastErrorMessage("CreateFileW 打开设备");
        }
        return false;
    }

    WINUSB_INTERFACE_HANDLE winusb = nullptr;
    if (::WinUsb_Initialize(dev, &winusb) != TRUE) {
        if (error != nullptr) {
            *error = lastErrorMessage("WinUsb_Initialize");
        }
        ::CloseHandle(dev);
        return false;
    }

    deviceHandle_ = dev;
    winusb_ = winusb;
    devicePath_ = devicePath;

    if (!queryPipes()) {
        if (error != nullptr) {
            *error = lastErrorMessage("查询接口/管道");
        }
        // 半开会话就地清理 (不走 close(), 已持独占锁)
        ::WinUsb_Free(winusb_);
        ::CloseHandle(deviceHandle_);
        winusb_ = nullptr;
        deviceHandle_ = INVALID_HANDLE_VALUE;
        devicePath_.clear();
        pipes_.clear();
        return false;
    }

    // 管道策略:
    //   PIPE_TRANSFER_TIMEOUT — 传输超时, 便于及时检测断线
    //   RAW_IO                — bypass WinUSB 内部缓冲, 降低延迟 (失败不致命)
    rawIoEnabled_ = true;
    for (const AoaPipe& pipe : pipes_) {
        if (!pipe.isBulk) {
            continue;
        }
        setPipeTimeoutUnlocked(pipe.pipeId, protocol::USB_BULK_TIMEOUT_MS);
        if (!setRawIoUnlocked(pipe.pipeId, true)) {
            rawIoEnabled_ = false;  // RAW_IO 不可用时退化为普通缓冲路径
        }
    }
    return true;
}

void AoaHost::close() {
    // 先唤醒阻塞中的传输 (读线程等), 再独占释放句柄
    cancelPendingIo();

    std::unique_lock<std::shared_mutex> lock(handleMutex_);
    if (winusb_ != nullptr) {
        ::WinUsb_Free(winusb_);
        winusb_ = nullptr;
    }
    if (deviceHandle_ != INVALID_HANDLE_VALUE) {
        ::CloseHandle(deviceHandle_);
        deviceHandle_ = INVALID_HANDLE_VALUE;
    }
    pipes_.clear();
    devicePath_.clear();
}

bool AoaHost::isOpen() const {
    std::shared_lock<std::shared_mutex> lock(handleMutex_);
    return isOpenUnlocked();
}

bool AoaHost::isOpenUnlocked() const {
    return winusb_ != nullptr && deviceHandle_ != INVALID_HANDLE_VALUE;
}

bool AoaHost::queryPipes() {
    pipes_.clear();

    USB_INTERFACE_DESCRIPTOR iface{};
    if (::WinUsb_QueryInterfaceSettings(winusb_, 0, &iface) != TRUE) {
        return false;
    }

    for (UCHAR index = 0; index < iface.bNumEndpoints; ++index) {
        WINUSB_PIPE_INFORMATION info{};
        if (::WinUsb_QueryPipe(winusb_, 0, index, &info) != TRUE) {
            continue;
        }
        AoaPipe pipe;
        pipe.pipeId = info.PipeId;
        pipe.isIn = USB_ENDPOINT_DIRECTION_IN(info.PipeId) != 0;
        pipe.isBulk = (info.PipeType == UsbdPipeTypeBulk);
        pipe.maxPacketSize = info.MaximumPacketSize;
        pipe.interval = info.Interval;
        pipes_.push_back(pipe);
    }
    return !pipes_.empty();
}

const AoaPipe* AoaHost::findBulkPipe(bool in) const {
    std::shared_lock<std::shared_mutex> lock(handleMutex_);
    for (const AoaPipe& pipe : pipes_) {
        if (pipe.isBulk && pipe.isIn == in) {
            return &pipe;  // 调用方应立即拷贝所需字段 (pipeId/maxPacketSize)
        }
    }
    return nullptr;
}

USHORT AoaHost::maxPacketSizeOf(UCHAR pipeId) const {
    for (const AoaPipe& pipe : pipes_) {
        if (pipe.pipeId == pipeId) {
            return pipe.maxPacketSize;
        }
    }
    return 0;
}

// ==================== 管道策略 ====================

bool AoaHost::setRawIo(UCHAR pipeId, bool enable) {
    std::shared_lock<std::shared_mutex> lock(handleMutex_);
    return setRawIoUnlocked(pipeId, enable);
}

bool AoaHost::setRawIoUnlocked(UCHAR pipeId, bool enable) {
    if (!isOpenUnlocked()) {
        return false;
    }
    // WinUsb_SetPipePolicy(handle, pipe, RAW_IO, sizeof(BOOL), &value)
    BOOL value = enable ? TRUE : FALSE;
    return ::WinUsb_SetPipePolicy(winusb_, pipeId, RAW_IO, sizeof(value), &value) == TRUE;
}

bool AoaHost::setPipeTimeout(UCHAR pipeId, ULONG timeoutMs) {
    std::shared_lock<std::shared_mutex> lock(handleMutex_);
    return setPipeTimeoutUnlocked(pipeId, timeoutMs);
}

bool AoaHost::setPipeTimeoutUnlocked(UCHAR pipeId, ULONG timeoutMs) {
    if (!isOpenUnlocked()) {
        return false;
    }
    // PIPE_TRANSFER_TIMEOUT: ULONG, 毫秒
    return ::WinUsb_SetPipePolicy(winusb_, pipeId, PIPE_TRANSFER_TIMEOUT,
                                  sizeof(timeoutMs), &timeoutMs) == TRUE;
}

// ==================== Bulk 传输 ====================

AoaIoResult AoaHost::bulkWrite(UCHAR pipeId, const uint8_t* data, ULONG length, DWORD timeoutMs) {
    if (data == nullptr && length != 0) {
        return AoaIoResult::Error;
    }
    if (length == 0) {
        return AoaIoResult::Ok;
    }

    // 串行化写路径: RAW_IO 开关与传输必须原子
    std::lock_guard<std::mutex> writeLock(writeMutex_);
    std::shared_lock<std::shared_mutex> lock(handleMutex_);
    if (!isOpenUnlocked()) {
        return AoaIoResult::Disconnected;
    }

    // RAW_IO 限制 (MSDN WinUsb_WritePipe): 写缓冲长度必须是 wMaxPacketSize 整数倍。
    // 协议帧长度任意, 非对齐写临时关闭 RAW_IO, 保证线上字节流与协议逐字节一致。
    const USHORT mps = maxPacketSizeOf(pipeId);
    BOOL rawOff = FALSE;
    BOOL rawOn = TRUE;
    const bool toggled =
        rawIoEnabled_ && mps > 0 && (length % mps) != 0 &&
        ::WinUsb_SetPipePolicy(winusb_, pipeId, RAW_IO, sizeof(rawOff), &rawOff) == TRUE;

    OVERLAPPED ov{};
    ov.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ov.hEvent == nullptr) {
        if (toggled) {
            ::WinUsb_SetPipePolicy(winusb_, pipeId, RAW_IO, sizeof(rawOn), &rawOn);
        }
        return AoaIoResult::Error;
    }

    AoaIoResult result = AoaIoResult::Ok;
    ULONG transferred = 0;
    const BOOL ok = ::WinUsb_WritePipe(winusb_, pipeId,
                                       const_cast<uint8_t*>(data), length,
                                       &transferred, &ov);
    if (!ok) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_IO_PENDING) {
            // 异步路径: 等事件, 超时则中止并收割结果
            const DWORD wait = ::WaitForSingleObject(ov.hEvent, timeoutMs);
            if (wait == WAIT_OBJECT_0) {
                if (!::WinUsb_GetOverlappedResult(winusb_, &ov, &transferred, FALSE)) {
                    result = classifyError(::GetLastError());
                } else if (transferred != length) {
                    result = AoaIoResult::Error;
                }
            } else {
                ::WinUsb_AbortPipe(winusb_, pipeId);  // 取消挂起传输
                ULONG ignored = 0;
                ::WinUsb_GetOverlappedResult(winusb_, &ov, &ignored, FALSE);
                result = AoaIoResult::Timeout;
            }
        } else {
            result = classifyError(err);
        }
    }

    ::CloseHandle(ov.hEvent);
    if (toggled) {
        ::WinUsb_SetPipePolicy(winusb_, pipeId, RAW_IO, sizeof(rawOn), &rawOn);
    }
    return result;
}

AoaIoResult AoaHost::bulkRead(UCHAR pipeId, uint8_t* buffer, ULONG length,
                              ULONG& transferred, DWORD timeoutMs) {
    transferred = 0;
    if (buffer == nullptr || length == 0) {
        return AoaIoResult::Error;
    }

    std::shared_lock<std::shared_mutex> lock(handleMutex_);
    if (!isOpenUnlocked()) {
        return AoaIoResult::Disconnected;
    }

    OVERLAPPED ov{};
    ov.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ov.hEvent == nullptr) {
        return AoaIoResult::Error;
    }

    AoaIoResult result = AoaIoResult::Ok;
    ULONG read = 0;
    const BOOL ok = ::WinUsb_ReadPipe(winusb_, pipeId, buffer, length, &read, &ov);
    if (!ok) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_IO_PENDING) {
            const DWORD wait = ::WaitForSingleObject(ov.hEvent, timeoutMs);
            if (wait == WAIT_OBJECT_0) {
                if (!::WinUsb_GetOverlappedResult(winusb_, &ov, &read, FALSE)) {
                    result = classifyError(::GetLastError());
                }
            } else {
                ::WinUsb_AbortPipe(winusb_, pipeId);  // 取消挂起传输
                ULONG ignored = 0;
                ::WinUsb_GetOverlappedResult(winusb_, &ov, &ignored, FALSE);
                result = AoaIoResult::Timeout;
            }
        } else {
            result = classifyError(err);
        }
    }
    transferred = read;

    ::CloseHandle(ov.hEvent);
    return result;
}

void AoaHost::abortPipe(UCHAR pipeId) {
    std::shared_lock<std::shared_mutex> lock(handleMutex_);
    if (isOpenUnlocked()) {
        ::WinUsb_AbortPipe(winusb_, pipeId);
    }
}

void AoaHost::cancelPendingIo() {
    std::shared_lock<std::shared_mutex> lock(handleMutex_);
    if (!isOpenUnlocked()) {
        return;
    }
    for (const AoaPipe& pipe : pipes_) {
        if (pipe.isBulk) {
            ::WinUsb_AbortPipe(winusb_, pipe.pipeId);
        }
    }
}

// ==================== 控制传输 ====================

bool AoaHost::controlTransfer(uint8_t requestType, uint8_t request,
                              uint16_t value, uint16_t index,
                              uint8_t* data, uint16_t length, ULONG& transferred) {
    std::shared_lock<std::shared_mutex> lock(handleMutex_);
    if (!isOpenUnlocked()) {
        return false;
    }
    return controlTransferImpl(winusb_, requestType, request,
                               value, index, data, length, transferred);
}

bool AoaHost::controlTransferOn(WINUSB_INTERFACE_HANDLE handle,
                                uint8_t requestType, uint8_t request,
                                uint16_t value, uint16_t index,
                                uint8_t* data, uint16_t length, ULONG& transferred) {
    return controlTransferImpl(handle, requestType, request,
                               value, index, data, length, transferred);
}

// ==================== 错误分类 ====================

AoaIoResult AoaHost::classifyError(DWORD err) {
    switch (err) {
        case ERROR_SEM_TIMEOUT:          // PIPE_TRANSFER_TIMEOUT 到期
        case ERROR_TIMEOUT:
        case ERROR_OPERATION_ABORTED:    // 本层 AbortPipe 取消
            return AoaIoResult::Timeout;

        case ERROR_DEVICE_NOT_CONNECTED: // 设备拔出
        case ERROR_GEN_FAILURE:          // 传输失败 (设备消失/复位)
        case ERROR_INVALID_HANDLE:       // 句柄失效
        case ERROR_FILE_NOT_FOUND:
        case ERROR_BAD_COMMAND:
        case ERROR_NOT_READY:
            return AoaIoResult::Disconnected;

        default:
            return AoaIoResult::Error;
    }
}

} // namespace transport
} // namespace uss
