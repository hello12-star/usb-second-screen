package com.usbsecondscreen.service

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Binder
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.view.Surface
import android.view.SurfaceHolder
import android.view.View
import android.view.Window
import android.view.WindowManager
import com.usbsecondscreen.R
import com.usbsecondscreen.decoder.VideoDecoder
import com.usbsecondscreen.display.CursorOverlayView
import com.usbsecondscreen.display.VideoSurfaceView
import com.usbsecondscreen.input.TouchCollector
import com.usbsecondscreen.usb.AdbConnection
import com.usbsecondscreen.usb.CtrlMsgType
import com.usbsecondscreen.usb.CursorPos
import com.usbsecondscreen.usb.HandshakeRequest
import com.usbsecondscreen.usb.HandshakeResponse
import com.usbsecondscreen.usb.Heartbeat
import com.usbsecondscreen.usb.OrientationChange
import com.usbsecondscreen.usb.ProtocolCodec
import com.usbsecondscreen.usb.VideoStats
import com.usbsecondscreen.usb.VideoCodec

/** 设置面板展示用的流参数快照 */
data class StreamInfo(
    val targetBitrateBps: Int,
    val currentBitrateBps: Int,
    val fps: Int,
    val summary: String
) {
    /** 实测渲染帧率 (角标用): -1 = 尚无数据 */
    val measuredFps: Int get() = measuredFpsRef

    companion object {
        // 由 ScreenService 的帧率统计回调更新 (Volatile 语义由 @Volatile 字段保证)
        @Volatile
        @JvmField
        internal var measuredFpsRef: Int = -1
    }
}

/**
 * USB Second Screen - 前台服务 (foregroundServiceType=connectedDevice)。
 *
 * 职责:
 *  1. 常驻通知: 暂停 / 恢复 / 断开三个动作按钮;
 *  2. 连接管理: ADB 隧道 TCP 连接 (AdbConnection, 连接 127.0.0.1:27183 / 27184);
 *  3. 解码线程: VideoDecoder 内部线程 "uss-decode" (MediaCodec 硬解 → Surface 渲染);
 *  4. 输入线程: TouchCollector 独立发送线程 "uss-input" (触摸回传不阻塞 UI);
 *  5. FLAG_KEEP_SCREEN_ON: 投屏期间保持屏幕常亮 (WakeLock + 窗口标志双保险);
 *  6. 协议会话: 握手响应 / 心跳 / 旋转通知 / 请求关键帧。
 *
 * 传输架构 (Windows 监听 + adb reverse 自平板回环转发, 全程只走 USB 线):
 *  Windows 127.0.0.1:27183 (视频) / 27184 (控制) ← adb reverse ← 平板 127.0.0.1:27183 / 27184
 *
 * 数据流:
 *  Windows → adb reverse → AdbConnection 视频读线程 → onVideoFrame → VideoDecoder "uss-decode" → SurfaceView
 *  MotionEvent → TouchCollector "uss-input" → AdbConnection 控制写线程 → adb reverse → Windows
 *
 * 本文件分段索引 (按 `// ==== 段名 ====` 搜索定位):
 *   生命周期 / 供 MainActivity 调用 / ADB 连接回调 / 协议处理 / 解码器管理 /
 *   解码器兼容报错 / 暂停恢复 / 心跳 / VIDEO_STATS 周期上报 / 前台通知 /
 *   常亮与唤醒锁 / 状态上报
 */

class ScreenService : Service() {

    /** 服务状态 (供 MainActivity 展示连接状态) */
    enum class State { IDLE, CONNECTING, CONNECTED, STREAMING, PAUSED, DISCONNECTED }

    /** 状态变化回调 (主线程) */
    interface StateListener {
        fun onStateChanged(state: State, message: String)
    }

    /** 服务绑定器: MainActivity 通过它传递 SurfaceView / 触摸事件 */
    inner class LocalBinder : Binder() {
        val service: ScreenService get() = this@ScreenService
    }

    private val binder = LocalBinder()
    private val mainHandler = Handler(Looper.getMainLooper())

    private lateinit var adb: AdbConnection
    private lateinit var decoder: VideoDecoder
    private lateinit var touchCollector: TouchCollector

    private var wakeLock: PowerManager.WakeLock? = null

    /** 连接线程: AdbConnection.connect() 会阻塞至多数秒, 不能占用主线程 */
    private var connectThread: Thread? = null

    /** 状态回调 (MainActivity 注册/注销) */
    var stateListener: StateListener? = null

    /** 当前状态 */
    @Volatile
    var state: State = State.IDLE
        private set

    /** 暂停标志: 通知"暂停"后丢弃视频帧, 保留连接 */
    @Volatile
    private var paused = false

    /** 当前渲染目标 */
    @Volatile
    private var surface: Surface? = null

    /**
     * 当前绑定 Surface 的 System.identityHashCode (0=未绑定)。
     * holder.surface 每次返回同一个 Java 对象, 单靠引用比较无法发现
     * 销毁重建; 结合销毁事件归零, 强制下次重绑新 producer。
     */
    @Volatile
    private var surfaceIdentity = 0

    /**
     * 解码器生命周期锁: 串行化 I/O 线程 (握手/视频配置) 与主线程 (Surface 回调)
     * 对 decoder.stop()/start() 及 surface 字段的并发访问 (可重入)。
     */
    private val decoderLock = Object()

    /** 当前显示视图 (用于获取宽高/旋转) */
    private var displayView: VideoSurfaceView? = null

    /** 鼠标指针叠加层 (由 CURSOR_POS 消息驱动) */
    private var cursorOverlay: CursorOverlayView? = null

    /** 实时帧率角标 (v0.4, 由 MainActivity 绑定; 解码线程回调驱动) */
    private var fpsOverlay: com.usbsecondscreen.display.FpsOverlayView? = null

    /** 偏好存储 (角标开关等) */
    private val prefs by lazy {
        getSharedPreferences(PREF_NAME, Context.MODE_PRIVATE)
    }

