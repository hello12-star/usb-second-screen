/**
 * USB Second Screen - 协议编解码器实现
 *
 * 所有多字节字段按小端序 (LE) 显式逐字节编解码, 不依赖结构体内存布局。
 */

#include "protocol_codec.h"

#include <cstring>

namespace uss {
namespace codec {

namespace {

// 各控制消息的规范类型与固定负载长度 (用于严格校验)
constexpr uint16_t kHandshakeRequestLen  = 27;  // 1+1+4+4+4+1+4 + 4+4 (v0.4.1: 主屏尺寸)
constexpr uint16_t kHandshakeResponseLen = 17;  // 1+1+1+4+4+4+1+1
constexpr uint16_t kHeartbeatLen         = 9;   // 8+1
constexpr uint16_t kVideoConfigLen       = 18;  // 4+4+4+4+1+1 (v0.4.1 及之前)
constexpr uint16_t kVideoConfigLenV2     = 19;  // v0.4.2: 尾部追加 fillMode (1B)
constexpr uint16_t kVideoStatsLen        = 13;  // 4+4+1+4
constexpr uint16_t kOrientationChangeLen = 10;  // 2+4+4
constexpr uint16_t kStylusEventLen       = 34;  // 8+1+(6*4)+1
constexpr uint16_t kScrollEventLen       = 24;  // 8+(4*4)
constexpr uint16_t kCursorPosLen         = 5;   // 2+2+1
// TouchEvent 负载 = 8+1+1+1 + pointerCount * 20 (含 actionIndex)
constexpr uint16_t kTouchEventFixedLen   = 11;
constexpr uint16_t kTouchContactLen      = 20;  // 4+(4*4)

// 组装完整控制帧: 3 字节头 + 负载
std::vector<uint8_t> makeCtrlFrame(CtrlMsgType type,
                                   const std::vector<uint8_t>& body) {
    return encodeCtrlFrame(type, body.data(), static_cast<uint16_t>(body.size()));
}

// 通用帧头解析: 校验类型与负载长度, 返回负载起始 offset(=3)
bool beginCtrlFrame(const uint8_t* data, size_t size,
                    CtrlMsgType expectedType, uint16_t expectedLen) {
    if (data == nullptr) {
        return false;
    }
    protocol::CtrlHeader header;
    if (!decodeCtrlHeader(data, size, header)) {
        return false;
    }
    if (header.type != static_cast<uint8_t>(expectedType)) {
        return false;
    }
    if (header.length != expectedLen) {
        return false;
    }
    return size >= sizeof(protocol::CtrlHeader) + expectedLen;
}

} // namespace

// ==================== 小端基元读写 ====================

void putU8(std::vector<uint8_t>& out, uint8_t v) {
    out.push_back(v);
}

void putU16LE(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void putU32LE(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

void putU64LE(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
    }
}

void putF32LE(std::vector<uint8_t>& out, float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));  // 取 IEEE-754 位模式
    putU32LE(out, bits);
}

bool getU8(const uint8_t* data, size_t size, size_t& offset, uint8_t& v) {
    if (data == nullptr || offset + 1 > size) {
        return false;
    }
    v = data[offset];
    offset += 1;
    return true;
}

bool getU16LE(const uint8_t* data, size_t size, size_t& offset, uint16_t& v) {
    if (data == nullptr || offset + 2 > size) {
        return false;
    }
    v = static_cast<uint16_t>(data[offset]) |
        (static_cast<uint16_t>(data[offset + 1]) << 8);
    offset += 2;
    return true;
}

bool getU32LE(const uint8_t* data, size_t size, size_t& offset, uint32_t& v) {
    if (data == nullptr || offset + 4 > size) {
        return false;
    }
    v = static_cast<uint32_t>(data[offset]) |
        (static_cast<uint32_t>(data[offset + 1]) << 8) |
        (static_cast<uint32_t>(data[offset + 2]) << 16) |
        (static_cast<uint32_t>(data[offset + 3]) << 24);
    offset += 4;
    return true;
}

bool getU64LE(const uint8_t* data, size_t size, size_t& offset, uint64_t& v) {
    if (data == nullptr || offset + 8 > size) {
        return false;
    }
    v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(data[offset + i]) << (i * 8);
    }
    offset += 8;
    return true;
}

bool getF32LE(const uint8_t* data, size_t size, size_t& offset, float& v) {
    uint32_t bits = 0;
    if (!getU32LE(data, size, offset, bits)) {
        return false;
    }
    std::memcpy(&v, &bits, sizeof(v));
    return true;
}

