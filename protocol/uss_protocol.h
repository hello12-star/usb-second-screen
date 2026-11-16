/**
 * USB Second Screen - 通信协议定义
 * 
 * 协议版本: 1
 * 
 * 通道分离设计:
 *   - 视频通道 (Bulk OUT): 大块数据, 高吞吐
 *   - 控制通道 (Bulk IN):  小包, 低延迟, 双向
 * 
 * 帧格式参考 scrcpy 协议设计
 */

#pragma once
#include <cstdint>

// 防御性清理: wincon.h 的 KEY_EVENT 宏会与下方 CtrlMsgType::KEY_EVENT 枚举成员冲突
#ifdef KEY_EVENT
#undef KEY_EVENT
#endif

namespace uss {
namespace protocol {

// ==================== 协议版本 ====================
constexpr uint8_t PROTOCOL_VERSION_MAJOR = 1;
constexpr uint8_t PROTOCOL_VERSION_MINOR = 0;

// ==================== AOA 设备标识 ====================
// Google AOA VID/PID
constexpr uint16_t AOA_VID = 0x18D1;
constexpr uint16_t AOA_PID_ACCESSORY       = 0x2D00;
constexpr uint16_t AOA_PID_ACCESSORY_ADB   = 0x2D01;  // 开发期使用
constexpr uint16_t AOA_PID_AUDIO           = 0x2D02;
constexpr uint16_t AOA_PID_AUDIO_ADB       = 0x2D03;
constexpr uint16_t AOA_PID_ACCESSORY_AUDIO = 0x2D04;
constexpr uint16_t AOA_PID_ALL             = 0x2D05;

// AOA 控制请求码
constexpr uint8_t AOA_REQUEST_GET_PROTOCOL = 51;
constexpr uint8_t AOA_REQUEST_SEND_STRING  = 52;
constexpr uint8_t AOA_REQUEST_START        = 53;
constexpr uint8_t AOA_REQUEST_AUDIO_START  = 54;
constexpr uint8_t AOA_REQUEST_AUDIO_STOP   = 55;
constexpr uint8_t AOA_REQUEST_AUDIO_WRITE  = 56;

// AOA 字符串描述符索引
constexpr uint16_t AOA_STRING_MANUFACTURER = 0;
constexpr uint16_t AOA_STRING_MODEL        = 1;
constexpr uint16_t AOA_STRING_DESCRIPTION  = 2;
constexpr uint16_t AOA_STRING_VERSION      = 3;
constexpr uint16_t AOA_STRING_URI          = 4;
constexpr uint16_t AOA_STRING_SERIAL       = 5;

// ==================== USB 传输参数 ====================
constexpr uint32_t USB_BUFFER_SIZE = 16384;  // Android 推荐值, 必须 >= 4096
constexpr uint32_t USB_BULK_TIMEOUT_MS = 1000;

// ==================== 控制消息类型 ====================
enum class CtrlMsgType : uint8_t {
    // 握手与状态
    HANDSHAKE_REQUEST  = 0x01,   // Windows → Android
    HANDSHAKE_RESPONSE = 0x02,   // Android → Windows
    HEARTBEAT          = 0x03,   // 双向
    DISCONNECT         = 0x04,   // 双向

    // 配置
    CONFIG_VIDEO       = 0x10,   // Windows → Android (分辨率/码率/编码格式)
    CONFIG_RESPONSE    = 0x11,   // Android → Windows
    ORIENTATION_CHANGE = 0x12,   // Android → Windows (横竖屏切换)

    // 输入事件 (Android → Windows)
    TOUCH_EVENT        = 0x20,
    TOUCH_CANCEL       = 0x21,
    STYLUS_EVENT       = 0x22,
    KEY_EVENT          = 0x23,
    SCROLL_EVENT       = 0x24,