    /** Windows 下发的视频配置 (CONFIG_VIDEO / HANDSHAKE_REQUEST) */
    @Volatile
    private var videoWidth = 0

    @Volatile
    private var videoHeight = 0

    // v0.4.3 阶段三: 解码器兼容性状态 (decoderLock 保护; connect() 时重置)
    //
    // codecFallbackRequested 语义: 「本会话已锁定 H.264 解码, 不再需要/允许再发
    // CODEC_FALLBACK」。两处写入均为该语义:
    //   1. 发送降级请求时 (onDecoderError 静默降级检测)
    //   2. CONFIG_VIDEO 下发 H.264 时 (PC 已切换, 无需再请求)
    // 只发一次防循环: 若 PC 端 H.264 编码器重建后仍下发 HEVC (异常情形),
    // 解码失败走 codecFallbackFatal 分支而非无限重发请求。
    @Volatile
    private var codecFallbackRequested = false

    // 降级后仍失败 (或无解码器) → 已弹「暂未兼容」Dialog, 只弹一次
    @Volatile
    private var codecFallbackFatal = false

    // 兼容报错弹出时无前台 Activity 的暂存 (attachDisplay 时补弹, 审查修复)
    @Volatile
    private var pendingCompatReason: String? = null

    @Volatile
    private var pendingCompatDiagnostics: String? = null

    // v0.4.1: 笔记本主屏分辨率 (letterbox 基准比例来源; 0 = 旧 PC 未提供, 降级用视频比例)
    @Volatile
    private var primaryWidth = 0

    @Volatile
    private var primaryHeight = 0

    @Volatile
    private var videoCodec: Int = VideoCodec.H265.code

    @Volatile
    private var videoFps: Int = 60

    @Volatile
    private var videoBitrateBps: Int = 40_000_000

    /**
     * 用户设定的目标码率 (bps): 来源只有握手 maxBitrate 与设置面板的请求值。
     * PC 端自适应下调后不会改它, 因此与 videoBitrateBps (当前生效值) 可能不同。
     */
    @Volatile
    private var targetBitrateBps: Int = 40_000_000

    // ==================== 生命周期 ====================

    override fun onCreate() {
        super.onCreate()

        // 视频解码器: 内部解码线程 "uss-decode" (MediaCodec 硬解)
        decoder = VideoDecoder(decoderListener)
        // ADB 隧道连接: 视频读线程 "uss-adb-video-read"、
        // 控制读线程 "uss-adb-cmd-read"、控制写线程 "uss-adb-cmd-write"
        // (分别连接 127.0.0.1:27183 与 127.0.0.1:27184)
        adb = AdbConnection(adbListener)
        // 触摸采集: 独立发送线程 "uss-input" (输入线程)
        touchCollector = TouchCollector { frame -> adb.sendFrame(frame) }

        createNotificationChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        // 前台服务 (connectedDevice 类型): Android 14+ 要求声明 foregroundServiceType
        startForegroundCompat()

        when (intent?.action) {
            ACTION_CONNECT -> connect()
            ACTION_PAUSE -> setPaused(true)
            ACTION_RESUME -> setPaused(false)
            ACTION_DISCONNECT -> {
                // 通知 Windows 后断开并停止服务。
                // close(flush=true) (A5): 限时等待写线程把 DISCONNECT 帧发出
                // 再关 socket, 避免"入队即关闭"导致离场帧丢失、对端只能靠 EOF 感知。
                adb.sendFrame(ProtocolCodec.encodeDisconnect())
                adb.close(flush = true)
                stopSelf()
            }
        }
        // 常驻服务: 被杀后重建 (重连由"启动副屏"按钮或 Activity 重新触发)
        return START_STICKY
    }

    override fun onBind(intent: Intent?): IBinder = binder

    override fun onDestroy() {
        // 释放全部资源: 解码器 / ADB 连接 / 输入线程 / 唤醒锁
        mainHandler.removeCallbacksAndMessages(null)
        touchCollector.shutdown()
        synchronized(decoderLock) { decoder.stop() }
        adb.sendFrame(ProtocolCodec.encodeDisconnect())
        adb.close(flush = true)   // A5: 保证离场帧发出后再关 socket
        connectThread?.interrupt()
        connectThread = null
        wakeLock?.let { if (it.isHeld) it.release() }
        stopForegroundCompat()
        super.onDestroy()
    }

    // ==================== 供 MainActivity 调用 ====================

    /**
     * 绑定显示层: Surface 创建/销毁/旋转事件 → 解码器与协议层。
     * 同时应用 FLAG_KEEP_SCREEN_ON (投屏期间屏幕常亮)。
     */
    fun attachDisplay(view: VideoSurfaceView) {
        displayView = view
        applyFillMode()
        // 兼容报错曾因无前台 Activity 未弹出: 用户回来时补弹 (审查修复)
        val reason = pendingCompatReason
        val diag = pendingCompatDiagnostics
        if (reason != null && diag != null) {
            pendingCompatReason = null
            pendingCompatDiagnostics = null
            mainHandler.post { showCompatDialog(reason, diag) }
        }
        // View.keepScreenOn = true: 视图可见期间窗口自动持有 FLAG_KEEP_SCREEN_ON
        view.keepScreenOn = true
        view.holder.setKeepScreenOn(true)
        // 窗口级 FLAG_KEEP_SCREEN_ON 双保险 (见 keepScreenOn 辅助函数)
        view.post {
            (view.context as? android.app.Activity)?.window?.let { keepScreenOn(it, true) }
            applyPreferredRefreshRate(view.context as? android.app.Activity)
        }
        view.listener = displayListener
    }

    /** 绑定鼠标指针叠加层 (由 CURSOR_POS 消息驱动绘制) */
    fun attachCursorOverlay(view: CursorOverlayView) {
        cursorOverlay = view
        view.setVideoSize(videoWidth, videoHeight)
    }

