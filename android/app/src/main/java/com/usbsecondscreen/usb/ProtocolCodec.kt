package com.usbsecondscreen.usb

import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * USB Second Screen - 协议编解码器 (Kotlin / Android 端)
 *
 * 与 protocol/uss_protocol.h 逐字段对应, 所有多字节字段按小端序 (LE) 编解码,
 * 不依赖结构体内存布局 (与 Windows 端 windows/transport/protocol_codec.cpp 行为一致)。
 *
 * 约定 (与 Windows 端 protocol_codec.cpp 对称):
 *  - encodeXxx() 输出【完整帧】([帧头 + 负载]), 可直接交 AoaConnection.sendFrame() 发送;
 *  - decodeXxx() 以【负载】为输入 (3 字节控制帧头由 AoaConnection 剥离后回调);
 *  - u8/u16/u32 字段用 Int 表示 (按位模式), u64 字段 (timestamp/pts) 用 Long。
 */

// ==================== 协议常量 / 枚举 (与 uss_protocol.h 一致) ====================

/** 控制消息类型 (uss_protocol.h: CtrlMsgType) */
enum class CtrlMsgType(val code: Int) {
    // 握手与状态
    HANDSHAKE_REQUEST(0x01),    // Windows → Android
    HANDSHAKE_RESPONSE(0x02),   // Android → Windows
    HEARTBEAT(0x03),            // 双向
    DISCONNECT(0x04),           // 双向

    // 配置
    CONFIG_VIDEO(0x10),         // Windows → Android
    CONFIG_RESPONSE(0x11),      // Android → Windows
    ORIENTATION_CHANGE(0x12),   // Android → Windows

    // 输入事件 (Android → Windows)
    TOUCH_EVENT(0x20),
    TOUCH_CANCEL(0x21),
    STYLUS_EVENT(0x22),
    KEY_EVENT(0x23),
    SCROLL_EVENT(0x24),

    // 视频控制
    REQUEST_IDR(0x30),          // Android → Windows
    VIDEO_STATS(0x31),          // Android → Windows
    BITRATE_ADAPT(0x32),        // 双向
    FPS_ADAPT(0x33),            // Android → Windows (目标帧率调整)
    // Android → Windows (v0.4.3 阶段三): 解码器运行时降级请求,
    // 负载 = [codec 1B]。平板 HEVC 解码器初始化失败时发送,
    // 旧 PC 端未知类型忽略, 向后兼容。
    CODEC_FALLBACK(0x34),

    // 鼠标指针 (Windows → Android)
    // DXGI 桌面图像不含指针, PC 端上报坐标, 由 CursorOverlayView 叠加绘制
    CURSOR_POS(0x40);

    companion object {
        fun fromCode(code: Int): CtrlMsgType? = entries.firstOrNull { it.code == code }
    }
}

/** 编码格式 (uss_protocol.h: VideoCodec) */
enum class VideoCodec(val code: Int) {
    H264(0x00),
    H265(0x01),
    AV1(0x02);

    companion object {
        fun fromCode(code: Int): VideoCodec? = entries.firstOrNull { it.code == code }
    }
}

/** 视频帧标志位 (uss_protocol.h: FrameFlag) */
object FrameFlag {
    const val KEY_FRAME = 0x80       // IDR 关键帧
    const val CONFIG_FRAME = 0x40    // SPS/PPS/VPS 配置包
    const val END_OF_STREAM = 0x20   // 流结束
    const val ORIENTATION = 0x10     // 附带旋转信息
    /** 保留位掩码: 低 4 位未定义, 协议要求为 0 */
    const val RESERVED_MASK = 0x0F
}

/** 触摸动作 (uss_protocol.h: TouchAction) */
enum class TouchAction(val code: Int) {
    DOWN(0x00),
    UP(0x01),
    MOVE(0x02),
    CANCEL(0x03),
    POINTER_DOWN(0x04),
    POINTER_UP(0x05);
}

/** 手写笔动作 (uss_protocol.h: StylusAction) */
enum class StylusAction(val code: Int) {
    DOWN(0x00),
    UP(0x01),
    MOVE(0x02),
    HOVER(0x03),
    CANCEL(0x04);
}

