package com.usbsecondscreen.decoder

import android.media.MediaCodec
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.view.Surface
import com.usbsecondscreen.usb.FrameFlag
import java.io.IOException
import java.util.ArrayDeque
import java.util.concurrent.atomic.AtomicInteger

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

        /** 输入队列深度上限: ≤ 2 帧 (丢旧帧追新帧) */
        private const val MAX_PENDING_FRAMES = 2

        /** dequeueInputBuffer / dequeueOutputBuffer 超时 (us) */
        private const val DEQUEUE_TIMEOUT_US = 10_000L

        /** MediaFormat KEY_MAX_INPUT_SIZE: 单帧输入上限, 覆盖 4K 关键帧 */
        private const val MAX_INPUT_SIZE = 4 * 1024 * 1024

        /** 等待新帧的轮询间隔 (ms) */
        private const val FRAME_WAIT_MS = 20L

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

    /** 待解码帧 (输入队列元素) */
    private class FrameData(val pts: Long, val flags: Int, val data: ByteArray)

    private val lock = Object()
    private val pendingFrames = ArrayDeque<FrameData>()
    private val droppedFrames = AtomicInteger(0)

    @Volatile private var running = false
    private val drainedCount = java.util.concurrent.atomic.AtomicLong(0)
    private val fedCount = java.util.concurrent.atomic.AtomicLong(0)
    @Volatile private var codec: MediaCodec? = null
    @Volatile private var currentMime: String? = null
    private var decodeThread: Thread? = null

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
        // KEY_ROTATION: 让输出画面按平板物理方向转正 (API 23+)。
        // Surface 模式下系统会自动应用该旋转, 解决"横拿显示竖页面"的方向翻转。
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M && rotationDegrees != 0) {
            format.setInteger(MediaFormat.KEY_ROTATION, rotationDegrees)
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
     * 输入队列 ≤ 2 帧; 满时丢弃最旧帧、保留最新帧 (丢旧追新)。
     * flags 使用 [FrameFlag] 位: KEY_FRAME / CONFIG_FRAME / END_OF_STREAM。
     */
    fun feedFrame(pts: Long, flags: Int, data: ByteArray) {
        if (!running) {
            if (fedCount.get() < 4) android.util.Log.d("USS-Dec", "feedFrame 丢弃: running=false")
            return
        }
        if (fedCount.getAndIncrement() < 4 || fedCount.get() % 60L == 0L) {
            android.util.Log.d("USS-Dec", "feedFrame #${fedCount.get()} size=${data.size} flags=$flags")
        }
        var lostKeyFrame = false
        synchronized(lock) {
            if (pendingFrames.size >= MAX_PENDING_FRAMES) {
                val dropped = pendingFrames.removeFirst() // 丢旧帧
                droppedFrames.incrementAndGet()
                if (dropped.flags and FrameFlag.KEY_FRAME != 0) lostKeyFrame = true
            }
            pendingFrames.addLast(FrameData(pts, flags, data))
            lock.notifyAll()
        }
        if (lostKeyFrame) listener.onKeyFrameLost()
    }

    /** 清空积压帧并 flush 解码器 (分辨率/码流切换时使用) */
    fun flush() {
        synchronized(lock) { pendingFrames.clear() }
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
