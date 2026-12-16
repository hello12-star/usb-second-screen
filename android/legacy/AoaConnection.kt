package com.usbsecondscreen.usb

import android.app.PendingIntent
import android.content.Intent
import android.hardware.usb.UsbAccessory
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.ParcelFileDescriptor
import java.io.EOFException
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.IOException
import java.io.InputStream
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.atomic.AtomicBoolean

/**
 * AOA 配件模式连接管理 (Android 端)。
 *
 * 角色: Windows PC 作为 AOA 配件 (accessory), 平板通过 UsbManager.openAccessory()
 * 打开配件, 获得一条双工字节流 (ParcelFileDescriptor), 用 FileInputStream /
 * FileOutputStream 包装, 分别作为下行 (PC→Android) 读端与上行 (Android→PC) 写端。
 *
 * 线程模型:
 *  - 读线程 (uss-usb-read):  独占读取下行流, 解复用后回调 Listener;
 *  - 写线程 (uss-usb-write): 从发送队列取完整控制帧写入上行流, 与读路径完全分离。
 *
 * 帧类型判定 (单条字节流的解复用规则):
 *  AOA 打开后只有一条双工流, PC→Android 方向同时承载视频帧与控制消息, 而
 *  控制帧头 [Type(1B)][Length(2B, LE)] 与视频帧头 [PTS(8B)]... 前 3 字节语义不同,
 *  协议 (uss_protocol.h) 未定义通道标记, 故按以下规则判定 (不改动任何协议字段):
 *   1) Type 属于 PC→Android 控制类型且 Length 精确等于该类型固定负载长度 → 控制消息;
 *   2) 否则按视频帧头解析, 并校验 Flags 保留位 (低 4 位必须为 0) 与 Size 上限。
 *  视频 PTS 低 3 字节偶然命中 (Type, Length) 的概率约 2^-24, 且 Flags/Size 双重校验
 *  能拦截绝大部分错位; 校验失败按协议错误断开, 由上层重新握手。
 *
 * 缓冲区: 读取使用 16384 字节块 (uss_protocol.h: USB_BUFFER_SIZE, Android 推荐值,
 * 必须 >= 4096)。512 字节小缓冲会显著增加 USB 传输次数, 实测引入约 254ms 延迟。
 */