// ==================== 视频帧 ====================

std::vector<uint8_t> encodeVideoFrameHeader(uint64_t pts, uint8_t flags, uint32_t size) {
    // 无指针信息的帧头 (cursorX/Y = -1)
    return encodeVideoFrameHeaderEx(pts, flags, size, -1, -1, 0);
}

std::vector<uint8_t> encodeVideoFrameHeaderEx(uint64_t pts, uint8_t flags, uint32_t size,
                                              int16_t cursorX, int16_t cursorY,
                                              uint8_t cursorVisible) {
    std::vector<uint8_t> out;
    out.reserve(protocol::VIDEO_HEADER_SIZE);
    putU64LE(out, pts);    // PTS(8B)
    putU8(out, flags);     // Flags(1B)
    putU32LE(out, size);   // Size(4B)
    // 指针字段 (5B): 与视频帧同步, 保证指针位置和画面内容严格同帧
    putU16LE(out, static_cast<uint16_t>(cursorX));
    putU16LE(out, static_cast<uint16_t>(cursorY));
    putU8(out, cursorVisible);
    return out;
}

std::vector<uint8_t> encodeVideoFrameEx(uint64_t pts, uint8_t flags,
                                        const uint8_t* payload, uint32_t size,
                                        int16_t cursorX, int16_t cursorY,
                                        uint8_t cursorVisible) {
    if (payload == nullptr) {
        size = 0;
    }
    std::vector<uint8_t> out;
    out.reserve(protocol::VIDEO_HEADER_SIZE + size);
    putU64LE(out, pts);
    putU8(out, flags);
    putU32LE(out, size);
    putU16LE(out, static_cast<uint16_t>(cursorX));
    putU16LE(out, static_cast<uint16_t>(cursorY));
    putU8(out, cursorVisible);
    if (size > 0) {
        out.insert(out.end(), payload, payload + size);
    }
    return out;
}

std::vector<uint8_t> encodeVideoFrame(uint64_t pts, uint8_t flags,
                                      const uint8_t* payload, uint32_t size) {
    return encodeVideoFrameEx(pts, flags, payload, size, -1, -1, 0);
}

bool decodeVideoFrameHeader(const uint8_t* data, size_t size,
                            protocol::VideoFrameHeader& out) {
    size_t offset = 0;
    if (!getU64LE(data, size, offset, out.pts)) {
        return false;
    }
    if (!getU8(data, size, offset, out.flags)) {
        return false;
    }
    if (!getU32LE(data, size, offset, out.size)) {
        return false;
    }
    uint16_t ux = 0;
    uint16_t uy = 0;
    if (!getU16LE(data, size, offset, ux) || !getU16LE(data, size, offset, uy) ||
        !getU8(data, size, offset, out.cursorVisible)) {
        return false;
    }
    out.cursorX = static_cast<int16_t>(ux);
    out.cursorY = static_cast<int16_t>(uy);
    return true;
}

// ==================== 控制帧 ====================

std::vector<uint8_t> encodeCtrlFrame(CtrlMsgType type, const uint8_t* payload, uint16_t length) {
    std::vector<uint8_t> out;
    if (payload == nullptr) {
        length = 0;
    }
    // 控制消息总尺寸受限: [Type(1B)][Length(2B)][Payload] <= CTRL_MSG_MAX_SIZE
    if (sizeof(protocol::CtrlHeader) + length > protocol::CTRL_MSG_MAX_SIZE) {
        return out;  // 超限, 返回空由调用方判定失败
    }
    out.reserve(sizeof(protocol::CtrlHeader) + length);
    putU8(out, static_cast<uint8_t>(type));
    putU16LE(out, length);
    if (length > 0 && payload != nullptr) {
        out.insert(out.end(), payload, payload + length);
    }
    return out;
}

bool decodeCtrlHeader(const uint8_t* data, size_t size, protocol::CtrlHeader& out) {
    size_t offset = 0;
    if (!getU8(data, size, offset, out.type)) {
        return false;
    }
    if (!getU16LE(data, size, offset, out.length)) {
        return false;
    }
    // 长度合法性: 负载不得超过控制消息最大尺寸
    return out.length <= protocol::CTRL_MSG_MAX_SIZE - sizeof(protocol::CtrlHeader);
}

// ==================== 握手请求 ====================

