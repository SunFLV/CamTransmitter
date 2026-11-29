package com.camtransmitter.record

import android.annotation.SuppressLint
import android.content.Context
import android.os.Process
import android.util.Log
import com.camtransmitter.transport.EncoderConfig
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

/**
 * 「保存视频到相册」的执行者：**编码器输出的第三个 sink**。
 *
 * ```
 * 相机 → MediaCodec ─┬─ TCP ─► PC
 *                    ├─ RTMP ─► 局域网
 *                    └─ 这里 ─► MediaStore（相册）
 * ```
 *
 * 设计上只有两条硬性要求：
 *
 * 1. **绝不二次编码。** 收进来的就是编码器已经产出的那一份 Annex-B，
 *    [Mp4Segment] 只负责装进 MP4 容器。CPU 成本约等于一次磁盘写。
 * 2. **绝不给编码器线程添堵。** [offerFrame] 跑在 `"video-drain"` 上，只入队、不阻塞；
 *    真正的 IO 全在 `"video-record"` 线程。队列满了宁可丢帧（并从下一个关键帧恢复），
 *    也不反压 —— 录制跟不上是录制自己的事，推流不能受牵连。
 *
 * **失败只影响录制**：任何异常都在这个线程里收成一条 [RecordingStatus.error]，
 * 不会冒到 `video-drain`，更不会让流水线停掉。
 *
 * ⚠️ 传给 [offerFrame] 的 `data` 是编码器每帧新建的 `ByteArray`（`VideoEncoder.handleOutputBuffer`），
 * 引用可以共享。**将来若改成复用输出缓冲，这里必须改成拷贝**，否则录出来的片子会花。
 */