    /**
     * 实时帧率角标 (v0.4): 由 MainActivity 绑定。
     * enabled=false 时角标隐藏; 流断开时由 [updateFpsOverlayVisibility] 清空。
     */
    fun attachFpsOverlay(view: com.usbsecondscreen.display.FpsOverlayView) {
        fpsOverlay = view
        updateFpsOverlayVisibility()
    }

    /** 设置角标开关 (设置面板切换) */
    fun setFpsOverlayEnabled(enabled: Boolean) {
        prefs.edit().putBoolean(PREF_FPS_OVERLAY, enabled).apply()
        updateFpsOverlayVisibility()
    }

    fun isFpsOverlayEnabled(): Boolean = prefs.getBoolean(PREF_FPS_OVERLAY, true)

    /** 画面填充方式 (设置面板切换; FILL=铺满 / FIT=letterbox) */
    fun setFillMode(fill: Boolean) {
        prefs.edit().putBoolean(PREF_FILL_MODE, fill).apply()
        applyFillMode()
    }

    /** true = FILL(铺满, 默认); false = FIT(letterbox) */
    fun isFillMode(): Boolean = prefs.getBoolean(PREF_FILL_MODE, true)

    /**
     * 计算 letterbox 基准比例并应用到显示层:
     *  - 优先: 笔记本主屏比例 (副屏桌面比例应与主屏一致, 窗口拖过去不变形)
     *  - 降级: 视频流比例 (旧 PC 端未提供主屏字段)
     */
    private fun applyContentAspect() {
        val aspect = if (primaryWidth > 0 && primaryHeight > 0) {
            primaryWidth.toFloat() / primaryHeight.toFloat()
        } else if (videoWidth > 0 && videoHeight > 0) {
            videoWidth.toFloat() / videoHeight.toFloat()
        } else {
            return
        }
        mainHandler.post { displayView?.setContentAspect(aspect) }
    }

    private fun applyFillMode() {
        val view = displayView ?: return
        val mode = if (isFillMode()) VideoSurfaceView.FillMode.FILL else VideoSurfaceView.FillMode.FIT
        mainHandler.post { view.setFillMode(mode) }
    }

    private fun updateFpsOverlayVisibility() {
        val view = fpsOverlay ?: return
        val streaming = state == State.STREAMING
        view.visibility = if (isFpsOverlayEnabled() && streaming) View.VISIBLE else View.GONE
        if (!streaming) {
            view.onFpsUpdate(-1)
            StreamInfo.measuredFpsRef = -1
        }
    }

    /** 解绑显示层 (Activity 销毁前调用) */
    fun detachDisplay() {
        displayView?.listener = null
        displayView = null
        cursorOverlay = null
        synchronized(decoderLock) {
            surface = null
            surfaceIdentity = 0
            decoder.stop()
        }
    }

    /** 转发触摸事件到输入线程 (TouchCollector)。返回 true 表示已消费 */
    fun dispatchTouch(view: View, event: android.view.MotionEvent): Boolean =
        touchCollector.onTouchEvent(view, event)

    /** 发送目标码率调整请求到 PC 端 (单位 bps) */
    fun requestBitrate(bitrateBps: Int): Boolean {
        if (bitrateBps <= 0) return false
        val ok = adb.sendFrame(ProtocolCodec.encodeBitrateAdapt(bitrateBps))
        // 只更新目标值; 生效值等 PC 端重建编码器后的 CONFIG_VIDEO 同步
        if (ok) targetBitrateBps = bitrateBps
        return ok
    }

    /**
     * 帧率调整入口已移除 (2026-11-30): Hz 由 PC 端启动参数与虚拟屏刷新率决定,
     * 平板侧改 Hz 会触发编码器重建且可能高于虚拟屏实际刷新率, 故收敛到 PC 端。
     */

    /** 主动请求 PC 端发送关键帧 (刷新画面) */
    fun requestIdr(): Boolean = adb.sendFrame(ProtocolCodec.encodeRequestIdr())

    /** 获取当前视频流参数摘要 (供设置弹窗展示) */
    fun getStreamInfo(): StreamInfo {
        val codecStr = when (videoCodec) {
            VideoCodec.H264.code -> "H.264"
            VideoCodec.AV1.code -> "AV1"
            else -> "H.265"
        }
        val p50Ms = decoder.renderDelayP50Us() / 1000.0
        val p95Ms = decoder.renderDelayP95Us() / 1000.0
        val summary = if (videoWidth > 0 && videoHeight > 0) {
            val measured = StreamInfo.measuredFpsRef
            val measuredStr = if (measured > 0) " (实测 $measured)" else ""
            String.format(
                "%dx%d @ %d fps%s · %s\n目标码率 %.0f Mbps / 当前生效 %.0f Mbps\n" +
                    "解码延迟 P50: %.1f ms / P95: %.1f ms · 丢帧: %d",
                videoWidth, videoHeight, videoFps, measuredStr, codecStr,
                targetBitrateBps / 1_000_000.0, videoBitrateBps / 1_000_000.0,
                p50Ms, p95Ms, decoder.droppedFrameCount
            )
        } else {
            "尚未建立视频流"
        }
        return StreamInfo(targetBitrateBps, videoBitrateBps, videoFps, summary)
    }

    /**
     * 建立 ADB 隧道连接 (127.0.0.1:27183 / 27184)。
     *
     * 连接动作放在独立线程 "uss-adb-connect" 执行: Socket.connect 带超时后仍可能
     * 阻塞数秒, 直接在主线程调用会触发 ANR。
     * 连接失败 (PC 端未启动 / adb reverse 未执行 / 缺少 INTERNET 权限) 时,
     * 状态回调给出"请确认电脑端已启动且 USB 已连接"的提示;
     * 运行期意外断线则由 AdbConnection 自行重连 (间隔 1s, 最多 10 次)。
     */
    fun connect() {
        if (adb.isConnected()) return
        val running = connectThread
        if (running != null && running.isAlive) return
        // 新连接会话重置兼容性状态 (v0.4.3): 降级请求与致命标记只针对单次会话
        codecFallbackRequested = false
        codecFallbackFatal = false
        postState(State.CONNECTING, getString(R.string.status_connecting))
        connectThread = Thread({
            // 首次连接失败不回调 onDisconnected, 直接给用户可读提示
            if (!adb.connect()) {
                postState(State.DISCONNECTED, getString(R.string.status_connect_failed))
            }
        }, "uss-adb-connect").apply {
            isDaemon = true
            start()
        }
    }