    // 视频控制
    REQUEST_IDR        = 0x30,   // Android → Windows (请求关键帧)
    VIDEO_STATS        = 0x31,   // Android → Windows (解码统计)
    BITRATE_ADAPT      = 0x32,   // 双向 (码率调整)
};

// ==================== 编码格式 ====================
enum class VideoCodec : uint8_t {
    H264 = 0x00,
    H265 = 0x01,
    AV1  = 0x02,
};

// ==================== 视频帧标志位 ====================
namespace FrameFlag {
    constexpr uint8_t KEY_FRAME    = 0x80;  // IDR 关键帧
    constexpr uint8_t CONFIG_FRAME = 0x40;  // SPS/PPS/VPS 配置包
    constexpr uint8_t END_OF_STREAM = 0x20; // 流结束
    constexpr uint8_t ORIENTATION  = 0x10;  // 附带旋转信息
}

// ==================== 控制消息帧格式 ====================
// 所有控制消息共享统一头部:
// [Type(1B)] [Length(2B, LE)] [Payload(变长)]
// Total = 3 + Length

#pragma pack(push, 1)

struct CtrlHeader {
    uint8_t  type;      // CtrlMsgType
    uint16_t length;    // payload 长度 (不含头部)
};

// ---- 握手请求 (HANDSHAKE_REQUEST) ----
struct HandshakeRequest {
    CtrlHeader header;
    uint8_t  protoMajor;
    uint8_t  protoMinor;
    uint32_t screenWidth;   // 虚拟屏宽度
    uint32_t screenHeight;  // 虚拟屏高度
    uint32_t refreshRate;   // 刷新率
    uint8_t  codec;         // VideoCodec
    uint32_t maxBitrate;    // 最大码率 (bps)
};

// ---- 握手响应 (HANDSHAKE_RESPONSE) ----
struct HandshakeResponse {
    CtrlHeader header;
    uint8_t  protoMajor;
    uint8_t  protoMinor;
    uint8_t  status;        // 0=OK, 1=version mismatch, 2=error
    uint32_t screenWidth;   // 平板实际屏幕宽度
    uint32_t screenHeight;  // 平板实际屏幕高度
    float    density;       // DPI density
    uint8_t  supportsH265;  // 0=no, 1=yes
    uint8_t  supportsAV1;   // 0=no, 1=yes
};

// ---- 心跳 (HEARTBEAT) ----
struct Heartbeat {
    CtrlHeader header;
    uint64_t timestamp;     // 发送方时间戳 (ms)
    uint8_t  direction;     // 0=PC→Android, 1=Android→PC
};

// ---- 视频配置 (CONFIG_VIDEO) ----
struct VideoConfig {
    CtrlHeader header;
    uint32_t width;
    uint32_t height;
    uint32_t bitrate;       // bps
    uint32_t fps;
    uint8_t  codec;         // VideoCodec
    uint8_t  lowLatency;    // 0=off, 1=on
};

// ---- 旋转变化 (ORIENTATION_CHANGE) ----
struct OrientationChange {
    CtrlHeader header;
    uint16_t rotation;       // 0, 90, 180, 270
    uint32_t screenWidth;
    uint32_t screenHeight;
};

// ---- 触摸事件 (TOUCH_EVENT) ----
// 支持多点触控, 单消息最多 10 个触点
constexpr uint8_t MAX_TOUCH_POINTS = 10;

struct TouchContact {
    uint32_t id;            // 触点 ID
    float x;                // 归一化 X (0.0-1.0)
    float y;                // 归一化 Y (0.0-1.0)
    float pressure;         // 压力 (0.0-1.0)
    float size;             // 触点大小 (归一化)
};

enum class TouchAction : uint8_t {
    DOWN        = 0x00,
    UP          = 0x01,
    MOVE        = 0x02,
    CANCEL      = 0x03,
    POINTER_DOWN = 0x04,
    POINTER_UP   = 0x05,
};

struct TouchEvent {
    CtrlHeader header;
    uint64_t timestamp;     // 事件时间戳 (ns, 平板 uptime)
    uint8_t  action;        // TouchAction
    uint8_t  actionIndex;   // POINTER_DOWN/UP 时变化触点的索引 (0-9)
    uint8_t  pointerCount;  // 本次事件触点数
    TouchContact contacts[MAX_TOUCH_POINTS];
};

// ---- 手写笔事件 (STYLUS_EVENT) ----
enum class StylusAction : uint8_t {
    DOWN   = 0x00,
    UP     = 0x01,
    MOVE   = 0x02,
    HOVER  = 0x03,
    CANCEL = 0x04,
};

struct StylusEvent {
    CtrlHeader header;
    uint64_t timestamp;
    uint8_t  action;        // StylusAction
    float x;                // 归一化 X
    float y;                // 归一化 Y
    float pressure;         // 0.0-1.0
    float tiltX;            // 倾斜角 X (度)
    float tiltY;            // 倾斜角 Y (度)
    float orientation;      // 笔旋转 (度)
    uint8_t  buttons;       // bit0=tip, bit1=eraser, bit2=barrel
};

// ---- 滚轮事件 (SCROLL_EVENT) ----
struct ScrollEvent {
    CtrlHeader header;
    uint64_t timestamp;
    float x;                // 归一化 X
    float y;                // 归一化 Y
    float hScroll;          // 水平滚动量
    float vScroll;          // 垂直滚动量
};

// ---- 视频帧格式 (数据通道) ----
// [PTS(8B)] [Flags(1B)] [Size(4B)] [Payload(变长)]
// Total = 13 + Size

struct VideoFrameHeader {
    uint64_t pts;           // 显示时间戳 (us)
    uint8_t  flags;         // FrameFlag
    uint32_t size;          // payload 长度
};

#pragma pack(pop)

// ==================== 协议常量 ====================
constexpr uint16_t CTRL_MSG_MAX_SIZE = 1024;  // 控制消息最大尺寸
constexpr uint32_t VIDEO_HEADER_SIZE = sizeof(VideoFrameHeader);  // 13 bytes

} // namespace protocol
} // namespace uss
