package com.usbsecondscreen.decoder

import android.media.MediaCodec
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.view.Surface
import com.usbsecondscreen.usb.FrameFlag
import com.usbsecondscreen.usb.ProtocolCodec
import java.io.IOException
import java.util.ArrayDeque
import java.util.concurrent.atomic.AtomicInteger
import kotlin.math.roundToInt

/**
 * MediaCodec 硬件视频解码器 (低延迟)。
 *
 * 数据流: AoaConnection.onVideoFrame → feedFrame() → 输入队列 (≤2 帧, 丢旧追新)
 *        → 解码线程 dequeueInputBuffer/queueInputBuffer → dequeueOutputBuffer
 *        → releaseOutputBuffer(render=true) 渲染到 Surface。
 *
 * 低延迟配置 (uss_protocol.h: 目标延迟 < 30ms):
 *  - MediaFormat.KEY_PRIORITY = 0      (实时优先, API 29+)
 *  - MediaFormat.KEY_LOW_LATENCY = 1   (API 30+)
 *  - 输入队列深度 ≤ 2 帧, 拥塞时丢旧帧追新帧, 保证画面贴最新。
 *
 * 解码器探测与降级: 优先 H.265 ("video/hevc"), 无可用解码器时降级 H.264 ("video/avc"),
 * 实际使用的格式经 [activeMime] 上报 (可配合 HandshakeResponse.supportsH265/supportsAV1)。
 *
 * 线程模型: MediaCodec 实例只被解码线程操作; feedFrame/stop 等通过锁与状态位协作,
 * Listener 回调发生在解码线程。
 */
class VideoDecoder(private val listener: Listener) {

    /** 解码器回调 (解码线程上触发, 切主线程请调用方自行 post) */
    interface Listener {
        /** 一帧已渲染到 Surface (releaseOutputBuffer(render=true) 之后) */
        fun onFrameRendered(ptsUs: Long) {}

        /** 解码器异常 (创建/配置/运行失败) */
        fun onDecoderError(error: Exception) {}

        /**
         * 丢弃了一帧关键帧 (输入队列溢出/输入缓冲不可用)。
         * 建议上层发 REQUEST_IDR 控制消息向 PC 请求关键帧 (ProtocolCodec.encodeRequestIdr)。
         */
        fun onKeyFrameLost() {}
    }