std::vector<uint8_t> encodeHandshakeRequest(const protocol::HandshakeRequest& msg) {
    std::vector<uint8_t> body;
    body.reserve(kHandshakeRequestLen);
    putU8(body, msg.protoMajor);
    putU8(body, msg.protoMinor);
    putU32LE(body, msg.screenWidth);
    putU32LE(body, msg.screenHeight);
    putU32LE(body, msg.refreshRate);
    putU8(body, msg.codec);
    putU32LE(body, msg.maxBitrate);
    putU32LE(body, msg.primaryWidth);
    putU32LE(body, msg.primaryHeight);
    return makeCtrlFrame(CtrlMsgType::HANDSHAKE_REQUEST, body);
}

bool decodeHandshakeRequest(const uint8_t* data, size_t size, protocol::HandshakeRequest& out) {
    if (!beginCtrlFrame(data, size, CtrlMsgType::HANDSHAKE_REQUEST, kHandshakeRequestLen)) {
        return false;
    }
    out.header.type = static_cast<uint8_t>(CtrlMsgType::HANDSHAKE_REQUEST);
    out.header.length = kHandshakeRequestLen;
    size_t offset = sizeof(protocol::CtrlHeader);
    return getU8(data, size, offset, out.protoMajor) &&
           getU8(data, size, offset, out.protoMinor) &&
           getU32LE(data, size, offset, out.screenWidth) &&
           getU32LE(data, size, offset, out.screenHeight) &&
           getU32LE(data, size, offset, out.refreshRate) &&
           getU8(data, size, offset, out.codec) &&
           getU32LE(data, size, offset, out.maxBitrate) &&
           getU32LE(data, size, offset, out.primaryWidth) &&
           getU32LE(data, size, offset, out.primaryHeight);
}

// ==================== 握手响应 ====================

std::vector<uint8_t> encodeHandshakeResponse(const protocol::HandshakeResponse& msg) {
    std::vector<uint8_t> body;
    body.reserve(kHandshakeResponseLen);
    putU8(body, msg.protoMajor);
    putU8(body, msg.protoMinor);
    putU8(body, msg.status);
    putU32LE(body, msg.screenWidth);
    putU32LE(body, msg.screenHeight);
    putF32LE(body, msg.density);
    putU8(body, msg.supportsH265);
    putU8(body, msg.supportsAV1);
    return makeCtrlFrame(CtrlMsgType::HANDSHAKE_RESPONSE, body);
}

bool decodeHandshakeResponse(const uint8_t* data, size_t size, protocol::HandshakeResponse& out) {
    if (!beginCtrlFrame(data, size, CtrlMsgType::HANDSHAKE_RESPONSE, kHandshakeResponseLen)) {
        return false;
    }
    out.header.type = static_cast<uint8_t>(CtrlMsgType::HANDSHAKE_RESPONSE);
    out.header.length = kHandshakeResponseLen;
    size_t offset = sizeof(protocol::CtrlHeader);
    return getU8(data, size, offset, out.protoMajor) &&
           getU8(data, size, offset, out.protoMinor) &&
           getU8(data, size, offset, out.status) &&
           getU32LE(data, size, offset, out.screenWidth) &&
           getU32LE(data, size, offset, out.screenHeight) &&
           getF32LE(data, size, offset, out.density) &&
           getU8(data, size, offset, out.supportsH265) &&
           getU8(data, size, offset, out.supportsAV1);
}

// ==================== 心跳 ====================

std::vector<uint8_t> encodeHeartbeat(const protocol::Heartbeat& msg) {
    std::vector<uint8_t> body;
    body.reserve(kHeartbeatLen);
    putU64LE(body, msg.timestamp);
    putU8(body, msg.direction);
    return makeCtrlFrame(CtrlMsgType::HEARTBEAT, body);
}

bool decodeHeartbeat(const uint8_t* data, size_t size, protocol::Heartbeat& out) {
    if (!beginCtrlFrame(data, size, CtrlMsgType::HEARTBEAT, kHeartbeatLen)) {
        return false;
    }
    out.header.type = static_cast<uint8_t>(CtrlMsgType::HEARTBEAT);
    out.header.length = kHeartbeatLen;
    size_t offset = sizeof(protocol::CtrlHeader);
    return getU64LE(data, size, offset, out.timestamp) &&
           getU8(data, size, offset, out.direction);
}

// ==================== 视频配置 ====================