    // ==================== ADB 连接回调 (I/O 线程) ====================

    private val adbListener = object : AdbConnection.Listener {
        override fun onConnected() {
            acquireWakeLock()
            postState(State.CONNECTED, getString(R.string.status_connected))
            startHeartbeat()
            // 断线重连成功后解码器可能已被停掉: 重新拉起并请求关键帧
            maybeStartDecoder()
        }

        override fun onDisconnected(reason: String) {
            stopHeartbeat()
            synchronized(decoderLock) {
                decoder.stop()
                // 兼容状态随链路复位 (审查确认): AdbConnection 自动重连后 PC
                // 重新握手且 selectCodec 按 Auto 优先 HEVC, 若不复位, 同一台
                // 问题设备重连后将不再发 CODEC_FALLBACK → PC 持续发 HEVC 而
                // 平板 AVC 解码, 永久花屏。降级请求语义是「每条链路一次」。
                codecFallbackRequested = false
                codecFallbackFatal = false
            }
            releaseWakeLock()
            // 区分主动断开 (userClosed) 与意外断线: 意外断线 AdbConnection 会自动
            // 重连 (10 次 × 1s), 文案应告诉用户正在重连而不是冷冰冰的"已断开"。
            val userClosed = reason == "主动关闭"
            postState(
                State.DISCONNECTED,
                getString(if (userClosed) R.string.status_disconnected
                else R.string.status_reconnecting)
            )
            if (!userClosed) {
                // 重试用尽后若仍未连上, 把文案改成"请手动点启动副屏"
                // (重连成功会在 onConnected 里取消这个定时)
                mainHandler.postDelayed({
                    if (!adb.isConnected() && state == State.DISCONNECTED) {
                        postState(State.DISCONNECTED,
                            getString(R.string.status_reconnect_failed))
                    }
                }, AdbConnection.MAX_RECONNECT_ATTEMPTS * AdbConnection.RECONNECT_DELAY_MS + 1500L)
            }
        }

        override fun onVideoFrame(pts: Long, flags: Int, data: ByteArray) {
            // 暂停时丢帧, 保持连接 (恢复后会请求关键帧)
            if (paused) return
            // A6: 在 I/O 线程尽早记录到达时刻, 解码渲染时求「到达 → 渲染」延迟
            decoder.feedFrame(pts, flags, data, System.nanoTime() / 1000)
            if (state == State.CONNECTED) {
                postState(State.STREAMING, getString(R.string.status_streaming))
            }
        }

        /**
         * 鼠标指针坐标 (随视频帧头到达, 与画面严格同帧)。
         *
         * 本回调在视频读线程上, 必须 post 到 UI 线程绘制。
         * 早期走独立控制通道: 两条 TCP 无时序保证, 指针会滞后画面数帧而错位。
         */
        override fun onCursorPos(x: Int, y: Int, visible: Boolean) {
            cursorOverlay?.post {
                cursorOverlay?.setVideoSize(videoWidth, videoHeight)
                cursorOverlay?.updateCursor(x, y, visible)
            }
        }

        override fun onControlMessage(type: Int, payload: ByteArray) {
            when (type) {
                CtrlMsgType.HANDSHAKE_REQUEST.code -> handleHandshake(payload)
                CtrlMsgType.CONFIG_VIDEO.code -> handleVideoConfig(payload)
                CtrlMsgType.HEARTBEAT.code -> handleHeartbeat(payload)
                CtrlMsgType.DISCONNECT.code -> {
                    adb.close()
                    stopSelf()
                }
            }
        }
    }

    // ==================== 协议处理 ====================

    /** 握手: 回复 HANDSHAKE_RESPONSE (屏幕参数 / 编解码能力) */
    private fun handleHandshake(payload: ByteArray) {
        val request: HandshakeRequest = ProtocolCodec.decodeHandshakeRequest(payload) ?: return

        // 协议主版本不一致时拒绝会话 (status=1, IMPROVEMENT-PLAN A3):
        // 避免新旧版本对线格式理解不一致却静默错解;
        // Windows 端收到 status=1 会输出可读的版本不匹配错误。
        if (request.protoMajor != ProtocolCodec.PROTOCOL_VERSION_MAJOR) {
            adb.sendFrame(
                ProtocolCodec.encodeHandshakeResponse(
                    HandshakeResponse(
                        protoMajor = ProtocolCodec.PROTOCOL_VERSION_MAJOR,
                        protoMinor = ProtocolCodec.PROTOCOL_VERSION_MINOR,
                        status = 1, // 1 = version mismatch
                        screenWidth = 0,
                        screenHeight = 0,
                        density = 0f,
                        supportsH265 = 0,
                        supportsAV1 = 0,
                    )
                )
            )
            return
        }

        // 记录 Windows 期望的视频参数 (decoderLock 保证与解码器启停一致)
        synchronized(decoderLock) {
            videoWidth = request.screenWidth
            videoHeight = request.screenHeight
            videoCodec = request.codec
            videoFps = request.refreshRate
            videoBitrateBps = request.maxBitrate
            targetBitrateBps = request.maxBitrate
        }
        // v0.4.1: 记录主屏分辨率并应用 letterbox 基准比例
        primaryWidth = request.primaryWidth
        primaryHeight = request.primaryHeight
        applyContentAspect()

        val dm = resources.displayMetrics
        val response = HandshakeResponse(
            protoMajor = ProtocolCodec.PROTOCOL_VERSION_MAJOR,
            protoMinor = ProtocolCodec.PROTOCOL_VERSION_MINOR,
            status = 0, // 0 = OK
            screenWidth = dm.widthPixels,
            screenHeight = dm.heightPixels,
            density = dm.density,
            supportsH265 = if (VideoDecoder.isDecoderSupported(VideoDecoder.MIMETYPE_HEVC)) 1 else 0,
            supportsAV1 = if (VideoDecoder.isDecoderSupported(MIME_AV1)) 1 else 0,
        )
        adb.sendFrame(ProtocolCodec.encodeHandshakeResponse(response))
        maybeStartDecoder()
    }

