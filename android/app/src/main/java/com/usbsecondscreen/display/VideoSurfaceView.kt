package com.usbsecondscreen.display

import android.app.Activity
import android.content.Context
import android.content.pm.ActivityInfo
import android.content.res.Configuration
import android.util.AttributeSet
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View

/**
 * USB Second Screen - 视频显示层 (SurfaceView)。
 *
 * 职责:
 *  1. 全屏显示解码输出 —— MediaCodec 直接渲染到 Surface (零拷贝);
 *  2. SurfaceHolder.Callback: Surface 创建/销毁回调通知解码器 (ScreenService 转发给 VideoDecoder);
 *  3. fullscreenSensor 横竖屏支持: 沉浸式全屏 + ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR
 *     自动旋转, 适配平板横竖屏使用;
 *  4. 旋转检测: 监听 Display 旋转 (Surface.ROTATION_0/90/180/270),
 *     旋转发生时回调 [Listener.onRotationChanged], 由服务层发送 ORIENTATION_CHANGE 协议消息
 *     通知 Windows 端调整虚拟屏方向。
 *
 * 仅负责显示与生命周期通知, 不持有解码器 —— 解码器由 ScreenService 持有,
 * 通过 [Listener] 桥接 (显示模块与解码模块解耦)。
 */
class VideoSurfaceView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyleAttr: Int = 0,
) : SurfaceView(context, attrs, defStyleAttr), SurfaceHolder.Callback {

    /**
     * Surface / 旋转事件回调。
     * 由 ScreenService 实现并转发给 VideoDecoder / 协议层。
     */
    interface Listener {
        /** Surface 已创建 (或尺寸变化), 解码器可绑定渲染目标 */
        fun onSurfaceReady(holder: SurfaceHolder)

        /** Surface 已销毁, 解码器必须停止渲染 */
        fun onSurfaceDestroyed()
    }

    /** 事件监听器, 由服务层注入 */
    var listener: Listener? = null
        set(value) {
            field = value
            // 修复时序问题: Surface 可能在 attachDisplay() 设置 listener 之前就已创建。
            // 设置 listener 时若 Surface 已就绪, 立即回调一次。
            if (value != null && holder.surface?.isValid == true) {
                value.onSurfaceReady(holder)
            }
        }

    /**
     * fullscreenSensor 横竖屏支持开关 (默认开启):
     * 开启时自动设置 Activity 为 fullSensor 旋转 + 沉浸式全屏。
     */
    var fullscreenSensor: Boolean = true
        set(value) {
            field = value
            if (value && isAttachedToWindow) {
                applyFullscreenSensor()
            }
        }

    init {
        // 注册 Surface 生命周期回调 (Surface 创建/销毁/变化)
        holder.addCallback(this)
        // Surface 显示期间保持屏幕常亮 (内部即 FLAG_KEEP_SCREEN_ON)
        holder.setKeepScreenOn(true)
    }

    // ==================== SurfaceHolder.Callback ====================

    override fun surfaceCreated(holder: SurfaceHolder) {
        // Surface 就绪: 通知解码器绑定渲染目标
        listener?.onSurfaceReady(holder)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        // 尺寸/格式变化: 重新通知, 解码器按需重建
        listener?.onSurfaceReady(holder)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        // Surface 销毁: 解码器必须停止渲染, 否则渲染到无效 Surface 会报错
        listener?.onSurfaceDestroyed()
    }

    // ==================== 全屏 / 横竖屏 ====================

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        if (fullscreenSensor) {
            applyFullscreenSensor()
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
    }

    // 视频内容宽高比 (来自 Windows 下发的 VideoConfig, 握手/重建时更新)
    private var contentAspect = 16f / 10f

    /**
     * 画面填充方式 (平板端设置项, 持久化在 ScreenService/Main 侧)。
     * FILL    = 拉伸铺满全屏, 无黑边 (配合 Windows 端虚拟屏分辨率跟随平板, 默认)
     * FIT     = 保持视频比例 letterbox 居中, 可能上下/左右留黑边
     */
    enum class FillMode { FILL, FIT }

    private var fillMode: FillMode = FillMode.FILL

    /** 设置画面填充方式并立即重排 */
    fun setFillMode(mode: FillMode) {
        fillMode = mode
        requestLayout()
    }

    /** 设置视频内容宽高比并立即重排 (letterbox) */
    fun setContentAspect(aspect: Float) {
        if (aspect <= 0f) return
        contentAspect = aspect
        requestLayout()
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
    }

    /**
     * 按 [fillMode] 计算内容区域:
     *  - FILL: 全屏铺满 (父布局给的尺寸原样保留; 若源比例与视图比例不同则由
     *    Surface 渲染侧拉伸 —— Windows 端已保证虚拟屏分辨率跟随平板可用区,
     *    正常情况下比例一致, 不会有可见变形)
     *  - FIT:  按 contentAspect 缩放居中, 留黑边。
     *
     * 注意: SurfaceView 的内容只出现在本视图的边界内, 缩放靠改视图自身尺寸
     * (FrameLayout 父容器 + gravity=center 由默认 measure 居中)。
     */
    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        super.onMeasure(widthMeasureSpec, heightMeasureSpec)
        if (fillMode != FillMode.FIT) return
        val w = MeasureSpec.getSize(widthMeasureSpec)
        val h = MeasureSpec.getSize(heightMeasureSpec)
        if (w <= 0 || h <= 0 || contentAspect <= 0f) return
        val viewAspect = w.toFloat() / h.toFloat()
        var outW = w
        var outH = h
        if (contentAspect > viewAspect) {
            // 内容更宽: 以宽度为准, 高度缩小 (上下留黑边)
            outH = (w / contentAspect).toInt().coerceAtLeast(1)
        } else {
            // 内容更高: 以高度为准, 宽度缩小 (左右留黑边)
            outW = (h * contentAspect).toInt().coerceAtLeast(1)
        }
        setMeasuredDimension(outW, outH)
    }

    /** 沉浸式全屏 + fullSensor 自动旋转 */
    private fun applyFullscreenSensor() {
        // 沉浸式全屏: 隐藏状态栏/导航栏, 手势滑出后自动隐藏 (API 19+)
        // 注: View.setSystemUiVisibility 在 API 30 起被 WindowInsetsController 取代,
        //     但仍是公开 API 且向后兼容, 此处保持 minSdk 26 兼容写法。
        @Suppress("DEPRECATION")
        systemUiVisibility = (
            View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                or View.SYSTEM_UI_FLAG_FULLSCREEN
                or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                or View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
            )
        // 锁定单一横屏方向 (非 fullSensor)。
        // 为什么不用 fullSensor: 虚拟屏已经是固定横屏 (2560x1440 orient=0),
        // 若 Activity 跟随传感器翻转, Surface 会反复重建、display.rotation 抖动
        // (实测 270→0→270→180→270), 导致解码器反复 stop/start、配置帧被丢、黑屏数秒。
        // 锁定后 display.rotation 恒为 90, 画面方向稳定。
        (context as? Activity)?.requestedOrientation =
            ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE
    }
}
