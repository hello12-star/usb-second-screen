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
    FPS_ADAPT          = 0x33,   // Android → Windows (目标帧率调整, 4B u32 fps)
    // Android → Windows (解码器运行时降级请求, v0.4.3 阶段三):
    // 平板 HEVC 解码器存在但初始化失败时, 本地降级 AVC 解码的同时发此消息,
    // 请求 PC 端把编码格式切到负载指定的 VideoCodec 并重建编码器。
    // 负载 = [codec 1B] (VideoCodec)。旧 PC 端未知类型忽略, 向后兼容。
    CODEC_FALLBACK     = 0x34,

    // 鼠标指针 (Windows → Android)
    // DXGI Desktop Duplication 的桌面图像不含鼠标指针 (API 设计如此),
    // 由 PC 端上报坐标、Android 端叠加绘制。PC 端因此无需做 GPU 合成,
    // 避免每帧全屏 CopyResource 的显存带宽开销。
    CURSOR_POS         = 0x40,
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
// v0.4.1 扩展: 尾部追加 primaryWidth/primaryHeight (笔记本主屏分辨率,
// 用于平板端 letterbox 基准比例 —— 副屏桌面比例应跟随主屏)。旧平板按
// payload 长度判读, 只读前 19 字节不受影响 (向后兼容)。
struct HandshakeRequest {
    CtrlHeader header;
    uint8_t  protoMajor;
    uint8_t  protoMinor;
    uint32_t screenWidth;   // 虚拟屏宽度
    uint32_t screenHeight;  // 虚拟屏高度
    uint32_t refreshRate;   // 刷新率
    uint8_t  codec;         // VideoCodec
    uint32_t maxBitrate;    // 最大码率 (bps)
    uint32_t primaryWidth;  // v0.4.1: 笔记本主屏宽度 (0 = 未提供)
    uint32_t primaryHeight; // v0.4.1: 笔记本主屏高度 (0 = 未提供)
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
// direction 语义 (A6 扩展):
//   0 = PC → Android (PC 周期心跳, timestamp 为 PC GetTickCount64 毫秒)
//   1 = Android → PC (Android 自主周期心跳, timestamp 为 Android epoch 毫秒)
//   2 = Android → PC (对 PC 心跳的【回显】: timestamp 原样返回 PC 发送值,
//       PC 端以 (当前 uptime - 回显值) 计算 RTT, 用于端到端延迟标定)
struct Heartbeat {
    CtrlHeader header;
    uint64_t timestamp;     // 发送方时间戳 (ms)
    uint8_t  direction;     // 0=PC→Android, 1=Android→PC, 2=Android→PC(回显)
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
    // v0.4.2 扩展: 尾部追加 fillMode (22B -> 23B, 向后兼容)。
    // 旧接收端按 22B 长度校验会拒收新报文 —— 平板端解码按"22B=旧格式(默认
    // FILL), 23B=新格式"处理; 旧 PC 端不发送新字段, 平板保持本地设置。
    // 0 = FIT (按主屏比例 letterbox), 1 = FILL (铺满全屏)
    uint8_t  fillMode;      // 1 字节, 仅 CONFIG_VIDEO 新格式存在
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

// ---- 鼠标指针位置 (CURSOR_POS) ----
// DXGI Desktop Duplication 不把鼠标指针烘进桌面图像, 必须由客户端叠加。
// 这里只传坐标与可见性 (不传位图): 指针形状由 Android 端按系统光标自绘,
// 数据量极小 (每秒最多 60 条 × 13 字节 ≈ 780 B/s), 对带宽无影响。
//
// 【注意】独立的 CURSOR_POS 控制消息保留用于"坐标单独变化"的兜底场景,
// 但实际数据流中指针坐标**随视频帧头一起发送**(见 VideoFrameHeader),
// 因为控制通道与视频通道是两条独立 TCP 连接, 彼此没有时序保证:
// 指针走控制通道会与画面差好几帧, 表现为指针位置明显滞后/偏移。
struct CursorPos {
    CtrlHeader header;
    int16_t  x;             // 指针左上角在视频画面中的 X (像素)
    int16_t  y;             // 指针左上角在视频画面中的 Y (像素)
    uint8_t  visible;       // 0=隐藏, 1=可见
};

// ---- 解码统计 (VIDEO_STATS, Android → PC) ----
// Android 端每 5s 回传的解码侧统计, 供 PC 端合成端到端延迟估计 (A6)。
// decodeDelay = 「帧到达 Android → releaseOutputBuffer 渲染完成」的本地时钟差,
// 取最近 300 帧滑动窗口的 P50/P95。
struct VideoStats {
    CtrlHeader header;
    uint32_t decodeDelayP50Us;   // 渲染延迟 P50 (us)
    uint32_t decodeDelayP95Us;   // 渲染延迟 P95 (us)
    uint8_t  queueDepth;         // 当前解码输入队列深度 (帧)
    uint32_t droppedFrames;      // 累计丢帧数 (队列溢出 + 输入缓冲不可用)
};  // 负载 = 4+4+1+4 = 13 字节

// ---- 视频帧格式 (数据通道) ----
// [PTS(8B)] [Flags(1B)] [Size(4B)] [CursorX(2B)] [CursorY(2B)] [CursorVisible(1B)] [Payload]
// Total = 18 + Size
//
// 指针字段并入视频帧头的原因: 保证指针位置与画面内容严格属于同一帧。
// 若指针走控制通道, 两条 TCP 连接无时序保证, 指针会滞后画面数帧,
// 表现为"指针位置和实际内容对不上"。
//
// CursorX/Y 为 -1 表示本帧无指针信息 (解码端保持上次状态)。

struct VideoFrameHeader {
    uint64_t pts;           // 显示时间戳 (us)
    uint8_t  flags;         // FrameFlag
    uint32_t size;          // payload 长度
    int16_t  cursorX;       // 指针 X (-1 = 本帧无指针信息)
    int16_t  cursorY;       // 指针 Y
    uint8_t  cursorVisible; // 0=隐藏, 1=可见
};

#pragma pack(pop)

// ==================== 协议常量 ====================
constexpr uint16_t CTRL_MSG_MAX_SIZE = 1024;  // 控制消息最大尺寸
constexpr uint32_t VIDEO_HEADER_SIZE = sizeof(VideoFrameHeader);  // 18 bytes

// 视频单帧负载安全上限 (IMPROVEMENT-PLAN A4): 防止解析错位导致超大分配/OOM。
// 与 Android 端 ProtocolCodec.MAX_VIDEO_PAYLOAD 保持一致 (8MB), 消除
// "解复用可交付 (≤8MB) 却被解码器输入上限 (原 4MB) 丢弃"的暗区。
constexpr uint32_t MAX_VIDEO_PAYLOAD = 8u * 1024u * 1024u;

} // namespace protocol
} // namespace uss