std::vector<uint8_t> encodeVideoConfig(const protocol::VideoConfig& msg) {
    // v0.4.2: 发送新格式 (19B, 含 fillMode)。旧平板端按 18B 校验会拒收 ——
    // 线上不存在"PC 新/平板旧"的组合无法工作的场景: 平板端解码同样做了
    // 18B/19B 双长度兼容 (见 ProtocolCodec.kt decodeVideoConfig)。
    std::vector<uint8_t> body;
    body.reserve(kVideoConfigLenV2);
    putU32LE(body, msg.width);
    putU32LE(body, msg.height);
    putU32LE(body, msg.bitrate);
    putU32LE(body, msg.fps);
    putU8(body, msg.codec);
    putU8(body, msg.lowLatency);
    putU8(body, msg.fillMode);
    return makeCtrlFrame(CtrlMsgType::CONFIG_VIDEO, body);
}

bool decodeVideoConfig(const uint8_t* data, size_t size, protocol::VideoConfig& out) {
    // 双长度兼容: 18B = v0.4.1 旧格式 (fillMode 默认 FILL), 19B = v0.4.2 新格式
    if (!beginCtrlFrame(data, size, CtrlMsgType::CONFIG_VIDEO, kVideoConfigLen) &&
        !beginCtrlFrame(data, size, CtrlMsgType::CONFIG_VIDEO, kVideoConfigLenV2)) {
        return false;
    }
    out.header.type = static_cast<uint8_t>(CtrlMsgType::CONFIG_VIDEO);
    const uint16_t payloadLen = (size >= sizeof(protocol::CtrlHeader) + kVideoConfigLenV2 &&
                                 data[0] == static_cast<uint8_t>(CtrlMsgType::CONFIG_VIDEO))
                                    ? kVideoConfigLenV2 : kVideoConfigLen;
    out.header.length = payloadLen;
    out.fillMode = 1;  // 旧格式默认: FILL 铺满 (历史行为)
    size_t offset = sizeof(protocol::CtrlHeader);
    if (!getU32LE(data, size, offset, out.width) ||
        !getU32LE(data, size, offset, out.height) ||
        !getU32LE(data, size, offset, out.bitrate) ||
        !getU32LE(data, size, offset, out.fps) ||
        !getU8(data, size, offset, out.codec) ||
        !getU8(data, size, offset, out.lowLatency)) {
        return false;
    }
    if (payloadLen == kVideoConfigLenV2) {
        getU8(data, size, offset, out.fillMode);
    }
    return true;
}

// ==================== 解码统计 (A6 延迟标定) ====================

// 解码器降级请求 (Android → PC, v0.4.3 阶段三): 负载 = [codec 1B]
constexpr uint16_t kCodecFallbackLen = 1;

std::vector<uint8_t> encodeCodecFallback(protocol::VideoCodec codec) {
    std::vector<uint8_t> body;
    body.reserve(kCodecFallbackLen);
    putU8(body, static_cast<uint8_t>(codec));
    return makeCtrlFrame(CtrlMsgType::CODEC_FALLBACK, body);
}

bool decodeCodecFallback(const uint8_t* data, size_t size, protocol::VideoCodec& out) {
    if (!beginCtrlFrame(data, size, CtrlMsgType::CODEC_FALLBACK, kCodecFallbackLen)) {
        return false;
    }
    size_t offset = sizeof(protocol::CtrlHeader);
    uint8_t codec = 0;
    if (!getU8(data, size, offset, codec)) {
        return false;
    }
    switch (codec) {
    case static_cast<uint8_t>(protocol::VideoCodec::H264):
    case static_cast<uint8_t>(protocol::VideoCodec::H265):
    case static_cast<uint8_t>(protocol::VideoCodec::AV1):
        out = static_cast<protocol::VideoCodec>(codec);
        return true;
    default:
        return false;
    }
}

std::vector<uint8_t> encodeVideoStats(const protocol::VideoStats& msg) {
    std::vector<uint8_t> body;
    body.reserve(kVideoStatsLen);
    putU32LE(body, msg.decodeDelayP50Us);
    putU32LE(body, msg.decodeDelayP95Us);
    putU8(body, msg.queueDepth);
    putU32LE(body, msg.droppedFrames);
    return makeCtrlFrame(CtrlMsgType::VIDEO_STATS, body);
}

