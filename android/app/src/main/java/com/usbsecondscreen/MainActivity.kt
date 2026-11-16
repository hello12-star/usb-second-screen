package com.usbsecondscreen

import android.Manifest
import android.app.Activity
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.os.IBinder
import android.view.MotionEvent
import android.widget.Button
import android.widget.TextView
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
    private lateinit var statusText: TextView
    private lateinit var startButton: Button

    /** 已绑定的前台服务 */
    private var service: ScreenService? = null

    private val connection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName, binder: IBinder) {
            val screenService = (binder as ScreenService.LocalBinder).service
            service = screenService
            // 绑定显示层: Surface 创建/销毁/旋转 → 解码器与协议层 (含 FLAG_KEEP_SCREEN_ON)
            screenService.attachDisplay(videoSurface)
            // 接收服务状态 (连接状态显示)
            screenService.stateListener = stateListener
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
        }
    }

    // ==================== 生命周期 ====================

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)

        videoSurface = findViewById(R.id.videoSurface)
        statusText = findViewById(R.id.tvStatus)
        startButton = findViewById(R.id.btnStart)

        // 权限请求: POST_NOTIFICATIONS (Android 13+ 才需要)
        requestNotificationPermissionIfNeeded()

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

    // ==================== 触摸转发 (输入采集) ====================

    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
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