// ==================== 消息数据类 (字段与 uss_protocol.h 结构体一一对应) ====================

/** 控制帧头 (CtrlHeader): [Type(1B)][Length(2B, LE)], Length 为负载长度 */
data class CtrlHeader(val type: Int, val length: Int)

/** 握手请求 (HandshakeRequest) 负载 */
data class HandshakeRequest(
    val protoMajor: Int,
    val protoMinor: Int,
    val screenWidth: Int,
    val screenHeight: Int,
    val refreshRate: Int,
    val codec: Int,
    val maxBitrate: Int,
    // v0.4.1: 笔记本主屏分辨率 (letterbox 基准比例; 0 = 旧 PC 端未提供)
    val primaryWidth: Int = 0,
    val primaryHeight: Int = 0,
)

/** 握手响应 (HandshakeResponse) 负载 */
data class HandshakeResponse(
    val protoMajor: Int,
    val protoMinor: Int,
    val status: Int,            // 0=OK, 1=version mismatch, 2=error
    val screenWidth: Int,
    val screenHeight: Int,
    val density: Float,
    val supportsH265: Int,      // 0=no, 1=yes
    val supportsAV1: Int,       // 0=no, 1=yes
)

/** 心跳 (Heartbeat) 负载 */
data class Heartbeat(
    val timestamp: Long,        // ms
    // 0=PC→Android, 1=Android→PC(自主心跳),
    // 2=Android→PC(回显 PC 心跳: timestamp 原样返回, 供 PC 端测 RTT, A6)
    val direction: Int,
)

/** 视频配置 (VideoConfig) 负载 */
data class VideoConfig(
    val width: Int,
    val height: Int,
    val bitrate: Int,           // bps
    val fps: Int,
    val codec: Int,
    val lowLatency: Int,        // 0=off, 1=on
    val fillMode: Int = 1,      // v0.4.2: 1=FILL 铺满, 0=FIT letterbox (旧报文默认 1)
)

/** 旋转变化 (OrientationChange) 负载 */
data class OrientationChange(
    val rotation: Int,          // 0, 90, 180, 270
    val screenWidth: Int,
    val screenHeight: Int,
)

/** 单个触点 (TouchContact) */
data class TouchContact(
    val id: Int,
    val x: Float,               // 归一化 0.0-1.0
    val y: Float,
    val pressure: Float,
    val size: Float,
)

/**
 * 触摸事件 (TouchEvent) 负载
 * 线上的 pointerCount 由 contacts.size 推导 (编码时截断到 MAX_TOUCH_POINTS)
 */
data class TouchEvent(
    val timestamp: Long,        // ns, 平板 uptime
    val action: Int,            // TouchAction
    val actionIndex: Int,       // POINTER_DOWN/UP 时变化触点的索引 (0-9)
    val contacts: List<TouchContact>,
) {
    val pointerCount: Int get() = contacts.size
}

/** 手写笔事件 (StylusEvent) 负载 */
data class StylusEvent(
    val timestamp: Long,
    val action: Int,            // StylusAction
    val x: Float,
    val y: Float,
    val pressure: Float,
    val tiltX: Float,
    val tiltY: Float,
    val orientation: Float,
    val buttons: Int,           // bit0=tip, bit1=eraser, bit2=barrel
)

/** 滚轮事件 (ScrollEvent) 负载 */
data class ScrollEvent(
    val timestamp: Long,
    val x: Float,
    val y: Float,
    val hScroll: Float,
    val vScroll: Float,
)

/** 鼠标指针位置 (CursorPos): x/y 为视频画面内像素坐标, visible 是否可见 */
data class CursorPos(
    val x: Int,
    val y: Int,
    val visible: Boolean,
)

/** 解码统计 (VIDEO_STATS) 负载: Android 每 5s 回传, 供 PC 端合成端到端延迟估计 (A6) */
data class VideoStats(
    val decodeDelayP50Us: Int,  // 「帧到达 → 渲染完成」P50 (us, Android 本地时钟)
    val decodeDelayP95Us: Int,  // 同上 P95
    val queueDepth: Int,        // 当前解码输入队列深度 (帧)
    val droppedFrames: Int,     // 累计丢帧数 (队列溢出 + 输入缓冲不可用)
)

