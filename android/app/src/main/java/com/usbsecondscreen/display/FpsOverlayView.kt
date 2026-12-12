package com.usbsecondscreen.display

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Typeface
import android.util.AttributeSet
import android.view.View
import java.util.Locale

/**
 * 实时帧率角标 (v0.4 阶段零新增)。
 *
 * 显示最近 1 秒窗口内已渲染的解码帧数, 由 ScreenService 在解码线程回调
 * [onFpsUpdate] 后 post 到主线程更新。纯端侧统计, 零协议改动。
 *
 * 绘制用自绘 (Paint + 圆角底) 而非 TextView, 避免每秒字符串变化触发
 * measure/layout 全量重排; invalidate 只影响本 View。
 */
class FpsOverlayView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : View(context, attrs) {

    private val bgPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = -0x67000000  // 半透明黑 (0x99000000)
        style = Paint.Style.FILL
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.argb(220, 144, 238, 144) // 浅绿, 与白色光标/黄色 FPS 测试窗区分
        textSize = resources.displayMetrics.density * 14
        typeface = Typeface.MONOSPACE
    }
    private val bgRect = RectF()

    @Volatile
    private var fpsText: String = ""

    /** 解码线程回调: fps = 最近 1 秒渲染帧数; -1 表示流已断开, 清空显示 */
    fun onFpsUpdate(fps: Int) {
        val next = if (fps >= 0) String.format(Locale.US, "%d fps", fps) else ""
        if (next == fpsText) return
        fpsText = next
        post { invalidate() }
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        if (fpsText.isEmpty()) return
        val pad = resources.displayMetrics.density * 6
        val w = textPaint.measureText(fpsText) + pad * 2
        val h = textPaint.textSize + pad * 1.4f
        bgRect.set(0f, 0f, w, h)
        canvas.drawRoundRect(bgRect, h / 2, h / 2, bgPaint)
        canvas.drawText(fpsText, pad, pad - textPaint.ascent(), textPaint)
    }

    /** 计算角标自身需要的宽高 (父布局 wrap_content) */
    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val pad = resources.displayMetrics.density * 6
        val w = (textPaint.measureText(fpsText.ifEmpty { "000 fps" }) + pad * 2).toInt()
        val h = ((textPaint.textSize + pad * 1.4f).toInt())
        setMeasuredDimension(
            resolveSize(w, widthMeasureSpec),
            resolveSize(h, heightMeasureSpec),
        )
    }
}
