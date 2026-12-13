package com.usbsecondscreen

import android.Manifest
import android.app.Activity
import android.app.AlertDialog
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.os.IBinder
import android.view.MotionEvent
import android.view.View
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.LinearLayout
import android.widget.Spinner
import android.widget.TextView
import android.widget.Toast
import com.usbsecondscreen.display.CursorOverlayView
import com.usbsecondscreen.display.VideoSurfaceView
import com.usbsecondscreen.service.ScreenService

/**
 * USB Second Screen - 主 Activity。
 *
 * 职责:
 *  1. 权限请求: POST_NOTIFICATIONS (Android 13+ 运行时权限, 前台服务通知必需);
 *  2. 连接触发: 启动时直接尝试连接 127.0.0.1:27183 / 27184 (ADB 隧道,
 *     由 Windows 侧执行 adb reverse 建立); 连接失败时提示
 *     "请确认电脑端已启动且 USB 已连接";
 *  3. 启动 ScreenService (startForegroundService) 并绑定:
 *     传递 VideoSurfaceView (Surface 生命周期 → 解码器)、转发触摸事件 (输入线程)、
 *     接收服务状态更新 (连接状态显示)。
 *
 * 说明: 传输已改为 ADB 隧道 TCP, 不再需要 USB device/accessory 检测与授权请求;
 *      launchMode=singleTask (Manifest) 保留, 重复启动复用同一实例。
 */
class MainActivity : Activity() {

    private lateinit var videoSurface: VideoSurfaceView
    private lateinit var cursorOverlay: CursorOverlayView
    private lateinit var fpsOverlay: com.usbsecondscreen.display.FpsOverlayView
    private lateinit var statusBar: View
    private lateinit var statusText: TextView
    private lateinit var startButton: Button
    private lateinit var settingsButton: Button
    private lateinit var quickSettingsButton: Button

    /** 已绑定的前台服务 */
    private var service: ScreenService? = null

