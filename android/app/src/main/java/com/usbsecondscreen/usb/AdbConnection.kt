package com.usbsecondscreen.usb

import android.util.Log
import java.io.Closeable
import java.io.EOFException
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.atomic.AtomicBoolean

/**
 * ADB 隧道 TCP 连接管理 (Android 端)。
 *
 * 架构 (与 AOA 配件模式并列的另一套传输后端, 上层接口保持一致):
 * ```
 *   Windows 监听 127.0.0.1:27183 (视频) / 127.0.0.1:27184 (控制)
 *               ↑ adb reverse 把平板的 27183/27184 反向映射到 PC 的同一端口
 *   Android App 连接自己的 127.0.0.1:27183 / 27184
 * ```
 * 全程只走 USB 数据线 (adb 通道), 不经过局域网/WiFi, 不需要两端处于同一网段。
 *
 * 通道划分 (与 AOA 单流解复用的关键区别):
 *  - 视频通道 27183: Android 侧【只读】, Windows 单向推送 [PTS(8B)][Flags(1B)][Size(4B)][Payload];
 *  - 控制通道 27184: Android 侧【读写】, 双向承载 [Type(1B)][Length(2B, LE)][Payload]。
 *  因此这里不需要 AoaConnection 里的 "前 3 字节启发式解复用" —— 每条流只承载一种帧,
 *  解析就是纯粹的顺序定长读取。前提: Windows 端视频 socket 上只发视频帧、控制 socket
 *  上只发控制消息 (由 ../../windows/transport/tcp_transport 保证)。
 *
 * 线程模型 (与 AoaConnection 对称, 便于 ScreenService 复用):
 *  - 视频读线程 "uss-adb-video-read": 独占视频通道, 解出视频帧后回调 Listener;
 *  - 控制读线程 "uss-adb-cmd-read":  独占控制通道读方向, 解出控制消息后回调 Listener;
 *  - 控制写线程 "uss-adb-cmd-write": 从发送队列取完整控制帧写入控制通道, 与读路径分离;
 *  - 重连线程 "uss-adb-reconnect":   意外断线后按固定间隔重试, 达到上限后停止。
 *
 * 缓冲区: 读取使用 16384 字节块 (uss_protocol.h: USB_BUFFER_SIZE, Android 推荐值,
 * 必须 >= 4096)。小缓冲会显著增加系统调用次数并引入额外延迟。
 *
 * 权限: 即使目标地址是 127.0.0.1 回环地址, 也必须声明 android.permission.INTERNET。
 *  Android 在 socket() 创建阶段就做校验 (内核对 AF_INET/AF_INET6 的 UID 白名单,
 *  即 GID 3003 AID_INET), 与目标地址无关; 缺少该权限时 connect 会直接失败并抛
 *  SocketException: socket failed: EACCES (Permission denied)。故 openSocket()
 *  同时兜住 IOException 与 SecurityException 两种表现。
 */
