package com.usbsecondscreen.display

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.util.AttributeSet
import android.view.View

/**
 * 鼠标指针叠加层。
 *
 * 为什么需要它:
 *   DXGI Desktop Duplication 的 AcquireNextFrame 返回的桌面图像**不含鼠标指针**
 *   (API 的文档化行为)。PC 端通过 CURSOR_POS 消息上报指针坐标, 这里负责绘制。
 *
 * 为什么画在 Android 端而不是 PC 端:
 *   在 PC 端用 GPU 合成指针需要每帧把整屏复制到一张可渲染纹理
 *   (2560x1440 = 14.7MB/帧, 60fps 约 884MB/s 显存带宽), 实测会把帧率
 *   拖到 6fps。Android 端只是一个 32dp 的 View, 开销可忽略。
 *
 * 坐标换算:
 *   PC 上报的是视频画面内的像素坐标 (0..videoWidth), 这里按 View 的实际尺寸
 *   做等比映射, 保证指针位置与画面内容严格对应。
 *
 * 绘制:
 *   用 Path 画一个标准箭头光标 (白色填充 + 黑色描边), 保证在任何背景上都可见。
 *   不用系统资源位图, 避免不同 Android 版本光标样式不一致。
 */
class CursorOverlayView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyleAttr: Int = 0
) : View(context, attrs, defStyleAttr) {

    /** PC 上报的视频画面尺寸 (由 setVideoSize 设置, 用于坐标映射) */
    private var videoWidth = 0
    private var videoHeight = 0

    /** 指针在视频画面内的像素坐标 */
    private var cursorX = 0f
    private var cursorY = 0f

    /**
     * 指针可见性 (带去抖)。
     *
     * 为什么要去抖: DXGI 的 PointerPosition.Visible 在指针形状变化、
     * 鼠标移过窗口边缘、或桌面切换时会短暂抖动 (实测 vis 在 true/false 间
     * 快速跳变)。若直接按每帧的值显示/隐藏, 光标就会"闪烁"。
     * 因此只有连续 N 帧的 visible 与新值一致时才真正切换状态。
     */
    private var cursorVisible = false
    private var pendingVisible = false
    private var visibleVoteCount = 0
    private val visibleDebounceFrames = 4   // 约 67ms @60fps, 足够滤除抖动又不明显延迟

    /** 指针绘制尺寸 (dp), 固定值。所有状态下大小一致 */
    private val cursorSizeDp = 20f

    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
        color = Color.WHITE
    }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        color = Color.BLACK
        strokeWidth = 2.5f
        strokeJoin = Paint.Join.ROUND
    }

    /** 标准箭头光标的归一化路径 (0..1 坐标, 原点在指针热点左上角) */
    private val cursorPath = Path().apply {
        moveTo(0f, 0f)
        lineTo(0f, 0.78f)
        lineTo(0.20f, 0.60f)
        lineTo(0.34f, 0.92f)
        lineTo(0.46f, 0.86f)
        lineTo(0.32f, 0.55f)
        lineTo(0.55f, 0.55f)
        close()
    }

    /** 设置视频画面尺寸 (分辨率变化时由 ScreenService 调用) */
    fun setVideoSize(width: Int, height: Int) {
        if (width > 0 && height > 0 && (width != videoWidth || height != videoHeight)) {
            videoWidth = width
            videoHeight = height
            invalidate()
        }
    }

    /**
     * 更新指针状态。
     * @param x       视频画面内的像素 X
     * @param y       视频画面内的像素 Y
     * @param visible 是否可见
     */
    fun updateCursor(x: Int, y: Int, visible: Boolean) {
        // 可见性去抖: 只有连续 N 帧一致才切换, 滤除 vis 抖动导致的闪烁
        if (visible == pendingVisible) {
            visibleVoteCount++
        } else {
            pendingVisible = visible
            visibleVoteCount = 1
        }
        val newVisible = if (visibleVoteCount >= visibleDebounceFrames) {
            pendingVisible
        } else {
            cursorVisible   // 未达阈值: 保持原状态
        }

        // 只在真正变化时重绘, 避免无谓的 invalidate
        if (cursorX == x.toFloat() && cursorY == y.toFloat() &&
            cursorVisible == newVisible) {
            return
        }
        cursorX = x.toFloat()
        cursorY = y.toFloat()
        cursorVisible = newVisible
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        if (!cursorVisible || videoWidth <= 0 || videoHeight <= 0) {
            return
        }

        // 视频画面 -> View 坐标映射。
        //
        // 【必须非等比拉伸】VideoSurfaceView 是 match_parent 全屏 SurfaceView,
        // MediaCodec 直接把解码帧铺满整个 Surface (没有 onMeasure/letterbox),
        // 因此视频被**拉伸填满**屏幕, X/Y 缩放比不同。
        // 早期这里按"等比缩放居中"换算, 导致指针出现系统性偏移 (实测)。
        val viewW = width.toFloat()
        val viewH = height.toFloat()
        if (viewW <= 0f || viewH <= 0f) {
            return
        }
        val scaleX = viewW / videoWidth
        val scaleY = viewH / videoHeight

        val px = cursorX * scaleX
        val py = cursorY * scaleY
        if (px < -100f || py < -100f || px > viewW + 100f || py > viewH + 100f) {
            return   // 指针已移出可视范围
        }

        val size = cursorSizeDp * resources.displayMetrics.density

        canvas.save()
        canvas.translate(px, py)
        canvas.scale(size, size)

        // 描边要按缩放反向补偿, 否则会被放大成粗黑边
        strokePaint.strokeWidth = 2.5f / size
        canvas.drawPath(cursorPath, fillPaint)
        canvas.drawPath(cursorPath, strokePaint)

        canvas.restore()
    }
}