    /** Windows 下发视频配置: 更新参数, 必要时重建解码器 */
    private fun handleVideoConfig(payload: ByteArray) {
        val config = ProtocolCodec.decodeVideoConfig(payload) ?: return
        // 显示层比例: 优先笔记本主屏比例 (副屏是主屏桌面的延伸), 无主屏信息时
        // 降级为视频比例。统一入口 applyContentAspect()。
        // v0.4.2: 填充模式由 PC 端 CONFIG_VIDEO 下发 (GUI「填充屏幕」选项),
        // 平板设置面板不再提供该开关。fillMode 语义: 1=FILL 铺满, 0=FIT letterbox
        if (config.fillMode != if (isFillMode()) 1 else 0) {
            setFillMode(config.fillMode == 1)
        }
        applyContentAspect()
        // "改参数 → stop → start" 在 decoderLock 内原子执行,
        // 避免与主线程 Surface 回调交叉造成重绑错乱 (I/O 线程 vs 主线程竞态)
        synchronized(decoderLock) {
            val needRebuild = (config.width != videoWidth) ||
                (config.height != videoHeight) ||
                (config.codec != videoCodec)
            videoWidth = config.width
            videoHeight = config.height
            videoCodec = config.codec
            videoFps = config.fps
            videoBitrateBps = config.bitrate
            // v0.4.3: PC 端已按降级请求切换编码格式并下发新配置 — 若新格式与
            // 本地降级格式一致, 兼容性状态保持; 若 PC 切回了别的格式 (少见),
            // 允许下次失败再次发起降级请求 (只发一次的限制按格式记忆)
            if (config.codec == VideoCodec.H264.code) codecFallbackRequested = true
            if (decoder.isRunning()) {
                if (needRebuild) {
                    // 仅当分辨率或编码格式变化时重建解码器, 避免调码率/帧率时闪屏
                    decoder.stop()
                    adb.sendFrame(ProtocolCodec.encodeRequestIdr())
                    maybeStartDecoder()
                }
            } else {
                maybeStartDecoder()
            }
        }
        // 帧率可能随配置变化 (含 FPS_ADAPT) -> 重新把面板刷新率钉到目标帧率
        mainHandler.post {
            applyPreferredRefreshRate(displayView?.context as? android.app.Activity)
        }
    }

    /**
     * 心跳回显 (direction = 2, A6): 收到 PC 心跳后把 timestamp 原样返回,
     * PC 端以 (当前 uptime - 回显值) 计算 RTT。不再使用本地时钟替换 timestamp。
     */
    private fun handleHeartbeat(payload: ByteArray) {
        val received = ProtocolCodec.decodeHeartbeat(payload) ?: return
        adb.sendFrame(
            ProtocolCodec.encodeHeartbeat(
                Heartbeat(timestamp = received.timestamp, direction = 2)
            )
        )
    }

    // ==================== 解码器管理 ====================

    /** Surface 就绪且已知视频参数时启动解码器 (decoderLock 串行化, 可重入) */
    private fun maybeStartDecoder() {
        synchronized(decoderLock) {
            val target = surface ?: run {
                android.util.Log.d("USS-Svc", "decode:skip surface=null")
                return
            }
            if (decoder.isRunning()) {
                android.util.Log.d(
                    "USS-Svc",
                    "decode:skip running (surface=0x${Integer.toHexString(surfaceIdentity)})"
                )
                return
            }
            if (videoWidth <= 0 || videoHeight <= 0) {
                android.util.Log.d("USS-Svc", "decode:skip dim=$videoWidth x $videoHeight")
                return
            }
            android.util.Log.d(
                "USS-Svc",
                "decode:start $videoWidth x $videoHeight " +
                    "surface=0x${Integer.toHexString(System.identityHashCode(target))}"
            )
            val mime = when (videoCodec) {
                VideoCodec.H264.code -> VideoDecoder.MIMETYPE_AVC
                VideoCodec.AV1.code -> MIME_AV1
                else -> VideoDecoder.MIMETYPE_HEVC
            }
            if (decoder.start(videoWidth, videoHeight, mime, target)) {
                // v0.4.3 阶段三: 运行时静默降级检测 — VideoDecoder 内部候选回退
                // (HEVC 创建失败自动用 AVC) 成功时 start() 返回 true, 不触发
                // onDecoderError; 但 PC 端仍在发原编码格式码流, AVC 解码器解
                // HEVC 码流必然花屏。按 activeMime 比对发现格式不一致时, 同步
                // 记录本地降级并发 CODEC_FALLBACK 让 PC 切编码格式。
                // (已在 decoderLock 内 — maybeStartDecoder 的调用方均持锁)
                val activeMime = decoder.activeMime
                if (activeMime != null && activeMime != mime) {
                    android.util.Log.w("USS-Svc",
                        "解码器静默降级: 请求 $mime, 实际 $activeMime — 通知 PC 切编码格式")
                    codecFallbackRequested = true
                    videoCodec = VideoCodec.H264.code
                    adb.sendFrame(ProtocolCodec.encodeCodecFallback(VideoCodec.H264))
                }
                // 已有流的情况下请求关键帧, 避免花屏
                adb.sendFrame(ProtocolCodec.encodeRequestIdr())
            }
        }
    }