    companion object {
        const val MIMETYPE_HEVC = "video/hevc"
        const val MIMETYPE_AVC = "video/avc"

        /**
         * 输入队列深度上限。
         *
         * 【为什么不能是 2】
         * H.265 的 P 帧强依赖前一帧, 丢任何一个 P 帧都会让整条参考链断裂,
         * 表现为大色块 / 绿紫马赛克 / 撕裂 / 残影 (四种同时出现)。
         * 原值 2 意味着"接收速度只要瞬时超过渲染速度就丢帧":
         * 实测 2560x1440 下 PC 端峰值 74.6fps, 解码渲染 64fps,
         * 差额全部溢出 —— 28 秒内丢掉 806 帧 (33%), 画面持续花屏。
         *
         * 队列的作用是**吸收发送端与解码端的速率抖动**, 而不是追求最低延迟。
         * 放到 8 帧 (约 133ms) 足以吸收常见的突发, 同时对交互延迟影响很小
         * (鼠标指针走视频帧头, 但指针坐标是每帧独立的值, 不依赖历史帧)。
         *
         * 注意: 队列再深也只能吸收抖动, 无法解决"发送持续快于渲染"。
         * 根本对策是发送端限速 (见 PC 端 session.cpp 的帧率控制)。
         */
        private const val MAX_PENDING_FRAMES = 8

        /**
         * dequeueInputBuffer / dequeueOutputBuffer 超时 (us)
         *
         * 【关键】原值 10_000us (10ms) 在 decodeLoop 里被**串行调用两次**
         * (queueInput 一次 + drainOutput 一次), 每次循环固定吃掉 20ms。
         * 实测解码吞吐因此只有 38.5fps (27ms/帧), 低于网络接收的 44.3fps,
         * 导致输入队列 (MAX_PENDING_FRAMES=2) 溢出、P 帧被丢;
         * H.265 的 P 帧依赖前一帧, 丢一个就令整条参考链断裂,
         * 表现为大色块/绿紫马赛克/撕裂/残影 (四种症状同时出现)。
         *
         * 降到 2ms 后每次循环固定开销 4ms, 解码能力可达 60fps 以上,
         * 队列不再溢出, 不再丢 P 帧。
         */
        private const val DEQUEUE_TIMEOUT_US = 2_000L

        /**
         * MediaFormat KEY_MAX_INPUT_SIZE: 单帧输入上限。
         * A4: 与解复用上限 ProtocolCodec.MAX_VIDEO_PAYLOAD 同源 (8MB)。
         * 原值 4MB 会造成"解复用可交付 (≤8MB) 却因容量不足被解码器丢弃"的暗区,
         * 高码率/4K IDR 突发时触发"丢关键帧 → 请求 IDR → 再丢"循环。
         */
        private const val MAX_INPUT_SIZE = ProtocolCodec.MAX_VIDEO_PAYLOAD

        /** 等待新帧的轮询间隔 (ms) */
        private const val FRAME_WAIT_MS = 20L

        /** A6 渲染延迟滑动窗口样本数 (约 5s @60fps) */
        private const val RENDER_DELAY_SAMPLES = 300

        /**
         * 解码器探测: 系统是否存在指定 MIME 的解码器
         * (HandshakeResponse.supportsH265 / supportsAV1 可直接用它上报)。
         */
        fun isDecoderSupported(mime: String): Boolean {
            val list = MediaCodecList(MediaCodecList.REGULAR_CODECS)
            return list.codecInfos.any { info ->
                !info.isEncoder &&
                    info.supportedTypes.any { it.equals(mime, ignoreCase = true) }
            }
        }
    }

    /** 待解码帧 (输入队列元素); arrivalUs 为 A6 延迟标定的到达时刻 (System.nanoTime us) */
    private class FrameData(val pts: Long, val flags: Int, val data: ByteArray,
                            val arrivalUs: Long)

    private val lock = Object()
    private val pendingFrames = ArrayDeque<FrameData>()
    private val droppedFrames = AtomicInteger(0)

    @Volatile private var running = false
    private val drainedCount = java.util.concurrent.atomic.AtomicLong(0)
    private val fedCount = java.util.concurrent.atomic.AtomicLong(0)
    @Volatile private var codec: MediaCodec? = null
    @Volatile private var currentMime: String? = null
    private var decodeThread: Thread? = null

    // ---- A6 延迟标定: 「帧到达 → 渲染完成」延迟统计 ----
    // pts → 到达时刻 的映射有界 (异常错位时整表清空, pts 单调递增不会碰撞);
    // 渲染延迟取最近 RENDER_DELAY_SAMPLES 帧的滑动窗口求 P50/P95。
    private val statsLock = Any()
    private val arrivalByPts = HashMap<Long, Long>(64)
    private val renderDelaysUs = ArrayDeque<Long>()

    /** 实际使用的编码格式 (经降级探测后), 未启动时为 null */
    val activeMime: String? get() = currentMime

    /** 累计丢帧数 (输入队列溢出或输入缓冲不可用) */
    val droppedFrameCount: Int get() = droppedFrames.get()

    fun isRunning(): Boolean = running