    private val connection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName, binder: IBinder) {
            val screenService = (binder as ScreenService.LocalBinder).service
            service = screenService
            // 绑定显示层: Surface 创建/销毁/旋转 → 解码器与协议层 (含 FLAG_KEEP_SCREEN_ON)
            screenService.attachDisplay(videoSurface)
            // 实时帧率角标 (v0.4): 开关状态在服务侧持久化
            screenService.attachFpsOverlay(fpsOverlay)
            // 指针叠加层: 已停用。
            // 原因: PC 端现在把鼠标指针直接合成进视频帧 (与画面严格同帧),
            // 若这里再画一层, 会出现两个不同大小/位置的光标, 且因刷新时机不同而闪烁。
            // 保留 attachCursorOverlay 接口以备回退。
            // screenService.attachCursorOverlay(cursorOverlay)
            // 接收服务状态 (连接状态显示)
            screenService.stateListener = stateListener
            // 服务可能已处于连接状态: 立即同步一次状态条显隐
            updateStatusBarVisibility(screenService.state)
            updateButton()
        }

        override fun onServiceDisconnected(name: ComponentName) {
            service = null
            updateButton()
        }
    }

    /** 服务状态 → UI */
    private val stateListener = object : ScreenService.StateListener {
        override fun onStateChanged(state: ScreenService.State, message: String) {
            statusText.text = message
            updateButton()
            updateStatusBarVisibility(state)
        }
    }

    /**
     * 状态条显隐。
     *
     * 投屏正常时隐藏整条 (含半透明黑底), 让画面全屏无遮挡;
     * 未连接/连接中/暂停/断开时显示, 便于查看状态和手动操作。
     */
    private fun updateStatusBarVisibility(state: ScreenService.State) {
        val streaming = state == ScreenService.State.CONNECTED ||
            state == ScreenService.State.STREAMING
        statusBar.visibility = if (streaming) View.GONE else View.VISIBLE
    }

    // ==================== 生命周期 ====================

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)

        videoSurface = findViewById(R.id.videoSurface)
        cursorOverlay = findViewById(R.id.cursorOverlay)
        fpsOverlay = findViewById(R.id.fpsOverlay)
        statusBar = findViewById(R.id.statusBar)
        statusText = findViewById(R.id.tvStatus)
        startButton = findViewById(R.id.btnStart)
        settingsButton = findViewById(R.id.btnSettings)
        quickSettingsButton = findViewById(R.id.btnQuickSettings)

        // 权限请求: POST_NOTIFICATIONS (Android 13+ 才需要)
        requestNotificationPermissionIfNeeded()

        settingsButton.setOnClickListener { showSettingsDialog() }
        quickSettingsButton.setOnClickListener { showSettingsDialog() }

        // 启动/断开按钮
        startButton.setOnClickListener {
            if (service == null) {
                startAndBindService()
            } else {
                stopAndUnbindService()
            }
        }
    }

    override fun onStart() {
        super.onStart()
        // 首次进入即尝试连接: 成功则直接投屏, 失败由服务层提示用户检查电脑端
        if (service == null) {
            startAndBindService()
        }
    }

    override fun onDestroy() {
        stopAndUnbindService()
        super.onDestroy()
    }

    // ==================== 权限请求 (POST_NOTIFICATIONS) ====================

    /** Android 13+ (API 33) 起前台服务通知需要 POST_NOTIFICATIONS 运行时权限 */
    private fun requestNotificationPermissionIfNeeded() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) !=
            PackageManager.PERMISSION_GRANTED
        ) {
            requestPermissions(
                arrayOf(Manifest.permission.POST_NOTIFICATIONS),
                REQ_POST_NOTIFICATIONS,
            )
        }
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<out String>,
        grantResults: IntArray,
    ) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == REQ_POST_NOTIFICATIONS) {
            // 拒绝也不阻断投屏, 仅通知不可见
        }
    }

    // ==================== 服务启动 / 停止 ====================

    /**
     * 启动并绑定前台服务, 由服务在独立线程中连接 127.0.0.1:27183 / 27184。
     * 连接结果经 Action.CONNECT 与 stateListener 反馈到界面。
     */
    private fun startAndBindService() {
        val serviceIntent = Intent(this, ScreenService::class.java).apply {
            action = ScreenService.ACTION_CONNECT
        }
        // 前台服务必须用 startForegroundService (API 26+)
        startForegroundService(serviceIntent)
        bindService(serviceIntent, connection, Context.BIND_AUTO_CREATE)
        statusText.text = getString(R.string.status_connecting)
        updateButton()
    }

    private fun stopAndUnbindService() {
        service?.stateListener = null
        service?.detachDisplay()
        try {
            unbindService(connection)
        } catch (ignored: IllegalArgumentException) {
            // 未绑定时忽略
        }
        service = null
        stopService(Intent(this, ScreenService::class.java))
        statusText.text = getString(R.string.status_idle)
        updateButton()
    }

    /** 按钮状态: 未连接显示"启动副屏", 已连接显示"断开副屏" */
    private fun updateButton() {
        startButton.text = getString(
            if (service == null) R.string.btn_start else R.string.btn_stop
        )
    }

    /**
     * 弹出设置面板: 实时流信息 + 码率切换 + 关键帧刷新。
     *
     * 帧率不在此处提供: Hz 由 PC 端启动参数 / 虚拟屏设置决定
     * (平板侧改 Hz 需要重建编码器且依赖虚拟屏实际刷新率, 故收敛到 PC 端)。
     * 码率区分两个值: 目标码率 (用户设定, PC 端自适应逼近) 与当前生效码率
     * (PC 端实际编码码率, 由 CONFIG_VIDEO 同步, 拥塞时会被下调)。
     */
    private fun showSettingsDialog() {
        val svc = service
        val streamInfo = svc?.getStreamInfo()
        val infoText = streamInfo?.summary ?: "未连接 PC 端"
        val targetBps = streamInfo?.targetBitrateBps ?: 40_000_000
        val currentBps = streamInfo?.currentBitrateBps ?: targetBps

        // 选项 = 常用档位 ∪ 目标值 ∪ 当前生效值。单位 Mbps, 升序去重。
        // 默认选中目标值: 自适应下调后当前值会低于目标, 若默认选中当前值,
        // 用户只想点"应用"就会把目标悄悄改成下调后的值。
        val targetMbps = Math.round(targetBps / 1_000_000.0).toInt().coerceAtLeast(1)
        val currentMbps = Math.round(currentBps / 1_000_000.0).toInt().coerceAtLeast(1)
        val mbpsOptions = (intArrayOf(10, 20, 40, 60, 80) + targetMbps + currentMbps)
            .distinct()
            .sorted()
        val bitrateLabels = mbpsOptions.map {
            when {
                it == targetMbps && it == currentMbps -> "$it Mbps (目标/当前)"
                it == targetMbps -> "$it Mbps (目标)"
                it == currentMbps -> "$it Mbps (当前生效)"
                else -> "$it Mbps"
            }
        }
        val bpsIdx = mbpsOptions.indexOf(targetMbps).coerceAtLeast(0)

        val density = resources.displayMetrics.density
        val pad = (16 * density).toInt()
        val gap = (10 * density).toInt()

        val bitrateSpinner = Spinner(this).apply {
            adapter = ArrayAdapter(context, android.R.layout.simple_spinner_dropdown_item, bitrateLabels)
            setSelection(bpsIdx)
        }

        // 实时帧率角标开关 (v0.4): 状态在服务侧 SharedPreferences 持久化
        val fpsEnabledInitial = svc?.isFpsOverlayEnabled() ?: true
        val fpsSwitch = android.widget.Switch(this).apply {
            text = "显示实时帧率角标"
            textSize = 13f
            isChecked = fpsEnabledInitial
        }

        // 画面填充方式开关 (v0.4.1): 开=铺满(FILL, 默认) 关=保持比例(letterbox)
        val fillInitial = svc?.isFillMode() ?: true
        val fillSwitch = android.widget.Switch(this).apply {
            text = "画面铺满全屏 (关闭则保持比例留黑边)"
            textSize = 13f
            isChecked = fillInitial
        }

        val container = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, 0)
            addView(TextView(context).apply {
                text = infoText
                textSize = 13f
                setPadding(0, 0, 0, gap)
            })
            addView(TextView(context).apply {
                text = "目标码率"
                textSize = 13f
                setPadding(0, gap, 0, 0)
            })
            addView(bitrateSpinner)
            addView(TextView(context).apply {
                text = "PC 端会自动逼近目标值; 若受 USB 链路或平板解码能力限制," +
                    "当前生效值可能更低。"
                textSize = 11f
                setPadding(0, gap, 0, 0)
            })
            addView(fpsSwitch, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = gap })
            addView(fillSwitch, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = gap / 2 })
        }

        AlertDialog.Builder(this)
            .setTitle(R.string.settings_title)
            .setView(container)
            .setPositiveButton("应用") { _, _ ->
                if (svc != null) {
                    val selectedBps = mbpsOptions[bitrateSpinner.selectedItemPosition] * 1_000_000
                    if (selectedBps != targetBps && svc.requestBitrate(selectedBps)) {
                        Toast.makeText(
                            this,
                            "已请求目标码率 ${selectedBps / 1_000_000} Mbps (PC 端将自适应逼近)",
                            Toast.LENGTH_SHORT
                        ).show()
                    }
                    if (fpsSwitch.isChecked != fpsEnabledInitial) {
                        svc.setFpsOverlayEnabled(fpsSwitch.isChecked)
                    }
                    if (fillSwitch.isChecked != fillInitial) {
                        svc.setFillMode(fillSwitch.isChecked)
                    }
                }
            }
            .setNeutralButton(R.string.settings_idr) { _, _ ->
                if (svc != null) {
                    svc.requestIdr()
                    Toast.makeText(this, "已请求关键帧刷新", Toast.LENGTH_SHORT).show()
                }
            }
            .setNegativeButton(R.string.settings_disconnect) { _, _ ->
                if (service != null) {
                    stopAndUnbindService()
                }
            }
            .show()
    }

    private fun isTouchInsideView(view: View, ev: MotionEvent): Boolean {
        if (view.visibility != View.VISIBLE) return false
        val loc = IntArray(2)
        view.getLocationOnScreen(loc)
        val x = ev.rawX
        val y = ev.rawY
        return x >= loc[0] && x <= loc[0] + view.width &&
            y >= loc[1] && y <= loc[1] + view.height
    }

    // ==================== 触摸转发 (输入采集) ====================

    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        // 优先放行本地 UI 控件 (设置按钮与状态栏), 防止被触摸转发吞掉
        if (isTouchInsideView(quickSettingsButton, ev) ||
            isTouchInsideView(statusBar, ev)
        ) {
            return super.dispatchTouchEvent(ev)
        }
        // 触摸事件 → TouchCollector (独立发送线程), 不阻塞 UI
        val screenService = service
        if (screenService != null && screenService.dispatchTouch(videoSurface, ev)) {
            return true
        }
        return super.dispatchTouchEvent(ev)
    }

    companion object {
        private const val REQ_POST_NOTIFICATIONS = 1
    }
}
