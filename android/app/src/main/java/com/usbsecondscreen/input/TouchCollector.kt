package com.usbsecondscreen.input

import android.os.Build
import android.view.MotionEvent
import android.view.View
import com.usbsecondscreen.usb.ProtocolCodec
import com.usbsecondscreen.usb.TouchAction
import com.usbsecondscreen.usb.TouchContact
import com.usbsecondscreen.usb.TouchEvent
import java.util.concurrent.LinkedBlockingQueue

/**
 * USB Second Screen - 触摸输入采集模块。
 *
 * 职责 (见协议 uss_protocol.h: TOUCH_EVENT):
 *  1. 采集 MotionEvent 多点触控, 归一化坐标到 0.0-1.0 (相对显示区域宽高);
 *  2. requestUnbufferedDispatch (任务要求 API 30+ 调用): 触摸事件不做批处理缓冲,
 *     直接派发, 显著降低输入延迟;
 *  3. 最多 10 个触点 (MAX_TOUCH_POINTS, 超出部分截断);
 *  4. 独立发送线程 "uss-input": UI 线程只做采集入队, 网络/USB 发送不阻塞 UI;
 *  5. 输出协议 TouchEvent 格式 (与 windows/transport/protocol_codec.cpp 对称):
 *     [timestamp u64 LE (ns, uptime)][action u8][pointerCount u8][contacts × 20B]
 *     contacts: [id u32][x f32][y f32][pressure f32][size f32], 全部 LE。
 *
 * 线程模型:
 *  - onTouchEvent() 在 UI 线程调用, 只做归一化 + 入队 (O(触点数), 无 I/O);
 *  - 发送线程 "uss-input" 从队列取出完整帧交给 FrameSender (AoaConnection.sendFrame)。
 */
class TouchCollector(
    /** 帧发送出口 (注入 AoaConnection::sendFrame, 便于测试与解耦) */
    private val sender: FrameSender,
) {

    /** 完整 TOUCH_EVENT 帧发送接口 (帧含 3 字节控制帧头) */
    fun interface FrameSender {
        /** @return false = 未连接 / 队列拒绝 */
        fun sendFrame(frame: ByteArray): Boolean
    }

    /** 发送队列容量: 满时丢弃最旧帧 (触摸流追新不追旧) */
    private val queue = LinkedBlockingQueue<ByteArray>(QUEUE_CAPACITY)

    @Volatile
    private var running = true

    /** 独立发送线程: 不占用 UI 线程 */
    private val sendThread = Thread(::sendLoop, THREAD_NAME).apply {
        isDaemon = true
        start()
    }

    /** 累计丢帧数 (队列溢出) */
    @Volatile
    var droppedFrames: Int = 0
        private set

    /**
     * 采集一个触摸事件 (UI 线程调用)。
     *
     * @param view 显示区域视本, 用于归一化坐标与 requestUnbufferedDispatch
     * @param event 系统触摸事件
     * @return true = 事件已消费
     */
    fun onTouchEvent(view: View, event: MotionEvent): Boolean {
        // requestUnbufferedDispatch: 关闭输入批处理缓冲, 事件即时派发 (低延迟)。
        // 任务要求 API 30+ 调用, 故仅在 R 及以上版本启用。
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            view.requestUnbufferedDispatch(event)
        }

        val width = view.width.toFloat()
        val height = view.height.toFloat()
        if (width <= 0f || height <= 0f) return false

        val action = mapAction(event.actionMasked) ?: return false

        // 事件坐标 → 视图本地坐标。
        // dispatchTouchEvent 阶段的事件坐标是窗口坐标 (相对根视图)。FILL 模式下
        // 视图全屏位于 (0,0), 与旧写法 (直接用 getX) 数值一致; FIT (letterbox) 模式下
        // 视图缩小居中, 必须减去视图偏移, 否则触摸系统性偏移 (A7 方案 A 教训)。
        val offsetX = -view.left.toFloat()   // view 在父容器中的位置 (居中时 > 0)
        val offsetY = -view.top.toFloat()

        // 最多 10 个触点, 超出截断 (协议 MAX_TOUCH_POINTS)
        val count = minOf(event.pointerCount, ProtocolCodec.MAX_TOUCH_POINTS)
        val contacts = ArrayList<TouchContact>(count)
        for (i in 0 until count) {
            // 归一化坐标 0.0-1.0: 触点位置 / 显示区域尺寸, 越界钳制
            val x = ((event.getX(i) + offsetX) / width).coerceIn(0f, 1f)
            val y = ((event.getY(i) + offsetY) / height).coerceIn(0f, 1f)
            contacts.add(
                TouchContact(
                    id = event.getPointerId(i),
                    x = x,
                    y = y,
                    pressure = event.getPressure(i).coerceIn(0f, 1f),
                    size = event.getSize(i).coerceIn(0f, 1f),
                )
            )
        }

        // 协议时间戳: ns, 平板 uptime (MotionEvent.eventTime 为 uptime 毫秒)
        val timestampNs = event.eventTime * 1_000_000L
        val touchEvent = TouchEvent(
            timestamp = timestampNs,
            action = action.code,
            actionIndex = event.actionIndex,
            contacts = contacts,
        )

        // 序列化为完整控制帧并入发送队列 (非阻塞 UI)
        enqueue(ProtocolCodec.encodeTouchEvent(touchEvent))
        return true
    }

    /** 停止发送线程 (服务销毁时调用) */
    fun shutdown() {
        running = false
        sendThread.interrupt()
    }

    // ==================== 内部实现 ====================

    /** MotionEvent 动作 → 协议 TouchAction */
    private fun mapAction(actionMasked: Int): TouchAction? = when (actionMasked) {
        MotionEvent.ACTION_DOWN -> TouchAction.DOWN
        MotionEvent.ACTION_UP -> TouchAction.UP
        MotionEvent.ACTION_MOVE -> TouchAction.MOVE
        MotionEvent.ACTION_CANCEL -> TouchAction.CANCEL
        MotionEvent.ACTION_POINTER_DOWN -> TouchAction.POINTER_DOWN
        MotionEvent.ACTION_POINTER_UP -> TouchAction.POINTER_UP
        else -> null
    }

    /** 入队: 队列满时丢弃最旧帧, 保证触摸流贴最新 */
    private fun enqueue(frame: ByteArray) {
        while (!queue.offer(frame)) {
            queue.poll() // 丢弃最旧帧
            droppedFrames++
        }
    }

    /** 发送线程主循环: 出队 → 交给 FrameSender (阻塞等待, 不轮询) */
    private fun sendLoop() {
        while (running) {
            val frame: ByteArray
            try {
                frame = queue.take()
            } catch (e: InterruptedException) {
                continue // shutdown() 触发, 检查 running 退出
            }
            try {
                sender.sendFrame(frame)
            } catch (ignored: Exception) {
                // 发送失败 (连接断开等): 丢弃该帧, 不中断采集
            }
        }
    }

    companion object {
        /** 发送线程名 (服务层"输入线程") */
        private const val THREAD_NAME = "uss-input"

        /** 发送队列容量 */
        private const val QUEUE_CAPACITY = 64
    }
}