    /**
     * 启动解码器。幂等且自愈:
     * 入口无条件释放残留 codec 并收编旧解码线程 (无论 running 状态),
     * 杜绝旧 codec 占用 Surface BufferQueue producer 导致"解码正常但黑屏"。
     *
     * @param width  视频宽 (来自 CONFIG_VIDEO / HANDSHAKE_REQUEST)
     * @param height 视频高
     * @param preferredMime 首选编码格式 (如 MIMETYPE_HEVC), 探测失败自动降级 H.264
     * @param surface 渲染目标 Surface
     * @return true = 启动成功; false = 无可用解码器或配置失败 (onDecoderError 已回调)
     */
    @Synchronized
    fun start(width: Int, height: Int, preferredMime: String, surface: Surface,
              rotationDegrees: Int = 0): Boolean {
        // 自愈: 无条件释放残留 codec (异常退出/EOS 退出可能未释放)
        shutdownForRestart()
        if (width <= 0 || height <= 0) {
            listener.onDecoderError(IllegalArgumentException("非法视频尺寸: ${width}x${height}"))
            return false
        }

        // ---- 解码器探测与降级: H.265 → H.264 (H.264 兼容性最好, 兜底) ----
        val candidates = mutableListOf(preferredMime)
        if (preferredMime != MIMETYPE_AVC) candidates.add(MIMETYPE_AVC)
        var decoder: MediaCodec? = null
        var usedMime: String? = null
        for (mime in candidates) {
            try {
                // 无该格式解码器时抛 IOException
                decoder = MediaCodec.createDecoderByType(mime)
                usedMime = mime
                break
            } catch (_: IOException) {
                // 尝试下一候选
            }
        }
        val created = decoder
        if (created == null || usedMime == null) {
            listener.onDecoderError(IOException("无可用视频解码器: $candidates"))
            return false
        }

        // ---- MediaFormat 低延迟配置 ----
        val format = MediaFormat.createVideoFormat(usedMime, width, height)
        format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, MAX_INPUT_SIZE)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            // KEY_PRIORITY: 0 = 实时优先 (低延迟), API 29+
            format.setInteger(MediaFormat.KEY_PRIORITY, 0)
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            // KEY_LOW_LATENCY: API 30+
            format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
        }
        // 不设 KEY_ROTATION。
        // 为什么: 虚拟屏已固定为横屏 (2560x1440 orient=0), 编码内容本身就是正立的,
        // 解码输出再叠加旋转会导致画面 180° 颠倒 (实测)。
        // 早前用 KEY_ROTATION=display.rotation 补偿"虚拟屏被转成竖屏"的问题,
        // 现在虚拟屏已是横屏, 该补偿反而成为错误来源; 而且 display.rotation 会随
        // 设备晃动抖动 (270→0→270→180→270), 触发解码器反复重建。
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M && rotationDegrees != 0) {
            // 保留参数以兼容调用方, 但不再写入 MediaFormat
        }

        try {
            // configure(format, surface, null, 0): 输出直接渲染到 Surface
            created.configure(format, surface, null, 0)
            created.start()
        } catch (e: Exception) {
            created.release()
            listener.onDecoderError(e)
            return false
        }

        codec = created
        currentMime = usedMime
        running = true
        decodeThread = Thread(::decodeLoop, "uss-decode").apply {
            isDaemon = true
            start()
        }
        return true
    }

    /**
     * 送入一帧编码数据 (Annex-B NAL), 非阻塞。
     * 输入队列 ≤ 8 帧; 满时丢弃最旧帧、保留最新帧 (丢旧追新)。
     * flags 使用 [FrameFlag] 位: KEY_FRAME / CONFIG_FRAME / END_OF_STREAM。
     * @param arrivalUs A6 延迟标定: 帧到达 Android 的时刻 (System.nanoTime()/1000),
     *                  由调用方在 I/O 线程尽早取值
     */
    fun feedFrame(pts: Long, flags: Int, data: ByteArray, arrivalUs: Long) {
        if (!running) {
            if (fedCount.get() < 4) android.util.Log.d("USS-Dec", "feedFrame 丢弃: running=false")
            return
        }
        if (fedCount.getAndIncrement() < 4 || fedCount.get() % 60L == 0L) {
            android.util.Log.d("USS-Dec", "feedFrame #${fedCount.get()} size=${data.size} flags=$flags")
        }
        // 码流完整性诊断已移除 (每帧扫描整个码流有实际 CPU 开销, 且已排查完毕)
        var lostKeyFrame = false
        synchronized(lock) {
            if (pendingFrames.size >= MAX_PENDING_FRAMES) {
                val dropped = pendingFrames.removeFirst() // 丢旧帧
                droppedFrames.incrementAndGet()
                if (dropped.flags and FrameFlag.KEY_FRAME != 0) lostKeyFrame = true
            }
            pendingFrames.addLast(FrameData(pts, flags, data, arrivalUs))
            lock.notifyAll()
        }
        synchronized(statsLock) {
            if (arrivalByPts.size >= 64) arrivalByPts.clear()
            arrivalByPts[pts] = arrivalUs
        }
        if (lostKeyFrame) listener.onKeyFrameLost()
    }

    // ==================== A6 延迟标定 ====================

    /** 渲染完成时计算「到达 → 渲染」延迟并进滑窗 (按 pts 关联到达时刻) */
    private fun recordRenderDelay(pts: Long) {
        val nowUs = System.nanoTime() / 1000
        synchronized(statsLock) {
            val arrival = arrivalByPts.remove(pts) ?: return
            val delay = (nowUs - arrival).coerceAtLeast(0L)
            renderDelaysUs.addLast(delay)
            if (renderDelaysUs.size > RENDER_DELAY_SAMPLES) {
                renderDelaysUs.removeFirst()
            }
        }
    }

    /** 最近窗口内渲染延迟 P50 (us); 无样本返回 0 */
    fun renderDelayP50Us(): Int = renderDelayPercentile(0.5)

    /** 最近窗口内渲染延迟 P95 (us); 无样本返回 0 */
    fun renderDelayP95Us(): Int = renderDelayPercentile(0.95)

    private fun renderDelayPercentile(fraction: Double): Int = synchronized(statsLock) {
        if (renderDelaysUs.isEmpty()) return 0
        // java.util.ArrayDeque 无 toLongArray(), 手写拷贝后排序取分位数
        val sorted = LongArray(renderDelaysUs.size)
        var i = 0
        for (v in renderDelaysUs) {
            sorted[i++] = v
        }
        sorted.sort()
        val idx = (fraction * (sorted.size - 1)).roundToInt()
        sorted[idx].toInt()
    }

    /** 当前解码输入队列深度 (帧) */
    fun pendingFrameCount(): Int = synchronized(lock) { pendingFrames.size }

    /** 清空 A6 统计状态 (解码器重建/flush 时调用, 避免跨会话混入陈旧样本) */
    private fun resetDelayStats() {
        synchronized(statsLock) {
            arrivalByPts.clear()
            renderDelaysUs.clear()
        }
    }

    // ==================== 码流完整性诊断 (临时, 定位花屏) ====================
    // 只读检查, 不改数据, 不影响解码。发现异常时打出原始字节前缀。
    //
    // 要区分的三类:
    //   A. 码流结构性损坏 (无起始码 / NAL 类型非法 / 长度与 NAL 不符)
    //   B. 码流合法但缺关键参数集 (IDR 前没有 VPS/SPS/PPS) -> 参考链断裂
    //   C. 码流完全正常 -> 问题在解码器/Surface/渲染

    private val diagFrames = java.util.concurrent.atomic.AtomicLong(0)
    private val diagNoStartCode = java.util.concurrent.atomic.AtomicLong(0)
    private val diagBadNalType = java.util.concurrent.atomic.AtomicLong(0)
    private val diagTruncated = java.util.concurrent.atomic.AtomicLong(0)
    private val diagIdrWithoutVps = java.util.concurrent.atomic.AtomicLong(0)
    private var diagSawVpsSpsPps = false
    private var diagVpsCount = 0L
    private var diagSpsCount = 0L
    private var diagPpsCount = 0L
    private var diagIdrCount = 0L
    private val diagInputNoBuffer = java.util.concurrent.atomic.AtomicLong(0)

    private fun checkStreamDiag(pts: Long, flags: Int, data: ByteArray) {
        val n = diagFrames.incrementAndGet()

        // 每帧都必须扫描并更新累计计数 (不能被采样逻辑跳过, 否则统计数据失真)
        var hasVps = false
        var hasSps = false
        var hasPps = false
        var hasIdr = false
        var badNal = 0
        if (data.size >= 5) {
            var i = 0
            while (i < data.size - 3) {
                if (data[i] == 0.toByte() && data[i + 1] == 0.toByte() &&
                    data[i + 2] == 1.toByte()) {
                    if (i + 3 < data.size) {
                        val t = (data[i + 3].toInt() shr 1) and 0x3F
                        when (t) {
                            32 -> hasVps = true
                            33 -> hasSps = true
                            34 -> hasPps = true
                            19, 20 -> hasIdr = true      // IDR_W_RADL / IDR_N_LP
                        }
                        if (t < 0 || t > 40) badNal++
                    }
                    i += 3
                } else {
                    i++
                }
            }
        }
        if (hasVps) diagVpsCount++
        if (hasSps) diagSpsCount++
        if (hasPps) diagPpsCount++
        if (hasIdr) diagIdrCount++
        if (hasVps && hasSps && hasPps) diagSawVpsSpsPps = true
        if (badNal > 0) diagBadNalType.incrementAndGet()

        // ---- 以下只决定是否打印 ----
        val isFirst4 = n <= 6
        val periodic = n % 120L == 0L
        if (!isFirst4 && !periodic) return

        val hex = buildString {
            val lim = minOf(data.size, 24)
            for (i in 0 until lim) {
                append(String.format("%02X", data[i]))
                if (i != lim - 1) append(' ')
            }
        }

        if (data.size < 5) {
            diagTruncated.incrementAndGet()
            android.util.Log.w("USS-Stream",
                "#$n 帧过短 size=${data.size} flags=$flags 头部=[$hex]")
            return
        }

        // Annex-B 起始码: 00 00 00 01 或 00 00 01
        val okay = (data[0] == 0.toByte() && data[1] == 0.toByte() &&
                    ((data[2] == 1.toByte()) ||
                     (data[2] == 0.toByte() && data[3] == 1.toByte())))
        if (!okay) {
            diagNoStartCode.incrementAndGet()
            android.util.Log.w("USS-Stream",
                "#$n 无 Annex-B 起始码 size=${data.size} flags=$flags 头部=[$hex]")
            return
        }

        // 有关键帧但从未见过参数集 -> 参考链必然断裂
        if ((hasIdr || (flags and FrameFlag.KEY_FRAME != 0)) && !diagSawVpsSpsPps) {
            diagIdrWithoutVps.incrementAndGet()
            android.util.Log.w("USS-Stream",
                "#$n IDR 之前未收到 VPS/SPS/PPS! flags=$flags 头部=[$hex]")
        }

        android.util.Log.d("USS-Stream",
            "#$n size=${data.size} flags=$flags " +
            "本帧[VPS=${if (hasVps) 1 else 0} SPS=${if (hasSps) 1 else 0} " +
            "PPS=${if (hasPps) 1 else 0} IDR=${if (hasIdr) 1 else 0}] " +
            "累计[VPS=$diagVpsCount SPS=$diagSpsCount PPS=$diagPpsCount IDR=$diagIdrCount] " +
            "异常[无起始码=${diagNoStartCode.get()} 非法NAL=${diagBadNalType.get()} " +
            "过短=${diagTruncated.get()} IDR无参数集=${diagIdrWithoutVps.get()}]")
    }

    /** 清空积压帧并 flush 解码器 (分辨率/码流切换时使用) */
    fun flush() {
        synchronized(lock) { pendingFrames.clear() }
        resetDelayStats()   // A6: 被丢弃的帧不再参与延迟统计
        try {
            codec?.flush()
        } catch (_: IllegalStateException) {
            // 未 start 或已释放, 忽略
        }
    }

    /** 停止并释放解码器 (幂等) */
    @Synchronized
    fun stop() {
        shutdownForRestart()
    }

    /**
     * 停止解码: 置停止标志 → 清积压帧 → 等解码线程退出 (其退出路径会自行释放 codec)
     * → 幂等兜底释放。仅供 start()/stop() 调用, 不可在解码线程上调用 (join 会空等)。
     */
    private fun shutdownForRestart() {
        running = false
        synchronized(lock) {
            lock.notifyAll()
            pendingFrames.clear()
        }
        resetDelayStats()   // A6: 重建后从零开始统计, 避免跨会话陈旧样本
        try {
            decodeThread?.join(1000)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        decodeThread = null
        stopInternal()
    }

    /**
     * 释放 codec 资源 (幂等, 全部异常吞掉)。
     * 修复 codec 泄漏: decodeLoop 异常/EOS 退出后必须释放 codec, 否则残留实例
     * 以活连接占住 Surface 的 BufferQueue producer, 新解码器渲染黑屏。
     */
    private fun stopInternal() {
        running = false
        val decoder = codec ?: return
        codec = null
        currentMime = null
        try {
            decoder.stop()
        } catch (_: Exception) {
            // 未 start / 已 stop 等状态机异常, 忽略
        }
        try {
            decoder.release()
        } catch (_: Exception) {
            // 已 release 时忽略
        }
    }

    // ==================== 解码线程 ====================

    private fun decodeLoop() {
        val decoder = codec ?: return
        val bufferInfo = MediaCodec.BufferInfo()
        try {
            while (running) {
                val frame = takeFrame()
                if (frame != null) {
                    queueInput(decoder, frame)
                }
                drainOutput(decoder, bufferInfo)
            }
            // 正常退出 (EOS 或 stop()): 释放解码器 (与 stop() 的释放幂等叠加)
            stopInternal()
        } catch (e: InterruptedException) {
            Thread.currentThread().interrupt()
            stopInternal()
        } catch (e: Exception) {
            // 异常退出: 必须释放解码器, 不能只置 running=false (否则残留实例占住 Surface producer)
            stopInternal()
            listener.onDecoderError(e)
        }
    }

    /** 取一帧待解码数据; 队列空时短暂等待, 返回 null 表示本轮无输入 (仍需排空输出) */
    private fun takeFrame(): FrameData? {
        synchronized(lock) {
            if (pendingFrames.isEmpty()) {
                lock.wait(FRAME_WAIT_MS) // 允许抛出 InterruptedException, 由 decodeLoop 处理
            }
            return if (pendingFrames.isEmpty()) null else pendingFrames.removeFirst()
        }
    }

    /** 送入解码器输入缓冲 */
    private fun queueInput(decoder: MediaCodec, frame: FrameData) {
        val index = decoder.dequeueInputBuffer(DEQUEUE_TIMEOUT_US)
        if (index < 0) {
            // 输入缓冲暂不可用: 按"丢旧追新"策略直接丢弃本帧
            dropFrame(decoder, frame)
            return
        }
        val buffer = decoder.getInputBuffer(index)
        if (buffer == null || frame.data.size > buffer.capacity()) {
            // 超出输入缓冲容量的帧无法提交, 丢弃 (避免非法 queueInputBuffer)
            dropFrame(decoder, frame)
            return
        }
        buffer.clear()
        buffer.put(frame.data)

        var outFlags = 0
        if (frame.flags and FrameFlag.CONFIG_FRAME != 0) {
            outFlags = outFlags or MediaCodec.BUFFER_FLAG_CODEC_CONFIG // SPS/PPS/VPS 配置包
        }
        if (frame.flags and FrameFlag.KEY_FRAME != 0) {
            outFlags = outFlags or MediaCodec.BUFFER_FLAG_KEY_FRAME
        }
        if (frame.flags and FrameFlag.END_OF_STREAM != 0) {
            outFlags = outFlags or MediaCodec.BUFFER_FLAG_END_OF_STREAM
        }
        decoder.queueInputBuffer(index, 0, frame.data.size, frame.pts, outFlags)
    }

    /** 丢帧善后: 若丢的是关键帧, 请求编码器补同步帧并通知上层 (可发 REQUEST_IDR) */
    private fun dropFrame(decoder: MediaCodec, frame: FrameData) {
        droppedFrames.incrementAndGet()
        // 诊断: 区分「输入队列满丢帧」与「输入缓冲不可用丢帧」
        diagInputNoBuffer.incrementAndGet()
        if (frame.flags and FrameFlag.KEY_FRAME != 0) {
            try {
                val params = Bundle()
                params.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0)
                decoder.setParameters(params) // 解码线程内调用
            } catch (_: IllegalStateException) {
                // 解码器状态异常时忽略
            }
            listener.onKeyFrameLost()
        }
    }

    /**
     * 定期输出丢帧统计 (诊断用)。
     * 花屏的四个表现全部来自「P 帧被丢弃 -> 参考链断裂」, 因此必须量化
     * 「收到多少帧 / 送去解码多少帧 / 丢了多少帧 / 排队溢出多少帧」。
     */
    fun logDropStats() {
        android.util.Log.d("USS-Stats",
            "收到=${diagFrames.get()} 渲染=${drainedCount.get()} " +
            "输入缓冲不可用丢帧=${diagInputNoBuffer.get()} " +
            "队列溢出丢帧=${droppedFrames.get() - diagInputNoBuffer.get()} " +
            "队列当前=${pendingFrames.size} " +
            "码流异常[无起始码=${diagNoStartCode.get()} 非法NAL=${diagBadNalType.get()} " +
            "过短=${diagTruncated.get()} IDR无参数集=${diagIdrWithoutVps.get()}]")
    }

    /** 排空解码器输出, 渲染到 Surface */
    private fun drainOutput(decoder: MediaCodec, info: MediaCodec.BufferInfo) {
        while (running) {
            val index = decoder.dequeueOutputBuffer(info, DEQUEUE_TIMEOUT_US)
            if (index >= 0) {
                // 诊断: 确认输出帧真的被取出并渲染
                if (drainedCount.getAndIncrement() < 4 || drainedCount.get() % 60L == 0L) {
                    android.util.Log.d("USS-Dec", "输出帧 #${drainedCount.get()} idx=$index size=${info.size} flags=${info.flags} pts=${info.presentationTimeUs}")
                }
                // Surface 输出模式: 解码帧直接进 Surface, info.size 恒为 0。
                // 必须始终 render=true 才能显示; 若用 info.size>0 判断会导致全部丢帧。
                val render = true
                // 输出渲染到 Surface, 不需要访问输出 ByteBuffer
                decoder.releaseOutputBuffer(index, render)
                if (render) {
                    // A6: 先记延迟样本再回调 (此刻渲染已提交到 Surface)
                    recordRenderDelay(info.presentationTimeUs)
                    listener.onFrameRendered(info.presentationTimeUs)
                }
                if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) {
                    running = false // 流结束
                }
            } else if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                // 输出格式已确定, 继续排空 (decoder.outputFormat 可读取实际参数)
            } else {
                // INFO_TRY_AGAIN_LATER 或其他: 暂无更多输出
                break
            }
        }
    }
}
