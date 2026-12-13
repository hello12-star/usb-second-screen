/**
 * USB Second Screen - 协议编解码器
 *
 * 负责 uss_protocol.h 中所有协议结构体的序列化 / 反序列化。
 * 线格式严格遵循协议定义:
 *   - 所有多字节整数一律小端序 (LE)
 *   - float 按 IEEE-754 位模式以小端序写出
 *   - 控制帧: [Type(1B)] [Length(2B, LE)] [Payload(变长)]
 *   - 视频帧: [PTS(8B)] [Flags(1B)] [Size(4B)] [Payload(变长)]
 *
 * 注意: 不依赖 #pragma pack 结构体的内存布局做 memcpy,
 *       一律显式按字节编码, 保证与目标端 (Android/ARM) 字节序无关。
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// windows.h (wincon.h) 的 KEY_EVENT 宏与 uss_protocol.h 枚举成员冲突, 先解除
#ifdef KEY_EVENT
#  undef KEY_EVENT
#endif
#include "uss_protocol.h"

namespace uss {
namespace codec {

using protocol::CtrlMsgType;

// ==================== 小端基元读写 ====================

// 写入 8 位无符号整数
void putU8(std::vector<uint8_t>& out, uint8_t v);
// 写入 16 位无符号整数 (LE)
void putU16LE(std::vector<uint8_t>& out, uint16_t v);
// 写入 32 位无符号整数 (LE)
void putU32LE(std::vector<uint8_t>& out, uint32_t v);
// 写入 64 位无符号整数 (LE)
void putU64LE(std::vector<uint8_t>& out, uint64_t v);
// 写入 IEEE-754 单精度浮点 (位模式按 LE)
void putF32LE(std::vector<uint8_t>& out, float v);

// 读取基元; 成功时推进 offset 并返回 true, 数据不足返回 false
bool getU8(const uint8_t* data, size_t size, size_t& offset, uint8_t& v);
bool getU16LE(const uint8_t* data, size_t size, size_t& offset, uint16_t& v);
bool getU32LE(const uint8_t* data, size_t size, size_t& offset, uint32_t& v);
bool getU64LE(const uint8_t* data, size_t size, size_t& offset, uint64_t& v);
bool getF32LE(const uint8_t* data, size_t size, size_t& offset, float& v);

// ==================== 视频帧 (数据通道) ====================
// 线格式: [PTS(8B)] [Flags(1B)] [Size(4B)] [Payload(变长)], Total = 13 + Size

// 只编码视频帧头 (无指针信息, cursorX/Y = -1)
std::vector<uint8_t> encodeVideoFrameHeader(uint64_t pts, uint8_t flags, uint32_t size);

// 编码视频帧头 (含指针坐标)
std::vector<uint8_t> encodeVideoFrameHeaderEx(uint64_t pts, uint8_t flags, uint32_t size,
                                             int16_t cursorX, int16_t cursorY,
                                             uint8_t cursorVisible);

// 编码完整视频帧 (帧头 + payload); payload 可为 nullptr (此时 size 必须为 0)
std::vector<uint8_t> encodeVideoFrame(uint64_t pts, uint8_t flags,
                                      const uint8_t* payload, uint32_t size);

// 编码完整视频帧 (含指针坐标): 指针与画面同帧, 避免两者时序错位
std::vector<uint8_t> encodeVideoFrameEx(uint64_t pts, uint8_t flags,
                                        const uint8_t* payload, uint32_t size,
                                        int16_t cursorX, int16_t cursorY,
                                        uint8_t cursorVisible);

// 从字节流起始处解析视频帧头
bool decodeVideoFrameHeader(const uint8_t* data, size_t size,
                            protocol::VideoFrameHeader& out);

// ==================== 控制消息 (控制通道) ====================
// 线格式: [Type(1B)] [Length(2B, LE)] [Payload(变长)], Total = 3 + Length

// 编码完整控制帧 (头部 + payload); 超出 CTRL_MSG_MAX_SIZE 返回空 vector
std::vector<uint8_t> encodeCtrlFrame(CtrlMsgType type, const uint8_t* payload, uint16_t length);

// 从字节流起始处解析控制帧头部 (校验 length 合法性)
bool decodeCtrlHeader(const uint8_t* data, size_t size, protocol::CtrlHeader& out);

// ---- 各控制消息: encode* 输出完整帧 (含 3 字节头), decode* 输入完整帧 ----
// decode* 严格校验消息类型与长度, 不匹配返回 false

std::vector<uint8_t> encodeHandshakeRequest(const protocol::HandshakeRequest& msg);
bool decodeHandshakeRequest(const uint8_t* data, size_t size, protocol::HandshakeRequest& out);

std::vector<uint8_t> encodeHandshakeResponse(const protocol::HandshakeResponse& msg);
bool decodeHandshakeResponse(const uint8_t* data, size_t size, protocol::HandshakeResponse& out);

std::vector<uint8_t> encodeHeartbeat(const protocol::Heartbeat& msg);
bool decodeHeartbeat(const uint8_t* data, size_t size, protocol::Heartbeat& out);

std::vector<uint8_t> encodeVideoConfig(const protocol::VideoConfig& msg);
bool decodeVideoConfig(const uint8_t* data, size_t size, protocol::VideoConfig& out);

// 解码统计 (Android → PC, A6 延迟标定): decodeDelayP50/P95 为对端渲染延迟分位数
std::vector<uint8_t> encodeVideoStats(const protocol::VideoStats& msg);
bool decodeVideoStats(const uint8_t* data, size_t size, protocol::VideoStats& out);

// 解码器降级请求 (Android → PC, v0.4.3 阶段三): 平板 HEVC 初始化失败时请求
// PC 切换编码格式 (负载 = [codec 1B]); 旧 PC 端未知类型忽略, 向后兼容
std::vector<uint8_t> encodeCodecFallback(protocol::VideoCodec codec);
bool decodeCodecFallback(const uint8_t* data, size_t size, protocol::VideoCodec& out);

std::vector<uint8_t> encodeOrientationChange(const protocol::OrientationChange& msg);
bool decodeOrientationChange(const uint8_t* data, size_t size, protocol::OrientationChange& out);

std::vector<uint8_t> encodeTouchEvent(const protocol::TouchEvent& msg);
bool decodeTouchEvent(const uint8_t* data, size_t size, protocol::TouchEvent& out);

std::vector<uint8_t> encodeStylusEvent(const protocol::StylusEvent& msg);
bool decodeStylusEvent(const uint8_t* data, size_t size, protocol::StylusEvent& out);

std::vector<uint8_t> encodeScrollEvent(const protocol::ScrollEvent& msg);
bool decodeScrollEvent(const uint8_t* data, size_t size, protocol::ScrollEvent& out);

// ==================== 鼠标指针位置 ====================
// DXGI Desktop Duplication 不把指针烘进桌面图像, 由 PC 端上报坐标、
// Android 端自行叠加绘制 (PC 端零合成开销)。
std::vector<uint8_t> encodeCursorPos(const protocol::CursorPos& msg);
bool decodeCursorPos(const uint8_t* data, size_t size, protocol::CursorPos& out);

} // namespace codec
} // namespace uss