/** 视频帧头 (VideoFrameHeader): 含与画面同帧的指针坐标 */
data class VideoFrameHeader(
    val pts: Long,              // us
    val flags: Int,             // FrameFlag
    val size: Int,              // payload 长度
    val cursorX: Int = -1,      // 指针 X (-1 = 本帧无指针信息)
    val cursorY: Int = -1,      // 指针 Y
    val cursorVisible: Boolean = false,
)

// ==================== 编解码器 ====================

object ProtocolCodec {

    // ---- 协议版本 (uss_protocol.h) ----
    const val PROTOCOL_VERSION_MAJOR = 1
    const val PROTOCOL_VERSION_MINOR = 0

    // ---- 帧格式常量 ----
    /** 控制帧头长度: [Type(1B)][Length(2B, LE)] */
    const val CTRL_HEADER_SIZE = 3

    /** 控制消息最大尺寸 (含帧头), uss_protocol.h: CTRL_MSG_MAX_SIZE */
    const val CTRL_MSG_MAX_SIZE = 1024

    /**
     * 视频帧头长度: [PTS(8B)][Flags(1B)][Size(4B)][CursorX(2B)][CursorY(2B)][CursorVisible(1B)]
     * uss_protocol.h: VIDEO_HEADER_SIZE = 18
     */
    const val VIDEO_HEADER_SIZE = 18

    /** 单消息最多触点数, uss_protocol.h: MAX_TOUCH_POINTS */
    const val MAX_TOUCH_POINTS = 10

    /** 视频单帧负载安全上限 (协议未限制; 防止解析错位导致超大分配/OOM) */
    const val MAX_VIDEO_PAYLOAD = 8 * 1024 * 1024

    // ---- 固定负载长度 (与 Windows 端 protocol_codec.cpp 一致, 用于严格校验) ----
    private const val HANDSHAKE_REQUEST_PAYLOAD = 27       // 1+1+4+4+4+1+4 + 4+4 (v0.4.1)
    private const val HANDSHAKE_REQUEST_PAYLOAD_LEGACY = 19  // 旧 PC 端 (无主屏字段)
    private const val HANDSHAKE_RESPONSE_PAYLOAD = 17   // 1+1+1+4+4+4+1+1
    private const val HEARTBEAT_PAYLOAD = 9             // 8+1
    private const val VIDEO_CONFIG_PAYLOAD = 18         // 4+4+4+4+1+1 (v0.4.1)
    private const val VIDEO_CONFIG_PAYLOAD_V2 = 19      // v0.4.2: +fillMode(1B)
    private const val ORIENTATION_CHANGE_PAYLOAD = 10   // 2+4+4
    private const val STYLUS_EVENT_PAYLOAD = 34         // 8+1+6*4+1
    private const val SCROLL_EVENT_PAYLOAD = 24         // 8+4*4
    private const val CURSOR_POS_PAYLOAD = 5            // 2+2+1
    private const val VIDEO_STATS_PAYLOAD = 13          // 4+4+1+4
    private const val TOUCH_EVENT_FIXED_PAYLOAD = 11    // 8+1+1+1 (含 actionIndex)
    private const val TOUCH_CONTACT_PAYLOAD = 20        // 4+4*4

    // ==================== 小端基元读写 ====================

    private fun leBuffer(data: ByteArray, offset: Int, length: Int): ByteBuffer =
        ByteBuffer.wrap(data, offset, length).order(ByteOrder.LITTLE_ENDIAN)