bool decodeVideoStats(const uint8_t* data, size_t size, protocol::VideoStats& out) {
    if (!beginCtrlFrame(data, size, CtrlMsgType::VIDEO_STATS, kVideoStatsLen)) {
        return false;
    }
    out.header.type = static_cast<uint8_t>(CtrlMsgType::VIDEO_STATS);
    out.header.length = kVideoStatsLen;
    size_t offset = sizeof(protocol::CtrlHeader);
    return getU32LE(data, size, offset, out.decodeDelayP50Us) &&
           getU32LE(data, size, offset, out.decodeDelayP95Us) &&
           getU8(data, size, offset, out.queueDepth) &&
           getU32LE(data, size, offset, out.droppedFrames);
}

// ==================== 旋转变化 ====================

std::vector<uint8_t> encodeOrientationChange(const protocol::OrientationChange& msg) {
    std::vector<uint8_t> body;
    body.reserve(kOrientationChangeLen);
    putU16LE(body, msg.rotation);
    putU32LE(body, msg.screenWidth);
    putU32LE(body, msg.screenHeight);
    return makeCtrlFrame(CtrlMsgType::ORIENTATION_CHANGE, body);
}

bool decodeOrientationChange(const uint8_t* data, size_t size, protocol::OrientationChange& out) {
    if (!beginCtrlFrame(data, size, CtrlMsgType::ORIENTATION_CHANGE, kOrientationChangeLen)) {
        return false;
    }
    out.header.type = static_cast<uint8_t>(CtrlMsgType::ORIENTATION_CHANGE);
    out.header.length = kOrientationChangeLen;
    size_t offset = sizeof(protocol::CtrlHeader);
    return getU16LE(data, size, offset, out.rotation) &&
           getU32LE(data, size, offset, out.screenWidth) &&
           getU32LE(data, size, offset, out.screenHeight);
}

// ==================== 触摸事件 ====================

std::vector<uint8_t> encodeTouchEvent(const protocol::TouchEvent& msg) {
    if (msg.pointerCount > protocol::MAX_TOUCH_POINTS) {
        return {};  // 违反协议: 单消息最多 MAX_TOUCH_POINTS 个触点
    }
    std::vector<uint8_t> body;
    const uint8_t count = msg.pointerCount;
    body.reserve(kTouchEventFixedLen + static_cast<size_t>(count) * kTouchContactLen);
    putU64LE(body, msg.timestamp);
    putU8(body, msg.action);
    putU8(body, msg.actionIndex);
    putU8(body, count);
    for (uint8_t i = 0; i < count; ++i) {
        const protocol::TouchContact& c = msg.contacts[i];
        putU32LE(body, c.id);
        putF32LE(body, c.x);
        putF32LE(body, c.y);
        putF32LE(body, c.pressure);
        putF32LE(body, c.size);
    }
    return makeCtrlFrame(CtrlMsgType::TOUCH_EVENT, body);
}

bool decodeTouchEvent(const uint8_t* data, size_t size, protocol::TouchEvent& out) {
    protocol::CtrlHeader header;
    if (!decodeCtrlHeader(data, size, header)) {
        return false;
    }
    if (header.type != static_cast<uint8_t>(CtrlMsgType::TOUCH_EVENT)) {
        return false;
    }
    size_t offset = sizeof(protocol::CtrlHeader);
    if (!getU64LE(data, size, offset, out.timestamp) ||
        !getU8(data, size, offset, out.action) ||
        !getU8(data, size, offset, out.actionIndex) ||
        !getU8(data, size, offset, out.pointerCount)) {
        return false;
    }
    if (out.pointerCount > protocol::MAX_TOUCH_POINTS) {
        return false;
    }
    // 严格校验: 负载长度 = 固定部分 + 触点数 * 单触点长度
    const uint16_t expected =
        kTouchEventFixedLen + static_cast<uint16_t>(out.pointerCount) * kTouchContactLen;
    if (header.length != expected ||
        size < sizeof(protocol::CtrlHeader) + expected) {
        return false;
    }
    out.header = header;
    for (uint8_t i = 0; i < out.pointerCount; ++i) {
        protocol::TouchContact& c = out.contacts[i];
        if (!getU32LE(data, size, offset, c.id) ||
            !getF32LE(data, size, offset, c.x) ||
            !getF32LE(data, size, offset, c.y) ||
            !getF32LE(data, size, offset, c.pressure) ||
            !getF32LE(data, size, offset, c.size)) {
            return false;
        }
    }
    return true;
}

// ==================== 手写笔事件 ====================