class AdbConnection(
    private val listener: Listener,
    /** 目标主机: 恒为回环地址 (经 adb reverse 到 PC) */
    private val host: String = LOOPBACK_HOST,
    /** 视频通道端口 */
    private val videoPort: Int = VIDEO_PORT,
    /** 控制通道端口 */
    private val controlPort: Int = CONTROL_PORT,
) {

    /** 上层回调接口。回调发生在内部 I/O 线程, 切主线程请调用方自行 post。 */
    interface Listener {
        /** 收到一帧视频编码数据 (Annex-B NAL)。pts 单位 us, flags 见 [FrameFlag] */
        fun onVideoFrame(pts: Long, flags: Int, data: ByteArray)

        /**
         * 收到与视频帧同帧的鼠标指针坐标。
         * DXGI 桌面图像不含指针, 由 PC 端随帧上报, 这里驱动叠加层绘制。
         * 默认空实现: 不关心指针的调用方无需覆写。
         */
        fun onCursorPos(x: Int, y: Int, visible: Boolean) {}

        /** 收到一条控制消息。payload 不含 3 字节帧头, 类型见 [CtrlMsgType] */
        fun onControlMessage(type: Int, payload: ByteArray)

        /** 连接建立 (读/写线程已启动) */
        fun onConnected() {}

        /** 断线 (EOF / I/O 异常 / 主动关闭), 每次断线只回调一次 */
        fun onDisconnected(reason: String) {}
    }

    companion object {
        private const val TAG = "USS-AdbConn"

        /** 回环地址: adb reverse 建立的隧道入口在平板本地 */
        const val LOOPBACK_HOST = "127.0.0.1"

        /** 视频通道端口 (Windows 监听, adb reverse 映射) */
        const val VIDEO_PORT = 27183

        /** 控制通道端口 (Windows 监听, adb reverse 映射) */
        const val CONTROL_PORT = 27184

        /** 单条 socket 连接超时 (ms): 需求要求 3-5 秒 */
        const val CONNECT_TIMEOUT_MS = 4_000

        /** 断线后重连间隔 (ms) */
        const val RECONNECT_DELAY_MS = 1_000L

        /** 断线后最多重连次数 */
        const val MAX_RECONNECT_ATTEMPTS = 10

        /**
         * 读缓冲区: uss_protocol.h 规定 16384 (Android 推荐值, 必须 >= 4096)。
         * 小缓冲会显著增加传输次数并引入额外延迟。
         */
        const val BUFFER_SIZE = 16384

        /** 兼容 AoaConnection 的命名, 语义相同 (16384) */
        const val USB_BUFFER_SIZE = BUFFER_SIZE

        /** flush 关闭时等待写线程排空队列的上限 (ms), 见 [close] */
        private const val WRITE_FLUSH_WAIT_MS = 200L

        /** 控制帧头长度 [Type(1B)][Length(2B, LE)] */
        const val CTRL_HEADER_SIZE = ProtocolCodec.CTRL_HEADER_SIZE

        /** 视频帧头长度 [PTS(8B)][Flags(1B)][Size(4B)] */
        const val VIDEO_HEADER_SIZE = ProtocolCodec.VIDEO_HEADER_SIZE

        /** 控制消息负载上限: CTRL_MSG_MAX_SIZE - 帧头 */
        const val MAX_CTRL_PAYLOAD = ProtocolCodec.CTRL_MSG_MAX_SIZE - CTRL_HEADER_SIZE

        /** 视频帧 Flags 保留位掩码 (低 4 位必须为 0) */
        private const val FLAGS_RESERVED_MASK = FrameFlag.RESERVED_MASK
    }

    private val connected = AtomicBoolean(false)

    /** 控制通道发送队列 (写线程独占消费) */
    private val writeQueue = LinkedBlockingQueue<ByteArray>()

    /** 写线程退出毒丸 (引用比较) */
    private val poison = ByteArray(0)

    /** 连接/断开/重连的状态互斥锁 */
    private val connectLock = Any()

    /**
     * 连接代数: 每次成功建立连接自增。
     * 旧连接的残余 I/O 线程在退出时用它判断"我是不是已经过期", 避免旧线程把
     * 刚刚重建成功的新连接又关掉 (重连竞态)。
     */
    @Volatile
    private var generation = 0

    /** true = 用户主动断开, 不再自动重连 */
    @Volatile
    private var userClosed = false

    @Volatile
    private var videoSocket: Socket? = null

    @Volatile
    private var controlSocket: Socket? = null

    @Volatile
    private var videoInput: InputStream? = null

    @Volatile
    private var controlInput: InputStream? = null

    @Volatile
    private var controlOutput: OutputStream? = null

    @Volatile
    private var reconnectThread: Thread? = null

    /** 控制通道写线程引用 (A5 flush 关闭时需要 join 它排空队列) */
    @Volatile
    private var writeThread: Thread? = null

    fun isConnected(): Boolean = connected.get()

    /**
     * 建立两条 TCP 连接并启动 I/O 线程。
     *
     * 本方法会阻塞至多 2 × [CONNECT_TIMEOUT_MS] (两条 socket 依次连接),
     * **禁止在主线程调用** —— ScreenService 在独立线程 "uss-adb-connect" 中执行。
     *
     * @return true = 两条 socket 均已连上, I/O 线程已启动, [Listener.onConnected] 已回调;
     *         false = 连接失败 (PC 端未启动 / adb reverse 未执行 / 缺少 INTERNET 权限)。
     *         注意: 这里的 false 不触发 [Listener.onDisconnected], 由调用方展示提示文案。
     */
    fun connect(): Boolean {
        // 用户发起: 显式清除"主动关闭"标记, 允许后续自动重连
        userClosed = false
        Log.i(TAG, "开始连接 $host:$videoPort / $host:$controlPort")
        val ok = tryConnect()
        Log.i(TAG, "连接结果: $ok")
        return ok
    }

    /** 实际建链 (connect() 与重连线程共用; 不改变 userClosed 语义) */
    private fun tryConnect(): Boolean {
        val gen: Int
        synchronized(connectLock) {
            if (connected.get()) return true
            gen = openAndStartLocked()
        }
        if (gen == 0) return false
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
     * 帧写入【控制通道】(视频通道在 Android 侧是只读的)。
     * @return false = 未连接 / 队列拒绝
     */
    fun sendFrame(frame: ByteArray): Boolean {
        if (!connected.get()) return false
        return writeQueue.offer(frame)
    }

    /** 主动断开 (幂等), 之后不再自动重连 */
    fun disconnect() {
        userClosed = true
        // 打断正在 sleep 的重连线程, 避免它把刚被用户关掉的连接又拉起来
        reconnectThread?.interrupt()
        handleFailure(generation, "主动关闭")
    }

    /**
     * 关闭连接 (幂等), 之后不再自动重连。保留 AoaConnection 的命名以便上层零改动。
     *
     * @param flush true = 排空关闭 (IMPROVEMENT-PLAN A5): 调用方应先用 [sendFrame]
     *   把 DISCONNECT 帧入队再调用本方法; 这里追加毒丸让写线程发完队列内已有帧后
     *   退出, 并限时 join, 保证离场帧可靠送达后再关 socket。
     *   false = 立即关闭 (队列中未发出的帧丢失)。
     */
    fun close(flush: Boolean = false) {
        if (flush) {
            // 毒丸排在 DISCONNECT 帧之后: 写线程发完离场帧即退出, join 快速返回
            if (connected.get()) {
                writeQueue.offer(poison)
            }
            val writer = writeThread
            if (writer != null && writer.isAlive) {
                try {
                    writer.join(WRITE_FLUSH_WAIT_MS)
                } catch (_: InterruptedException) {
                    Thread.currentThread().interrupt()
                }
            }
        }
        disconnect()
    }

    // ==================== 建链 ====================

    /** 建立两条 socket 并启动线程 (调用方必须持有 [connectLock])。@return 连接代数, 0 = 失败 */
    private fun openAndStartLocked(): Int {
        // 视频通道: Android 只读, 但 socket 本身无需区分方向
        val video = openSocket(videoPort) ?: return 0
        // 控制通道
        val control = openSocket(controlPort)
        if (control == null) {
            closeQuietly(video)
            return 0
        }

        val vin: InputStream
        val cin: InputStream
        val cout: OutputStream
        try {
            vin = video.getInputStream()
            cin = control.getInputStream()
            cout = control.getOutputStream()
        } catch (e: IOException) {
            closeQuietly(video)
            closeQuietly(control)
            return 0
        }

        videoSocket = video
        controlSocket = control
        videoInput = vin
        controlInput = cin
        controlOutput = cout

        // 丢弃上一代连接遗留的待发帧与毒丸, 否则新写线程会立刻被毒丸退出
        writeQueue.clear()

        generation++
        val gen = generation
        connected.set(true)
        startIoThreads(gen)
        return gen
    }

    /**
     * 连接单个端口。
     * 失败情形: 连接被拒 (PC 端未监听 / adb reverse 未建立) → IOException;
     *          缺少 INTERNET 权限 → socket() 阶段 EACCES (IOException 或 SecurityException)。
     */
    private fun openSocket(port: Int): Socket? = try {
        Socket().apply {
            tcpNoDelay = true   // 控制通道小包低延迟, 关闭 Nagle 合包
            keepAlive = true
            connect(InetSocketAddress(host, port), CONNECT_TIMEOUT_MS)
        }
    } catch (e: IOException) {
        Log.w(TAG, "连接 $host:$port 失败: ${e.javaClass.simpleName}: ${e.message}")
        null
    } catch (e: SecurityException) {
        Log.w(TAG, "连接 $host:$port 被安全策略拒绝 (缺 INTERNET 权限?): ${e.message}")
        null
    }

    private fun startIoThreads(gen: Int) {
        Thread({ videoReadLoop(gen) }, "uss-adb-video-read").apply {
            isDaemon = true
            start()
        }
        Thread({ controlReadLoop(gen) }, "uss-adb-cmd-read").apply {
            isDaemon = true
            start()
        }
        writeThread = Thread({ writeLoop(gen) }, "uss-adb-cmd-write").apply {
            isDaemon = true
            start()
        }
    }

    // ==================== 视频读线程 (只读通道) ====================

    private fun videoReadLoop(gen: Int) {
        val stream = videoInput ?: return
        val reader = ExactReader(stream)
        Log.i(TAG, "视频读取循环启动 (gen=$gen)")
        try {
            var frameCount = 0L
            while (isActive(gen)) {
                // 视频通道只承载视频帧:
                // [PTS(8)][Flags(1)][Size(4)][CursorX(2)][CursorY(2)][CursorVisible(1)][Payload]
                val headerBytes = reader.readExact(VIDEO_HEADER_SIZE)
                val header = ProtocolCodec.decodeVideoFrameHeader(headerBytes)
                    ?: throw IOException("视频帧头非法 (Size 超限)")
                if (header.flags and FLAGS_RESERVED_MASK != 0) {
                    throw IOException("视频帧 Flags 保留位非 0: 0x${header.flags.toString(16)}")
                }
                val data = reader.readExact(header.size)
                frameCount++
                if (frameCount <= 3 || frameCount % 60 == 0L) {
                    Log.d(TAG, "视频帧 #$frameCount: size=${header.size} flags=0x${header.flags.toString(16)} " +
                        "cursor=(${header.cursorX},${header.cursorY}) vis=${header.cursorVisible}")
                }
                listener.onVideoFrame(header.pts, header.flags, data)
                // 指针坐标与画面同帧到达: 立即更新叠加层, 避免走控制通道的时序错位。
                // cursorX < 0 表示本帧无指针信息, 保持上次状态。
                if (header.cursorX >= 0) {
                    listener.onCursorPos(header.cursorX, header.cursorY, header.cursorVisible)
                }
            }
        } catch (e: EOFException) {
            Log.w(TAG, "视频通道 EOF (gen=$gen)")
            handleFailure(gen, "视频通道已结束 (EOF)")
        } catch (e: IOException) {
            Log.w(TAG, "视频通道异常 (gen=$gen): ${e.message}")
            handleFailure(gen, "视频通道读取失败: ${e.message ?: e.javaClass.simpleName}")
        }
    }

    // ==================== 控制读线程 ====================

    private fun controlReadLoop(gen: Int) {
        val stream = controlInput ?: return
        val reader = ExactReader(stream)
        try {
            while (isActive(gen)) {
                // 控制通道只承载控制消息: [Type(1B)][Length(2B, LE)][Payload]
                val headBytes = reader.readExact(CTRL_HEADER_SIZE)
                val header = ProtocolCodec.decodeCtrlHeader(headBytes)
                    ?: throw IOException("控制帧头非法 (Length 超限)")
                val payload = reader.readExact(header.length)
                listener.onControlMessage(header.type, payload)
            }
        } catch (e: EOFException) {
            handleFailure(gen, "控制通道已结束 (EOF)")
        } catch (e: IOException) {
            handleFailure(gen, "控制通道读取失败: ${e.message ?: e.javaClass.simpleName}")
        }
    }

    // ==================== 控制写线程 ====================

    private fun writeLoop(gen: Int) {
        val stream = controlOutput ?: return
        try {
            while (true) {
                val frame = writeQueue.take() // 阻塞等待
                if (frame === poison) break
                if (!isActive(gen)) break
                stream.write(frame)
                stream.flush()
            }
        } catch (e: InterruptedException) {
            Thread.currentThread().interrupt()
        } catch (e: IOException) {
            handleFailure(gen, "控制通道写入失败: ${e.message ?: e.javaClass.simpleName}")
        }
    }

    // ==================== 断线 / 重连 ====================

    /** 线程是否仍属于当前有效连接 (代数一致且未断开) */
    private fun isActive(gen: Int): Boolean = connected.get() && gen == generation

    /**
     * 统一的断线入口。代数不一致的调用来自上一代连接残余线程, 直接忽略,
     * 避免旧线程误杀刚重建的新连接。
     */
    private fun handleFailure(gen: Int, reason: String) {
        Log.w(TAG, "handleFailure: gen=$gen reason=$reason")
        val shouldReconnect = synchronized(connectLock) {
            if (gen != generation) return
            // 多个线程可能同时报错: CAS 保证 onDisconnected 只回调一次
            if (!connected.compareAndSet(true, false)) return
            closeSocketsLocked()
            writeQueue.offer(poison) // 唤醒可能阻塞在 take() 的写线程
            !userClosed
        }
        // 回调放在锁外, 避免上层在 onDisconnected 里回调本类造成死锁
        listener.onDisconnected(reason)
        if (shouldReconnect) scheduleReconnect()
    }

    /** 断线后自动重连: 间隔 [RECONNECT_DELAY_MS], 最多 [MAX_RECONNECT_ATTEMPTS] 次 */
    private fun scheduleReconnect() {
        synchronized(connectLock) {
            if (userClosed) return
            val current = reconnectThread
            if (current != null && current.isAlive) return
            reconnectThread = Thread(::reconnectLoop, "uss-adb-reconnect").apply {
                isDaemon = true
                start()
            }
        }
    }

    private fun reconnectLoop() {
        var attempt = 0
        while (attempt < MAX_RECONNECT_ATTEMPTS) {
            if (userClosed) return
            try {
                Thread.sleep(RECONNECT_DELAY_MS)
            } catch (e: InterruptedException) {
                Thread.currentThread().interrupt()
                return
            }
            if (userClosed) return
            attempt++
            // 成功时 tryConnect() 内部已回调 onConnected, 直接退出重连线程
            if (tryConnect()) return
        }
        // 重试次数用尽: 保持断开状态, 上层可用"启动副屏"按钮重新发起连接
    }

    private fun closeSocketsLocked() {
        // 关闭输入流会连带关闭 socket, 这里全部关一遍保证幂等
        closeQuietly(videoInput)
        closeQuietly(controlInput)
        closeQuietly(controlOutput)
        closeQuietly(videoSocket)
        closeQuietly(controlSocket)
        videoInput = null
        controlInput = null
        controlOutput = null
        videoSocket = null
        controlSocket = null
    }

    private fun closeQuietly(closeable: Closeable?) {
        try {
            closeable?.close()
        } catch (_: IOException) {
        }
    }

    /**
     * 定长读取器: 内部以 16384 字节块读取 TCP 流, 对外提供 readExact 语义。
     * TCP 是字节流, 单次 read() 可能返回任意长度, 帧解析必须补齐到定长。
     */
    private class ExactReader(private val input: InputStream) {
        private val chunk = ByteArray(BUFFER_SIZE) // 关键: 16384, 不要用 512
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
            if (n < 0) throw EOFException("TCP 输入流结束")
            pos = 0
            end = n
        }
    }
}