    private fun newLeBuffer(size: Int): ByteBuffer =
        ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN)

    // ==================== 控制帧头 ====================

    /**
     * 读取控制消息帧头 [Type(1B)][Length(2B, LE)]。
     * 校验: 至少 3 字节, 且 Length ≤ CTRL_MSG_MAX_SIZE - 3。
     */
    fun decodeCtrlHeader(data: ByteArray, offset: Int = 0): CtrlHeader? {
        if (data.size - offset < CTRL_HEADER_SIZE) return null
        val type = data[offset].toInt() and 0xFF
        val length = (data[offset + 1].toInt() and 0xFF) or
            ((data[offset + 2].toInt() and 0xFF) shl 8)
        if (length > CTRL_MSG_MAX_SIZE - CTRL_HEADER_SIZE) return null
        return CtrlHeader(type, length)
    }

    /** 构造完整控制帧 [Type(1B)][Length(2B, LE)][Payload] */
    fun encodeCtrlFrame(type: Int, payload: ByteArray): ByteArray {
        require(payload.size <= CTRL_MSG_MAX_SIZE - CTRL_HEADER_SIZE) {
            "控制消息负载超限: ${payload.size}"
        }
        val out = ByteArray(CTRL_HEADER_SIZE + payload.size)
        out[0] = type.toByte()
        out[1] = (payload.size and 0xFF).toByte()
        out[2] = ((payload.size ushr 8) and 0xFF).toByte()
        System.arraycopy(payload, 0, out, CTRL_HEADER_SIZE, payload.size)
        return out
    }

    // ==================== 视频帧头 ====================

    /**
     * 解析视频帧头 [PTS(8B)][Flags(1B)][Size(4B)]。
     * Size 超过 MAX_VIDEO_PAYLOAD 视为解析错位, 返回 null。
     */
    fun decodeVideoFrameHeader(data: ByteArray, offset: Int = 0): VideoFrameHeader? {
        if (data.size - offset < VIDEO_HEADER_SIZE) return null
        val buf = leBuffer(data, offset, VIDEO_HEADER_SIZE)
        val pts = buf.long                       // u64 LE
        val flags = buf.get().toInt() and 0xFF   // u8
        val size = buf.int                       // u32 LE (超过 Int 范围时为负, 一并拒绝)
        if (size < 0 || size > MAX_VIDEO_PAYLOAD) return null
        // 指针坐标 (与画面同帧): -1 表示本帧无指针信息, 保持上次状态
        val cursorX = buf.short.toInt()
        val cursorY = buf.short.toInt()
        val cursorVisible = (buf.get().toInt() and 0xFF) != 0
        return VideoFrameHeader(pts, flags, size, cursorX, cursorY, cursorVisible)
    }

    /** 编码视频帧头 (对称接口, 供测试/工具使用) */
    fun encodeVideoFrameHeader(pts: Long, flags: Int, size: Int,
                               cursorX: Int = -1, cursorY: Int = -1,
                               cursorVisible: Boolean = false): ByteArray {
        val buf = newLeBuffer(VIDEO_HEADER_SIZE)
        buf.putLong(pts)
        buf.put(flags.toByte())
        buf.putInt(size)
        buf.putShort(cursorX.toShort())
        buf.putShort(cursorY.toShort())
        buf.put(if (cursorVisible) 1 else 0)
        return buf.array()
    }

    // ==================== 握手 ====================

    /** 解析 HANDSHAKE_REQUEST 负载 (27B 新版 / 19B 旧版兼容) */
    fun decodeHandshakeRequest(payload: ByteArray): HandshakeRequest? {
        if (payload.size != HANDSHAKE_REQUEST_PAYLOAD &&
            payload.size != HANDSHAKE_REQUEST_PAYLOAD_LEGACY) return null
        val buf = leBuffer(payload, 0, payload.size)
        return HandshakeRequest(
            protoMajor = buf.get().toInt() and 0xFF,
            protoMinor = buf.get().toInt() and 0xFF,
            screenWidth = buf.int,
            screenHeight = buf.int,
            refreshRate = buf.int,
            codec = buf.get().toInt() and 0xFF,
            maxBitrate = buf.int,
            // 旧 PC 端 payload 只到 maxBitrate, 主屏字段为默认 0
            primaryWidth = if (buf.remaining() >= 4) buf.int else 0,
            primaryHeight = if (buf.remaining() >= 4) buf.int else 0,
        )
    }

    /** 解析 HANDSHAKE_RESPONSE 负载 (17B) */
    fun decodeHandshakeResponse(payload: ByteArray): HandshakeResponse? {
        if (payload.size != HANDSHAKE_RESPONSE_PAYLOAD) return null
        val buf = leBuffer(payload, 0, payload.size)
        return HandshakeResponse(
            protoMajor = buf.get().toInt() and 0xFF,
            protoMinor = buf.get().toInt() and 0xFF,
            status = buf.get().toInt() and 0xFF,
            screenWidth = buf.int,
            screenHeight = buf.int,
            density = buf.float,
            supportsH265 = buf.get().toInt() and 0xFF,
            supportsAV1 = buf.get().toInt() and 0xFF,
        )
    }

    /** 构造 HANDSHAKE_RESPONSE 完整帧 (Android → Windows) */
    fun encodeHandshakeResponse(msg: HandshakeResponse): ByteArray {
        val body = newLeBuffer(HANDSHAKE_RESPONSE_PAYLOAD)
        body.put(msg.protoMajor.toByte())
        body.put(msg.protoMinor.toByte())
        body.put(msg.status.toByte())
        body.putInt(msg.screenWidth)
        body.putInt(msg.screenHeight)
        body.putFloat(msg.density)
        body.put(msg.supportsH265.toByte())
        body.put(msg.supportsAV1.toByte())
        return encodeCtrlFrame(CtrlMsgType.HANDSHAKE_RESPONSE.code, body.array())
    }

    // ==================== 心跳 ====================

    /** 解析 HEARTBEAT 负载 (9B) */
    fun decodeHeartbeat(payload: ByteArray): Heartbeat? {
        if (payload.size != HEARTBEAT_PAYLOAD) return null
        val buf = leBuffer(payload, 0, payload.size)
        return Heartbeat(timestamp = buf.long, direction = buf.get().toInt() and 0xFF)
    }

    /** 构造 HEARTBEAT 完整帧 */
    fun encodeHeartbeat(msg: Heartbeat): ByteArray {
        val body = newLeBuffer(HEARTBEAT_PAYLOAD)
        body.putLong(msg.timestamp)
        body.put(msg.direction.toByte())
        return encodeCtrlFrame(CtrlMsgType.HEARTBEAT.code, body.array())
    }

    // ==================== 视频配置 / 旋转 ====================

    /** 解析 CONFIG_VIDEO 负载 (18B) */
    fun decodeVideoConfig(payload: ByteArray): VideoConfig? {
        // v0.4.2 双长度兼容: 18B = 旧格式 (fillMode 默认 FILL), 19B = 新格式
        if (payload.size != VIDEO_CONFIG_PAYLOAD &&
            payload.size != VIDEO_CONFIG_PAYLOAD_V2) return null
        val buf = leBuffer(payload, 0, payload.size)
        val cfg = VideoConfig(
            width = buf.int,
            height = buf.int,
            bitrate = buf.int,
            fps = buf.int,
            codec = buf.get().toInt() and 0xFF,
            lowLatency = buf.get().toInt() and 0xFF,
        )
        if (payload.size == VIDEO_CONFIG_PAYLOAD_V2) {
            return cfg.copy(fillMode = buf.get().toInt() and 0xFF)
        }
        return cfg
    }

    /** 构造 CONFIG_VIDEO 完整帧 (一般由 Windows 端发送, 对称保留) */
    fun encodeVideoConfig(msg: VideoConfig): ByteArray {
        val body = newLeBuffer(VIDEO_CONFIG_PAYLOAD)
        body.putInt(msg.width)
        body.putInt(msg.height)
        body.putInt(msg.bitrate)
        body.putInt(msg.fps)
        body.put(msg.codec.toByte())
        body.put(msg.lowLatency.toByte())
        return encodeCtrlFrame(CtrlMsgType.CONFIG_VIDEO.code, body.array())
    }

    /** 解析 ORIENTATION_CHANGE 负载 (10B) */
    fun decodeOrientationChange(payload: ByteArray): OrientationChange? {
        if (payload.size != ORIENTATION_CHANGE_PAYLOAD) return null
        val buf = leBuffer(payload, 0, payload.size)
        return OrientationChange(
            rotation = buf.short.toInt() and 0xFFFF,
            screenWidth = buf.int,
            screenHeight = buf.int,
        )
    }

    /** 构造 ORIENTATION_CHANGE 完整帧 (Android → Windows) */
    fun encodeOrientationChange(msg: OrientationChange): ByteArray {
        val body = newLeBuffer(ORIENTATION_CHANGE_PAYLOAD)
        body.putShort(msg.rotation.toShort())
        body.putInt(msg.screenWidth)
        body.putInt(msg.screenHeight)
        return encodeCtrlFrame(CtrlMsgType.ORIENTATION_CHANGE.code, body.array())
    }

    // ==================== 触摸事件 ====================

    /**
     * 解析 TOUCH_EVENT 负载: [timestamp(8B)][action(1B)][actionIndex(1B)][pointerCount(1B)][contacts × 20B]
     * 严格校验: pointerCount ≤ 10 且 负载长度 = 11 + pointerCount * 20。
     */
    fun decodeTouchEvent(payload: ByteArray): TouchEvent? {
        if (payload.size < TOUCH_EVENT_FIXED_PAYLOAD) return null
        val buf = leBuffer(payload, 0, payload.size)
        val timestamp = buf.long
        val action = buf.get().toInt() and 0xFF
        val actionIndex = buf.get().toInt() and 0xFF
        val pointerCount = buf.get().toInt() and 0xFF
        if (pointerCount > MAX_TOUCH_POINTS) return null
        val expected = TOUCH_EVENT_FIXED_PAYLOAD + pointerCount * TOUCH_CONTACT_PAYLOAD
        if (payload.size != expected) return null
        val contacts = ArrayList<TouchContact>(pointerCount)
        for (i in 0 until pointerCount) {
            contacts.add(
                TouchContact(
                    id = buf.int,
                    x = buf.float,
                    y = buf.float,
                    pressure = buf.float,
                    size = buf.float,
                )
            )
        }
        return TouchEvent(timestamp, action, actionIndex, contacts)
    }

    /** 构造 TOUCH_EVENT 完整帧 (Android → Windows) */
    fun encodeTouchEvent(msg: TouchEvent): ByteArray {
        val count = minOf(msg.contacts.size, MAX_TOUCH_POINTS)
        val body = newLeBuffer(TOUCH_EVENT_FIXED_PAYLOAD + count * TOUCH_CONTACT_PAYLOAD)
        body.putLong(msg.timestamp)
        body.put(msg.action.toByte())
        body.put(msg.actionIndex.toByte())
        body.put(count.toByte())
        for (i in 0 until count) {
            val c = msg.contacts[i]
            body.putInt(c.id)
            body.putFloat(c.x)
            body.putFloat(c.y)
            body.putFloat(c.pressure)
            body.putFloat(c.size)
        }
        return encodeCtrlFrame(CtrlMsgType.TOUCH_EVENT.code, body.array())
    }

    // ==================== 手写笔事件 ====================

    /** 解析 STYLUS_EVENT 负载 (34B) */
    fun decodeStylusEvent(payload: ByteArray): StylusEvent? {
        if (payload.size != STYLUS_EVENT_PAYLOAD) return null
        val buf = leBuffer(payload, 0, payload.size)
        return StylusEvent(
            timestamp = buf.long,
            action = buf.get().toInt() and 0xFF,
            x = buf.float,
            y = buf.float,
            pressure = buf.float,
            tiltX = buf.float,
            tiltY = buf.float,
            orientation = buf.float,
            buttons = buf.get().toInt() and 0xFF,
        )
    }

    /** 构造 STYLUS_EVENT 完整帧 (Android → Windows) */
    fun encodeStylusEvent(msg: StylusEvent): ByteArray {
        val body = newLeBuffer(STYLUS_EVENT_PAYLOAD)
        body.putLong(msg.timestamp)
        body.put(msg.action.toByte())
        body.putFloat(msg.x)
        body.putFloat(msg.y)
        body.putFloat(msg.pressure)
        body.putFloat(msg.tiltX)
        body.putFloat(msg.tiltY)
        body.putFloat(msg.orientation)
        body.put(msg.buttons.toByte())
        return encodeCtrlFrame(CtrlMsgType.STYLUS_EVENT.code, body.array())
    }

    // ==================== 滚轮事件 ====================

    /** 解析 SCROLL_EVENT 负载 (24B) */
    fun decodeScrollEvent(payload: ByteArray): ScrollEvent? {
        if (payload.size != SCROLL_EVENT_PAYLOAD) return null
        val buf = leBuffer(payload, 0, payload.size)
        return ScrollEvent(
            timestamp = buf.long,
            x = buf.float,
            y = buf.float,
            hScroll = buf.float,
            vScroll = buf.float,
        )
    }

    /** 构造 SCROLL_EVENT 完整帧 (Android → Windows) */
    fun encodeScrollEvent(msg: ScrollEvent): ByteArray {
        val body = newLeBuffer(SCROLL_EVENT_PAYLOAD)
        body.putLong(msg.timestamp)
        body.putFloat(msg.x)
        body.putFloat(msg.y)
        body.putFloat(msg.hScroll)
        body.putFloat(msg.vScroll)
        return encodeCtrlFrame(CtrlMsgType.SCROLL_EVENT.code, body.array())
    }

    // ==================== 鼠标指针位置 ====================

    /**
     * 解析 CURSOR_POS 负载 (5B: int16 x, int16 y, uint8 visible)。
     * 坐标为视频画面内的像素位置, 由 CursorOverlayView 叠加绘制。
     */
    fun decodeCursorPos(payload: ByteArray): CursorPos? {
        if (payload.size != CURSOR_POS_PAYLOAD) return null
        val buf = leBuffer(payload, 0, payload.size)
        return CursorPos(
            x = buf.short.toInt(),       // int16 小端, 保留符号
            y = buf.short.toInt(),
            visible = (buf.get().toInt() and 0xFF) != 0
        )
    }

    // ==================== 解码统计 (A6 延迟标定) ====================

    /** 构造 VIDEO_STATS 完整帧 (Android → Windows, 经 sendFrame 发送) */
    fun encodeVideoStats(msg: VideoStats): ByteArray {
        val body = newLeBuffer(VIDEO_STATS_PAYLOAD)
        body.putInt(msg.decodeDelayP50Us)
        body.putInt(msg.decodeDelayP95Us)
        body.put(msg.queueDepth.toByte())
        body.putInt(msg.droppedFrames)
        return encodeCtrlFrame(CtrlMsgType.VIDEO_STATS.code, body.array())
    }

    /** 构造 BITRATE_ADAPT 完整帧 (4B u32 LE 目标码率 bps) */
    fun encodeBitrateAdapt(bitrateBps: Int): ByteArray {
        val body = newLeBuffer(4)
        body.putInt(bitrateBps)
        return encodeCtrlFrame(CtrlMsgType.BITRATE_ADAPT.code, body.array())
    }

    /**
     * 构造 CODEC_FALLBACK 完整帧 (v0.4.3 阶段三, Android → Windows):
     * 负载 = [codec 1B], 请求 PC 端切换编码格式 (通常 HEVC → H.264) 并重建编码器。
     */
    fun encodeCodecFallback(codec: VideoCodec): ByteArray {
        val body = newLeBuffer(1)
        body.put(codec.code.toByte())
        return encodeCtrlFrame(CtrlMsgType.CODEC_FALLBACK.code, body.array())
    }

    // 注: FPS_ADAPT (0x33) 协议类型保留, 但平板端不提供 Hz 调整
    // (Hz 由 PC 端启动参数与虚拟屏刷新率决定), 故不提供编码入口。

    // ==================== 无负载消息 (uss_protocol.h 未定义结构体) ====================

    /** 构造 REQUEST_IDR 完整帧 (空负载, Android → Windows 请求关键帧) */
    fun encodeRequestIdr(): ByteArray =
        encodeCtrlFrame(CtrlMsgType.REQUEST_IDR.code, ByteArray(0))

    /** 构造 DISCONNECT 完整帧 (空负载) */
    fun encodeDisconnect(): ByteArray =
        encodeCtrlFrame(CtrlMsgType.DISCONNECT.code, ByteArray(0))
}