std::vector<uint8_t> encodeStylusEvent(const protocol::StylusEvent& msg) {
    std::vector<uint8_t> body;
    body.reserve(kStylusEventLen);
    putU64LE(body, msg.timestamp);
    putU8(body, msg.action);
    putF32LE(body, msg.x);
    putF32LE(body, msg.y);
    putF32LE(body, msg.pressure);
    putF32LE(body, msg.tiltX);
    putF32LE(body, msg.tiltY);
    putF32LE(body, msg.orientation);
    putU8(body, msg.buttons);
    return makeCtrlFrame(CtrlMsgType::STYLUS_EVENT, body);
}

bool decodeStylusEvent(const uint8_t* data, size_t size, protocol::StylusEvent& out) {
    if (!beginCtrlFrame(data, size, CtrlMsgType::STYLUS_EVENT, kStylusEventLen)) {
        return false;
    }
    out.header.type = static_cast<uint8_t>(CtrlMsgType::STYLUS_EVENT);
    out.header.length = kStylusEventLen;
    size_t offset = sizeof(protocol::CtrlHeader);
    return getU64LE(data, size, offset, out.timestamp) &&
           getU8(data, size, offset, out.action) &&
           getF32LE(data, size, offset, out.x) &&
           getF32LE(data, size, offset, out.y) &&
           getF32LE(data, size, offset, out.pressure) &&
           getF32LE(data, size, offset, out.tiltX) &&
           getF32LE(data, size, offset, out.tiltY) &&
           getF32LE(data, size, offset, out.orientation) &&
           getU8(data, size, offset, out.buttons);
}

// ==================== 滚轮事件 ====================

std::vector<uint8_t> encodeScrollEvent(const protocol::ScrollEvent& msg) {
    std::vector<uint8_t> body;
    body.reserve(kScrollEventLen);
    putU64LE(body, msg.timestamp);
    putF32LE(body, msg.x);
    putF32LE(body, msg.y);
    putF32LE(body, msg.hScroll);
    putF32LE(body, msg.vScroll);
    return makeCtrlFrame(CtrlMsgType::SCROLL_EVENT, body);
}

bool decodeScrollEvent(const uint8_t* data, size_t size, protocol::ScrollEvent& out) {
    if (!beginCtrlFrame(data, size, CtrlMsgType::SCROLL_EVENT, kScrollEventLen)) {
        return false;
    }
    out.header.type = static_cast<uint8_t>(CtrlMsgType::SCROLL_EVENT);
    out.header.length = kScrollEventLen;
    size_t offset = sizeof(protocol::CtrlHeader);
    return getU64LE(data, size, offset, out.timestamp) &&
           getF32LE(data, size, offset, out.x) &&
           getF32LE(data, size, offset, out.y) &&
           getF32LE(data, size, offset, out.hScroll) &&
           getF32LE(data, size, offset, out.vScroll);
}

// ==================== 鼠标指针位置 ====================

std::vector<uint8_t> encodeCursorPos(const protocol::CursorPos& msg) {
    std::vector<uint8_t> body;
    body.reserve(kCursorPosLen);
    const uint16_t ux = static_cast<uint16_t>(msg.x);
    const uint16_t uy = static_cast<uint16_t>(msg.y);
    putU8(body, static_cast<uint8_t>(ux & 0xFF));
    putU8(body, static_cast<uint8_t>((ux >> 8) & 0xFF));
    putU8(body, static_cast<uint8_t>(uy & 0xFF));
    putU8(body, static_cast<uint8_t>((uy >> 8) & 0xFF));
    putU8(body, msg.visible ? 1 : 0);
    return makeCtrlFrame(CtrlMsgType::CURSOR_POS, body);
}

bool decodeCursorPos(const uint8_t* data, size_t size, protocol::CursorPos& out) {
    if (!beginCtrlFrame(data, size, CtrlMsgType::CURSOR_POS, kCursorPosLen)) {
        return false;
    }
    out.header.type = static_cast<uint8_t>(CtrlMsgType::CURSOR_POS);
    out.header.length = kCursorPosLen;
    size_t offset = sizeof(protocol::CtrlHeader);
    if (offset + kCursorPosLen > size) {
        return false;
    }
    const uint16_t ux = static_cast<uint16_t>(data[offset]) |
                        (static_cast<uint16_t>(data[offset + 1]) << 8);
    const uint16_t uy = static_cast<uint16_t>(data[offset + 2]) |
                        (static_cast<uint16_t>(data[offset + 3]) << 8);
    out.x = static_cast<int16_t>(ux);
    out.y = static_cast<int16_t>(uy);
    out.visible = data[offset + 4] != 0 ? 1 : 0;
    return true;
}

} // namespace codec
} // namespace uss