@SuppressLint("NewApi") // MediaStore 分区存储路径，调用方按 API 29+ 挡过
class VideoRecorder(
    context: Context,
    /** 当前相机的方向信息；冷重建时由流水线更新。 */
    private val source: () -> RecordSource?,
    /** 当前屏幕旋转（`Surface.ROTATION_*`），开每一段时读一次。 */
    private val displayRotation: () -> Int,
    private val listener: (RecordingStatus) -> Unit,
) {

    private class Frame(
        val data: ByteArray,
        val size: Int,
        val ptsUs: Long,
        val key: Boolean,
        /** 这一帧所属编码器实例的配置快照，见类注释里的排队顺序说明。 */
        val config: EncoderConfig,
    )

    companion object {
        private const val TAG = "VideoRecorder"

        /** 队列上限：32 帧 ≈ 1 秒（30fps）。 */
        private const val MAX_FRAMES = 32

        /** 字节上限：4K 关键帧可能有几 MB，光按帧数兜不住内存。 */
        private const val MAX_BYTES = 32L * 1024 * 1024

        private const val WAIT_MS = 200L
    }

    private val store = MediaStoreVideoStore(context)

    /**
     * 单生产者（`video-drain`）/ 单消费者（`video-record`）。
     *
     * FIFO 这一点是正确性的前提：`StreamPipeline.attachLocked` 是**先停旧编码器、
     * 再建新编码器**的，所以旧格式的帧一定排在新格式的帧前面，队列里不会新旧交错。
     */
    private val queue = ArrayBlockingQueue<Frame>(MAX_FRAMES)

    private val queuedBytes = AtomicLong(0)
    private val droppedFrames = AtomicLong(0)
    private val dropUntilKeyFrame = AtomicBoolean(false)
    private val accepting = AtomicBoolean(true)
    private val stopping = AtomicBoolean(false)

    private var thread: Thread? = null

    // ---- 以下只在录制线程上读写 ----
    private var segment: Mp4Segment? = null
    private var completed = 0
    private var nameSeq = 0
    private var fatal: String? = null

    fun start() {
        check(thread == null) { "录制器已经启动过了" }
        thread = Thread(::loop, "video-record").apply {
            isDaemon = true
            start()
        }
    }

    /**
     * 编码器线程上的入口：**只入队**。
     *
     * 队列满时清空积压、丢到下一个关键帧 —— 录出来的 MP4 会有一个洞，
     * 但从 IDR 重新接上仍然可解码；反过来（阻塞等 IO）会把 PC 和 RTMP 一起拖住，
     * 那是绝对不能接受的。
     */
    fun offerFrame(
        data: ByteArray,
        size: Int,
        ptsUs: Long,
        isKeyFrame: Boolean,
        config: EncoderConfig,
    ) {
        if (!accepting.get()) return

        if (dropUntilKeyFrame.get()) {
            if (!isKeyFrame) {
                droppedFrames.incrementAndGet()
                return
            }
            dropUntilKeyFrame.set(false)
        }

        if (queuedBytes.get() + size > MAX_BYTES) {
            val n = dropBacklog()
            droppedFrames.addAndGet(n.toLong())
            Log.w(TAG, "积压超过 $MAX_BYTES 字节，丢掉 $n 帧，等下一个关键帧")
            if (!isKeyFrame) {
                droppedFrames.incrementAndGet()
                dropUntilKeyFrame.set(true)
                return
            }
        }

        val frame = Frame(data, size, ptsUs, isKeyFrame, config)
        if (!queue.offer(frame)) {
            val n = dropBacklog()
            droppedFrames.addAndGet(n.toLong())
            if (!isKeyFrame) {
                droppedFrames.incrementAndGet()
                dropUntilKeyFrame.set(true)
                return
            }
            if (!queue.offer(frame)) {
                droppedFrames.incrementAndGet()
                dropUntilKeyFrame.set(true)
                return
            }
        }
        queuedBytes.addAndGet(size.toLong())
    }

    /** 用户中途关掉：通知收尾就返回，不卡流水线线程。 */
    fun stopAsync() {
        accepting.set(false)
        stopping.set(true)
    }

    /**
     * 停推流时用：等录制线程把队列里剩下的帧写完、把 MP4 发布出去。
     *
     * 队列最多 32 帧，常规几百毫秒就收完了。join 超时只记日志 ——
     * 残留的 pending 行由下次启动的清理兜底，**绝不为了等它把主线程卡死**。
     */
    fun stopAndWait(timeoutMs: Long) {
        accepting.set(false)
        stopping.set(true)
        val t = thread
        if (t == null) return
        try {
            t.join(timeoutMs)
            if (t.isAlive) Log.w(TAG, "录制线程 ${timeoutMs}ms 内没退完，交给下次启动清理")
        } catch (e: InterruptedException) {
            Thread.currentThread().interrupt()
        }
    }

    // ---- 以下只在录制线程上跑 ----

    private fun loop() {
        Process.setThreadPriority(Process.THREAD_PRIORITY_BACKGROUND)
        emit()
        try {
            while (fatal == null) {
                val frame = queue.poll(WAIT_MS, TimeUnit.MILLISECONDS)
                if (frame == null) {
                    if (stopping.get()) break
                    continue
                }
                queuedBytes.addAndGet(-frame.size.toLong())
                try {
                    process(frame)
                } catch (e: Exception) {
                    fail("录制异常：${e.javaClass.simpleName}: ${e.message}")
                }
            }
        } catch (e: InterruptedException) {
            // stopAndWait 的超时打断 / JVM 收尾。按正常路径把当前那段收好。
        } finally {
            accepting.set(false)
            finishSegment()
            emit()
        }
    }

    private fun process(f: Frame) {
        val cfg = f.config
        // csd 还没到（编码器刚起来）或者尺寸无效 —— 等下一帧，绝不建空文件
        if (cfg.csd == null || cfg.width <= 0 || cfg.height <= 0) return

        var seg = segment
        if (seg != null && !seg.matches(cfg)) {
            // 分辨率/帧率/HDR 变了：轨道格式固定不住，收段等新的关键帧
            finishSegment()
            seg = null
        }
        if (seg == null) {
            // 一段必须从 IDR 开始，否则解码器开头就是一片花
            if (!f.key) return
            val hint = (source() ?: RecordSource(0, frontFacing = false))
                .orientationHint(displayRotation())
            val opened = Mp4Segment.open(store, nextName(), hint, cfg)
            if (opened == null) {
                fail("无法在相册里创建文件")
                return
            }
            Log.i(
                TAG,
                "开始新的一段 ${opened.displayName}：${cfg.width}x${cfg.height} " +
                    "${cfg.codec.label} hdr=${cfg.hdr} 方向=${hint}°",
            )
            segment = opened
            seg = opened
            emit()
        }

        try {
            seg.write(f.data, f.size, f.ptsUs, f.key)
        } catch (e: Exception) {
            // 磁盘满 / 行被删。已写进去的尽量保住，然后停掉录制（推流继续）。
            Log.e(TAG, "写样本失败：${e.javaClass.simpleName}: ${e.message}")
            finishSegment()
            fail("写入相册失败：${e.message}")
        }
    }

    private fun finishSegment() {
        val seg = segment ?: return
        segment = null
        val name = seg.finish()
        if (name != null) completed++
        emit()
    }

    private fun fail(message: String) {
        if (fatal == null) {
            fatal = message
            Log.e(TAG, message)
            val n = dropBacklog()
            if (n > 0) Log.w(TAG, "清掉积压 $n 帧")
        }
        stopping.set(true)
    }

    private fun dropBacklog(): Int {
        var n = 0
        while (true) {
            val f = queue.poll() ?: break
            queuedBytes.addAndGet(-f.size.toLong())
            n++
        }
        return n
    }

    private fun emit() {
        listener(
            RecordingStatus(
                enabled = fatal == null && !stopping.get(),
                segmentOpen = segment != null,
                fileName = segment?.displayName,
                segmentsCompleted = completed,
                droppedFrames = droppedFrames.get(),
                error = fatal,
            ),
        )
    }

    private fun nextName(): String {
        val ts = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(Date())
        nameSeq++
        // 同一秒里分段（连续改两次分辨率）也不能重名；MediaProvider 会再加 "(1)"，那就更难认了
        val suffix = if (nameSeq == 1) "" else "_$nameSeq"
        return "${MediaStoreVideoStore.NAME_PREFIX}${ts}${suffix}.mp4"
    }
}