    /** VideoDecoder 回调 (解码线程) */
    private val decoderListener = object : VideoDecoder.Listener {
        override fun onKeyFrameLost() {
            // 丢关键帧: 向 PC 请求 IDR
            adb.sendFrame(ProtocolCodec.encodeRequestIdr())
        }

        override fun onDecoderError(error: Exception, category: String) {
            handleDecoderError(error, category)
        }

        // 丢帧统计: 低频输出 (每 600 帧约 10 秒), 仅用于异常排查,
        // 不参与任何业务逻辑。
        private var statTick = 0L

        // 实时帧率统计 (v0.4): 1 秒滑窗计 rendered 帧数。
        // 回调在解码线程, 计数原子更新; 角标 View 由 fpsOverlay 引用,
        // 其内部 post 切主线程刷新。
        private var fpsWindowStartMs = 0L
        private var fpsWindowCount = 0

        override fun onFrameRendered(ptsUs: Long) {
            if (++statTick % 600L == 0L) {
                decoder.logDropStats()
            }
            // fps 统计
            val now = android.os.SystemClock.elapsedRealtime()
            if (fpsWindowStartMs == 0L) fpsWindowStartMs = now
            fpsWindowCount++
            val elapsed = now - fpsWindowStartMs
            if (elapsed >= 1000) {
                val fps = ((fpsWindowCount * 1000L + elapsed / 2) / elapsed).toInt()
                StreamInfo.measuredFpsRef = fps
                fpsOverlay?.onFpsUpdate(fps)
                fpsWindowStartMs = now
                fpsWindowCount = 0
            }
        }
    }

    // ==================== 解码器兼容报错 (v0.4.3 阶段三) ====================

    /**
     * 解码器错误分类处理 (onDecoderError 回调, 解码线程)。
     * category 为 VideoDecoder.ErrorCategory 结构化分类, 不做消息字符串匹配。
     *
     *  1. NO_DECODER (无任何可用解码器) → 直接弹「暂未兼容」Dialog;
     *  2. 其余分类且请求格式非 H.264 且尚未降级过 → 本地降级 AVC 重启解码
     *     (画面不断), 同时发 CODEC_FALLBACK 请求 PC 端切编码格式 (PC 重建
     *     编码器后下发 CONFIG_VIDEO, 会话回到正常路径);
     *  3. 已降级过仍失败 → 弹「暂未兼容」Dialog (设备型号/Android 版本/错误)。
     *
     * 状态字段由 decoderLock 保护 (与本类其他解码器状态一致);
     * 弹窗经 post 跳主线程。
     */
    private fun handleDecoderError(error: Exception, category: String) {
        android.util.Log.e("USS-Svc", "decoder error [$category]: ${error.message}", error)
        val noDecoder = category == VideoDecoder.ErrorCategory.NO_DECODER
        var fellBack = false

        // 判定 + 置位 + 切格式全部在锁内原子完成 (审查确认: 锁外 check-then-act
        // 与 I/O 线程 handleVideoConfig 竞态, 可能双发 CODEC_FALLBACK / 漏发)。
        // INVALID_PARAMS 与格式无关, 不参与降级。
        synchronized(decoderLock) {
            val canFallback = !noDecoder &&
                category != VideoDecoder.ErrorCategory.INVALID_PARAMS &&
                videoCodec != VideoCodec.H264.code &&
                !codecFallbackRequested
            if (canFallback) {
                codecFallbackRequested = true
                videoCodec = VideoCodec.H264.code
                fellBack = true
            }
        }
        if (fellBack) {
            adb.sendFrame(ProtocolCodec.encodeCodecFallback(VideoCodec.H264))
            postState(State.CONNECTED, getString(R.string.status_decoder_fallback))
            synchronized(decoderLock) {
                if (surface != null) maybeStartDecoder()
            }
            android.util.Log.w("USS-Svc", "解码失败 [$category], 已降级 H.264 并通知 PC: ${error.message}")
            return
        }

        // 阶段三第 3 步: 降级后仍失败 (或根本无解码器) → 暂未兼容
        synchronized(decoderLock) {
            if (codecFallbackFatal) return
            codecFallbackFatal = true
        }
        val reason = if (noDecoder) getString(R.string.compat_dialog_no_decoder)
                     else getString(R.string.compat_dialog_init_failed)
        val diag = buildCompatDiagnostics(reason, error)
        android.util.Log.e("USS-Svc", "暂未兼容: $diag")
        postState(State.DISCONNECTED, reason)
        mainHandler.post { showCompatDialog(reason, diag) }
    }

    /** 诊断信息: 设备型号 / Android 版本 / 错误码 (一键复制给反馈邮箱) */
    private fun buildCompatDiagnostics(reason: String, error: Exception): String {
        val sb = StringBuilder()
        sb.appendLine("USB Second Screen 兼容性诊断")
        sb.appendLine("设备型号: ${Build.MANUFACTURER} ${Build.MODEL}")
        sb.appendLine("Android 版本: ${Build.VERSION.RELEASE} (API ${Build.VERSION.SDK_INT})")
        sb.appendLine("请求格式: H.265, 降级状态: ${if (codecFallbackRequested) "已降级 H.264" else "未降级"}")
        sb.appendLine("视频参数: ${videoWidth}x${videoHeight}@${videoFps}")
        sb.appendLine("失败原因: $reason")
        sb.appendLine("错误: ${error.javaClass.simpleName}: ${error.message}")
        // PC 端 Log.Tail() 的诊断源在 PC 侧日志文件; 平板侧附最近 logcat 由
        // 用户从反馈渠道提供 (阶段三 Dialog 只保证一键复制本机诊断)。
        return sb.toString()
    }