class AoaConnection(
    private val usbManager: UsbManager,
    private val listener: Listener,
) {

    /** 上层回调接口。回调发生在内部 I/O 线程, 切主线程请调用方自行 post。 */
    interface Listener {
        /** 收到一帧视频编码数据 (Annex-B NAL)。pts 单位 us, flags 见 [FrameFlag] */
        fun onVideoFrame(pts: Long, flags: Int, data: ByteArray)

        /** 收到一条控制消息。payload 不含 3 字节帧头, 类型见 [CtrlMsgType] */
        fun onControlMessage(type: Int, payload: ByteArray)

        /** 连接建立 (读写线程已启动) */
        fun onConnected() {}

        /** 断线 (EOF / I/O 异常 / 主动关闭), 只会回调一次 */
        fun onDisconnected(reason: String) {}
    }

    companion object {
        /**
         * USB 读缓冲区: uss_protocol.h 规定 16384 (Android 推荐值, 必须 >= 4096)。
         * 512 字节小缓冲会显著增加 USB 传输次数, 实测引入约 254ms 延迟。
         */
        const val USB_BUFFER_SIZE = 16384

        /** 控制帧头长度 [Type(1B)][Length(2B, LE)] */
        const val CTRL_HEADER_SIZE = ProtocolCodec.CTRL_HEADER_SIZE

        /** 视频帧头长度 [PTS(8B)][Flags(1B)][Size(4B)] */
        const val VIDEO_HEADER_SIZE = ProtocolCodec.VIDEO_HEADER_SIZE

        /** 控制消息负载上限: CTRL_MSG_MAX_SIZE - 帧头 */
        const val MAX_CTRL_PAYLOAD = ProtocolCodec.CTRL_MSG_MAX_SIZE - CTRL_HEADER_SIZE

        /** 视频帧 Flags 保留位掩码 (低 4 位必须为 0) */
        private const val FLAGS_RESERVED_MASK = FrameFlag.RESERVED_MASK

        /**
         * PC→Android 控制类型 → 允许的负载长度集合 (与 uss_protocol.h 结构体一致)。
         * 仅收录 PC 下行方向可能出现的控制消息, 用于与视频帧解复用。
         *
         * 值为 Set (审查修复): 同类型多长度并存 (协议扩展双长度兼容), 精确匹配
         * 任一长度即按控制帧消费。此前单长度表随协议演进脱节 (HANDSHAKE_REQUEST
         * 19→27, CONFIG_VIDEO 18→19) 导致 AOA 路径把控制帧误当视频帧。
         *
         * 注: BITRATE_ADAPT 是 Android→PC 方向, PC 端不下发, 不收录
         * (旧版误收录 4B — 视频帧头前 3 字节偶然命中 [0x32][04 00] 的概率
         * 约 2^-24 且 Flags 校验兜底, 但白名单应只含真实下行类型)。
         */
        private val PC_CTRL_PAYLOAD_LENGTHS: Map<Int, Set<Int>> = mapOf(
            CtrlMsgType.HANDSHAKE_REQUEST.code to setOf(19, 27),  // 旧版 19 / v0.4.1+ 27
            CtrlMsgType.HEARTBEAT.code to setOf(9),               // 8+1
            CtrlMsgType.DISCONNECT.code to setOf(0),              // 空负载
            CtrlMsgType.CONFIG_VIDEO.code to setOf(18, 19),       // 旧版 18 / v0.4.2+ 19(+fillMode)
        )

        /**
         * 从 Intent 中取 AOA 配件 (ACTION_USB_ACCESSORY_ATTACHED /
         * ACTION_USB_ACCESSORY_PERMISSION 广播携带 EXTRA_ACCESSORY)。
         * 注: UsbManager 无 getAccessory(Intent) 公开 API, 需从 Intent extras 取;
         *     API 33+ 用带类型的 getParcelableExtra(name, clazz), 更低版本用旧重载。
         */
        fun findAccessory(intent: Intent): UsbAccessory? =
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                intent.getParcelableExtra(UsbManager.EXTRA_ACCESSORY, UsbAccessory::class.java)
            } else {
                @Suppress("DEPRECATION")
                intent.getParcelableExtra(UsbManager.EXTRA_ACCESSORY)
            }

        /** 是否为 AOA 配件接入广播 */
        fun isAccessoryAttached(intent: Intent): Boolean =
            intent.action == UsbManager.ACTION_USB_ACCESSORY_ATTACHED && findAccessory(intent) != null
    }

    private val connected = AtomicBoolean(false)
    private val writeQueue = LinkedBlockingQueue<ByteArray>()
    private val poison = ByteArray(0) // 写线程退出毒丸 (引用比较)

    @Volatile private var pfd: ParcelFileDescriptor? = null
    @Volatile private var input: FileInputStream? = null
    @Volatile private var output: FileOutputStream? = null
    @Volatile private var readThread: Thread? = null
    @Volatile private var writeThread: Thread? = null

    fun isConnected(): Boolean = connected.get()

    /** 是否已持有配件访问权限 (openAccessory 前必须为 true) */
    fun hasPermission(accessory: UsbAccessory): Boolean = usbManager.hasPermission(accessory)

    /**
     * 请求配件访问权限, 结果经 ACTION_USB_ACCESSORY_PERMISSION 广播返回。
     * 注意: 传入的 PendingIntent 在 API 31+ 必须为 FLAG_MUTABLE
     * (系统需回填 EXTRA_PERMISSION_GRANTED 等结果 extras, IMMUTABLE 会丢失)。
     */
    fun requestPermission(accessory: UsbAccessory, pendingIntent: PendingIntent) {
        usbManager.requestPermission(accessory, pendingIntent)
    }

    /**
     * 打开 AOA 配件并启动读写线程。
     * @return true = 连接成功 (onConnected 已回调); false = 无权限或打开失败。
     */
    fun connect(accessory: UsbAccessory): Boolean {
        if (connected.get()) return true
        if (!usbManager.hasPermission(accessory)) return false
        // UsbManager.openAccessory 获取双向 ParcelFileDescriptor
        val fd = usbManager.openAccessory(accessory) ?: return false
        pfd = fd
        input = FileInputStream(fd.fileDescriptor)    // 下行读端 (PC → Android)
        output = FileOutputStream(fd.fileDescriptor)  // 上行写端 (Android → PC)
        connected.set(true)
        writeThread = Thread(::writeLoop, "uss-usb-write").apply {
            isDaemon = true
            start()
        }
        readThread = Thread(::readLoop, "uss-usb-read").apply {
            isDaemon = true
            start()
        }
        listener.onConnected()
        return true
    }

    /**
     * 发送一条控制消息 (自动加 [Type(1B)][Length(2B, LE)] 帧头), 非阻塞。
     * @return false = 未连接 / 负载超限 / 队列拒绝
     */
    fun sendControl(type: Int, payload: ByteArray = ByteArray(0)): Boolean {
        if (!connected.get()) return false
        if (payload.size > MAX_CTRL_PAYLOAD) return false
        return writeQueue.offer(ProtocolCodec.encodeCtrlFrame(type, payload))
    }

    /**
     * 发送一条完整控制帧 (ProtocolCodec.encodeXxx 的输出, 已含帧头), 非阻塞。
     * @return false = 未连接 / 队列拒绝
     */
    fun sendFrame(frame: ByteArray): Boolean {
        if (!connected.get()) return false
        return writeQueue.offer(frame)
    }

    /** 关闭连接 (幂等), 阻塞中的读写会因 fd 关闭而退出 */
    fun close() {
        disconnect("主动关闭")
        writeQueue.offer(poison) // 唤醒可能阻塞在 take() 的写线程
    }

    // ==================== 读线程: 解复用视频帧 / 控制消息 ====================

    private fun readLoop() {
        val stream = input ?: return
        val reader = ExactReader(stream)
        try {
            while (connected.get()) {
                // 两种帧格式都以 3 字节起始, 先取帧头候选
                val head = reader.readExact(CTRL_HEADER_SIZE)
                val ctrl = ProtocolCodec.decodeCtrlHeader(head)
                val expectedLengths = ctrl?.let { PC_CTRL_PAYLOAD_LENGTHS[it.type] }

                if (ctrl != null && expectedLengths != null && ctrl.length in expectedLengths) {
                    // ---- 控制消息: [Type][Length][Payload] ----
                    val payload = reader.readExact(ctrl.length)
                    listener.onControlMessage(ctrl.type, payload)
                } else {
                    // ---- 视频帧: 头 3 字节是 PTS 的低 3 字节, 补齐 13 字节帧头 ----
                    val headerBytes = ByteArray(VIDEO_HEADER_SIZE)
                    System.arraycopy(head, 0, headerBytes, 0, CTRL_HEADER_SIZE)
                    val rest = reader.readExact(VIDEO_HEADER_SIZE - CTRL_HEADER_SIZE)
                    System.arraycopy(rest, 0, headerBytes, CTRL_HEADER_SIZE, rest.size)

                    val header = ProtocolCodec.decodeVideoFrameHeader(headerBytes)
                        ?: throw IOException("视频帧头非法 (Size 超限)")
                    if (header.flags and FLAGS_RESERVED_MASK != 0) {
                        throw IOException(
                            "视频帧 Flags 保留位非 0: 0x${header.flags.toString(16)}"
                        )
                    }
                    val data = reader.readExact(header.size)
                    listener.onVideoFrame(header.pts, header.flags, data)
                }
            }
        } catch (e: EOFException) {
            disconnect("USB 流结束 (EOF)")
        } catch (e: IOException) {
            disconnect("USB 读取失败: ${e.message ?: e.javaClass.simpleName}")
        }
    }

    // ==================== 写线程: 控制消息串行出队 ====================

    private fun writeLoop() {
        val stream = output ?: return
        try {
            while (true) {
                val frame = writeQueue.take() // 阻塞等待
                if (frame === poison) break
                stream.write(frame)
                stream.flush()
            }
        } catch (e: InterruptedException) {
            Thread.currentThread().interrupt()
        } catch (e: IOException) {
            disconnect("USB 写入失败: ${e.message ?: e.javaClass.simpleName}")
        }
    }

    // ==================== 断线处理 ====================

    private fun disconnect(reason: String) {
        if (!connected.compareAndSet(true, false)) return
        closeQuietly()
        writeQueue.offer(poison)
        listener.onDisconnected(reason)
    }

    private fun closeQuietly() {
        try { input?.close() } catch (_: IOException) { }
        try { output?.close() } catch (_: IOException) { }
        try { pfd?.close() } catch (_: IOException) { }
        input = null
        output = null
        pfd = null
    }

    /**
     * 定长读取器: 内部以 16384 字节块读取 USB 流, 对外提供 readExact 语义。
     * USB 流是字节流, 单次 read() 可能返回任意长度, 帧解析必须补齐到定长。
     */
    private class ExactReader(private val input: InputStream) {
        private val chunk = ByteArray(USB_BUFFER_SIZE) // 关键: 16384, 不要用 512
        private var pos = 0
        private var end = 0

        /** 读满 length 字节; 流提前结束抛 EOFException */
        fun readExact(length: Int): ByteArray {
            val out = ByteArray(length)
            var offset = 0
            while (offset < length) {
                if (pos == end) fill()
                val n = minOf(end - pos, length - offset)
                System.arraycopy(chunk, pos, out, offset, n)
                pos += n
                offset += n
            }
            return out
        }

        private fun fill() {
            val n = input.read(chunk, 0, chunk.size)
            if (n < 0) throw EOFException("USB 输入流结束")
            pos = 0
            end = n
        }
    }
}