    /** 「暂未兼容」Dialog (主线程): 原因 + 邮箱 + 一键复制诊断信息 */
    private fun showCompatDialog(reason: String, diagnostics: String) {
        val activity = displayView?.context as? android.app.Activity
        if (activity == null || activity.isFinishing || activity.isDestroyed) {
            // Activity 不在前台 (审查确认): 静默 return 会让用户回来后看到
            // 一个无法恢复的会话 (流已死但服务还活着, 无任何反馈)。
            // 改为: 保留待弹标记, Activity 重新 attachDisplay 时补弹;
            // 同时断开 PC (发 DISCONNECT), 避免 PC 端对已死会话持续发帧。
            pendingCompatReason = reason
            pendingCompatDiagnostics = diagnostics
            adb.sendFrame(ProtocolCodec.encodeDisconnect())
            android.util.Log.w("USS-Svc", "兼容报错时无前台 Activity, 已暂存提示并断开 PC")
            return
        }
        android.app.AlertDialog.Builder(activity)
            .setTitle(R.string.compat_dialog_title)
            .setMessage("$reason\n\n${getString(R.string.compat_dialog_email)}")
            .setPositiveButton(R.string.compat_dialog_copy) { _, _ ->
                val cm = getSystemService(Context.CLIPBOARD_SERVICE) as android.content.ClipboardManager
                cm.setPrimaryClip(android.content.ClipData.newPlainText("uss-diagnostics", diagnostics))
                android.widget.Toast.makeText(
                    activity, R.string.compat_dialog_copied, android.widget.Toast.LENGTH_SHORT
                ).show()
            }
            .setNegativeButton(R.string.settings_disconnect) { _, _ ->
                stopSelf()
            }
            .setCancelable(false)
            .show()
    }

    /** VideoSurfaceView 回调 → 解码器 / 协议 */
    private val displayListener = object : VideoSurfaceView.Listener {
        override fun onSurfaceReady(holder: SurfaceHolder) {
            val newSurface = holder.surface
            val newId = System.identityHashCode(newSurface)
            synchronized(decoderLock) {
                // Surface 变化判定: identity 变化, 或经历了销毁重建 (销毁时 identity 归零)。
                // holder.surface 每次返回同一 Java 对象, 仅比引用无法发现重建。
                val changed = newId != surfaceIdentity
                surface = newSurface
                surfaceIdentity = newId
                if (changed) {
                    android.util.Log.d(
                        "USS-Svc",
                        "surface: ready changed -> 0x${Integer.toHexString(newId)}"
                    )
                    if (decoder.isRunning()) {
                        // Surface 重建: 必须 stop + start 重绑新 producer,
                        // 禁止 isRunning 早退, 否则旧 codec 继续渲染到已废弃队列
                        decoder.stop()
                    }
                }
                maybeStartDecoder()
            }
        }

        override fun onSurfaceDestroyed() {
            synchronized(decoderLock) {
                surface = null
                surfaceIdentity = 0 // 归零: 下次 onSurfaceReady 强制视为 Surface 变化并重绑
                decoder.stop()
            }
        }
    }

    // ==================== 暂停 / 恢复 ====================

    private fun setPaused(value: Boolean) {
        if (paused == value) return
        paused = value
        if (value) {
            postState(State.PAUSED, getString(R.string.status_paused))
        } else {
            // 恢复: 清空积压帧并请求关键帧, 画面立即刷新
            synchronized(decoderLock) { decoder.flush() }
            adb.sendFrame(ProtocolCodec.encodeRequestIdr())
            postState(State.STREAMING, getString(R.string.status_streaming))
        }
    }

    // ==================== 心跳 ====================

    private val heartbeatRunnable = object : Runnable {
        override fun run() {
            if (adb.isConnected()) {
                adb.sendFrame(
                    ProtocolCodec.encodeHeartbeat(
                        Heartbeat(timestamp = System.currentTimeMillis(), direction = 1)
                    )
                )
            }
            mainHandler.postDelayed(this, HEARTBEAT_INTERVAL_MS)
        }
    }

    private fun startHeartbeat() {
        stopHeartbeat()
        mainHandler.postDelayed(heartbeatRunnable, HEARTBEAT_INTERVAL_MS)
        startVideoStats()
    }

    private fun stopHeartbeat() {
        mainHandler.removeCallbacks(heartbeatRunnable)
        stopVideoStats()
    }

    // ==================== VIDEO_STATS 周期上报 (A6 延迟标定) ====================

    /** 每 5s 向 PC 回传解码侧渲染延迟统计 (P50/P95/队列深度/累计丢帧) */
    private val videoStatsRunnable = object : Runnable {
        override fun run() {
            if (adb.isConnected()) {
                val stats = VideoStats(
                    decodeDelayP50Us = decoder.renderDelayP50Us(),
                    decodeDelayP95Us = decoder.renderDelayP95Us(),
                    queueDepth = decoder.pendingFrameCount(),
                    droppedFrames = decoder.droppedFrameCount,
                )
                adb.sendFrame(ProtocolCodec.encodeVideoStats(stats))
            }
            mainHandler.postDelayed(this, VIDEO_STATS_INTERVAL_MS)
        }
    }

    private fun startVideoStats() {
        stopVideoStats()
        mainHandler.postDelayed(videoStatsRunnable, VIDEO_STATS_INTERVAL_MS)
    }

    private fun stopVideoStats() {
        mainHandler.removeCallbacks(videoStatsRunnable)
    }

    // ==================== 前台通知 (暂停/恢复/断开) ====================

    private fun createNotificationChannel() {
        val manager = getSystemService(NotificationManager::class.java)
        val channel = NotificationChannel(
            CHANNEL_ID,
            getString(R.string.notification_channel_name),
            NotificationManager.IMPORTANCE_LOW, // 常驻通知不发声
        ).apply {
            description = getString(R.string.notification_channel_desc)
        }
        manager.createNotificationChannel(channel)
    }

    private fun buildNotification(): Notification {
        // 通知动作 → 服务 Intent (PendingIntent.getService)
        val pauseIntent = servicePendingIntent(ACTION_PAUSE, REQ_PAUSE)
        val resumeIntent = servicePendingIntent(ACTION_RESUME, REQ_RESUME)
        val disconnectIntent = servicePendingIntent(ACTION_DISCONNECT, REQ_DISCONNECT)

        return Notification.Builder(this, CHANNEL_ID)
            .setSmallIcon(android.R.drawable.stat_notify_sdcard_usb)
            .setContentTitle(getString(R.string.notification_title))
            .setContentText(getString(R.string.notification_text))
            .setCategory(Notification.CATEGORY_SERVICE)
            .setOngoing(true)
            .addAction(
                Notification.Action.Builder(
                    android.R.drawable.ic_media_pause,
                    getString(R.string.action_pause),
                    pauseIntent,
                ).build()
            )
            .addAction(
                Notification.Action.Builder(
                    android.R.drawable.ic_media_play,
                    getString(R.string.action_resume),
                    resumeIntent,
                ).build()
            )
            .addAction(
                Notification.Action.Builder(
                    android.R.drawable.ic_menu_close_clear_cancel,
                    getString(R.string.action_disconnect),
                    disconnectIntent,
                ).build()
            )
            .build()
    }

    private fun servicePendingIntent(action: String, requestCode: Int): PendingIntent {
        val intent = Intent(this, ScreenService::class.java).setAction(action)
        return PendingIntent.getService(
            this, requestCode, intent, PendingIntent.FLAG_IMMUTABLE
        )
    }

    /**
     * 前台服务启动: 3 参重载 (API 29+) 携带 dataSync 类型, 低版本用 2 参。
     *
     * 类型选 dataSync 而非 connectedDevice:
     *   Android 14+ 对 connectedDevice 要求额外具备 USB/蓝牙/网络类权限之一,
     *   本项目走 ADB 隧道后不申请这些权限, 会抛 SecurityException 导致闪退。
     *   dataSync 只需 FOREGROUND_SERVICE_DATA_SYNC 单一权限。
     */
    private fun startForegroundCompat() {
        val notification = buildNotification()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(
                NOTIFICATION_ID,
                notification,
                ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC,
            )
        } else {
            startForeground(NOTIFICATION_ID, notification)
        }
    }

    private fun stopForegroundCompat() {
        stopForeground(STOP_FOREGROUND_REMOVE)
    }

    // ==================== FLAG_KEEP_SCREEN_ON / 唤醒锁 ====================

    /**
     * 设置窗口 FLAG_KEEP_SCREEN_ON: 窗口可见期间屏幕保持常亮。
     * 由服务层统一管理, Activity 绑定显示层时调用。
     */
    private fun keepScreenOn(window: Window, enable: Boolean) {
        if (enable) {
            window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        } else {
            window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        }
    }

    // ==================== 平板刷新率跟随流帧率 ====================

    /**
     * 把窗口的刷新率钉到与流目标帧率最接近的显示模式。
     *
     * 为什么需要: 平板面板是可变刷新率 (本机支持 48/50/60/90/120/144Hz),
     * 系统默认按内容和省电动态选择 — 实测投屏时仍会停在 50Hz 模式, 导致
     * 画面实际呈现率跟着面板刷新率走 (设置 60/90 帧, 平板端测速仍报 50~83),
     * 关闭窗口等引起内容变化时刷新率再抖一次 -> "向下 20 波动" 的观感。
     * 用 preferredDisplayModeId 把窗口钉到离目标帧率最近的模式, 面板不再
     * 自己切换, 流帧率才能真正反映到屏幕上。
     *
     * 失败不影响投屏 (部分 ROM 忽略该字段, 保持系统默认行为)。
     */
    private fun applyPreferredRefreshRate(activity: android.app.Activity?) {
        val window = activity?.window ?: return
        val target = videoFps
        if (target <= 0) return
        try {
            val display = activity.display ?: window.decorView.display ?: return
            val modes = display.supportedModes
            if (modes.isEmpty()) return
            // 选离目标帧率最近的模式 (同距离取较高者, 避免 60 目标落到 50)
            val best = modes.minByOrNull { mode ->
                kotlin.math.abs(mode.refreshRate - target.toFloat())
            } ?: return
            window.attributes = window.attributes.apply {
                preferredDisplayModeId = best.modeId
                // preferredRefreshRate 是部分 ROM 的旧字段 (以 Hz 为单位),
                // 与新字段同时设, 兼容只认其中一个的实现
                preferredRefreshRate = best.refreshRate
            }
        } catch (_: Throwable) {
            // 仅刷新率提示, 尽力而为; 任何 ROM 异常都不能影响投屏
        }
    }

    /** PARTIAL_WAKE_LOCK: 息屏后 CPU 仍运行, 保证投屏会话不中断 */
    private fun acquireWakeLock() {
        if (wakeLock == null) {
            val pm = getSystemService(PowerManager::class.java)
            wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "uss:screen").apply {
                setReferenceCounted(false)
            }
        }
        wakeLock?.let { if (!it.isHeld) it.acquire() }
    }

    private fun releaseWakeLock() {
        wakeLock?.let { if (it.isHeld) it.release() }
    }

    // ==================== 状态上报 ====================

    private fun postState(newState: State, message: String) {
        state = newState
        mainHandler.post {
            stateListener?.onStateChanged(newState, message)
            updateFpsOverlayVisibility()
        }
    }

    companion object {
        /** 服务动作 */
        const val ACTION_CONNECT = "com.usbsecondscreen.action.CONNECT"
        const val ACTION_PAUSE = "com.usbsecondscreen.action.PAUSE"
        const val ACTION_RESUME = "com.usbsecondscreen.action.RESUME"
        const val ACTION_DISCONNECT = "com.usbsecondscreen.action.DISCONNECT"

        private const val CHANNEL_ID = "uss_screen"
        private const val NOTIFICATION_ID = 1

        private const val PREF_NAME = "uss_prefs"
        private const val PREF_FPS_OVERLAY = "fps_overlay_enabled"
        private const val PREF_FILL_MODE = "fill_mode"

        private const val REQ_PAUSE = 10
        private const val REQ_RESUME = 11
        private const val REQ_DISCONNECT = 12

        /** 心跳间隔 (ms) */
        private const val HEARTBEAT_INTERVAL_MS = 5_000L

        /** VIDEO_STATS 上报间隔 (ms, A6 延迟标定) */
        private const val VIDEO_STATS_INTERVAL_MS = 5_000L

        /** AV1 MIME (MediaFormat.MIMETYPE_VIDEO_AV1, API 30+; 此处用字符串常量兼容 minSdk 26) */
        private const val MIME_AV1 = "video/av1"
    }
}
