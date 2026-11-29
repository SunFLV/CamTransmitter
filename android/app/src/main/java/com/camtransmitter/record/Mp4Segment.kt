package com.camtransmitter.record

import android.annotation.SuppressLint
import android.media.MediaCodec
import android.media.MediaFormat
import android.media.MediaMuxer
import android.os.ParcelFileDescriptor
import android.util.Log
import com.camtransmitter.encode.VideoCodec
import com.camtransmitter.transport.EncoderConfig
import java.nio.ByteBuffer

/**
 * 一个正在写的 MP4。
 *
 * **只由录制线程碰**（`VideoRecorder` 的 `"video-record"`），这里不加任何锁：
 * `MediaMuxer` 不是线程安全的，把「谁碰它」限制成一个线程比加锁更可靠。
 *
 * 它只做**封装**：把编码器已经产出的 Annex-B 帧按 MP4 的规矩装进容器，
 * 一帧都不重编。这也是这个功能存在的前提（用户要的就是别为录制再编一次）。
 */
@SuppressLint("NewApi") // MediaMuxer(FileDescriptor, …) 是 API 26；调用方按 API 29 挡过
internal class Mp4Segment private constructor(
    private val store: MediaStoreVideoStore,
    private val uri: android.net.Uri,
    private val pfd: ParcelFileDescriptor,
    private val muxer: MediaMuxer,
    private val track: Int,
    val displayName: String,
    private val openCodec: VideoCodec,
    private val openWidth: Int,
    private val openHeight: Int,
    private val openHdr: Boolean,
    private val openCsd: ByteArray,
) {

    /** 这一段已经写进去的样本数。0 的时候不能调 `muxer.stop()`（会抛）。 */
    var samples = 0
        private set

    private var basePtsUs = -1L
    private var lastPtsUs = Long.MIN_VALUE

    /**
     * 这一帧还能不能写进当前文件。
     *
     * 编码配置一变（分辨率 / 帧率 / HDR / 换镜头），MP4 的轨道格式就固定不住了 ——
     * `MediaMuxer` 的 `addTrack` 只认第一次。所以调用方发现 `false` 就收掉这一段、
     * 等下一个关键帧开新文件。**码率不参与比较**：它是热更新，不该把片子切成两段。
     */
    fun matches(c: EncoderConfig): Boolean {
        val csd = c.csd ?: return false
        if (c.codec != openCodec || c.width != openWidth || c.height != openHeight) return false
        if (c.hdr != openHdr) return false
        // 同一编码器实例的 csd 数组不会换；换了才比内容（一次重建只会比一次）
        return csd === openCsd || csd.contentEquals(openCsd)
    }

    /**
     * 写一个样本。
     *
     * PTS 归一化到「本段第一帧 = 0」：每个文件都从 0 开始，播放器/相册才不会显示
     * 一个从机器开机算起的离谱起点。万一编码器给出非单调的 PTS（理论上没有 B 帧就不会），
     * 夹到上一帧 +1µs —— 丢掉的话这一段就有一个洞，夹一下最多是时间戳略挤。
     */
    fun write(data: ByteArray, size: Int, ptsUs: Long, isKeyFrame: Boolean) {
        if (basePtsUs < 0) basePtsUs = ptsUs
        var pts = ptsUs - basePtsUs
        if (pts <= lastPtsUs) pts = lastPtsUs + 1

        val info = MediaCodec.BufferInfo().apply {
            set(0, size, pts, if (isKeyFrame) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0)
        }
        muxer.writeSampleData(track, ByteBuffer.wrap(data, 0, size), info)
        lastPtsUs = pts
        samples++
    }

    /**
     * 正常收尾：stop → release → close fd → 发布。
     *
     * @return 发布成功的文件名；null = 这一段没留下来（一个样本都没写，或发布失败，行已删）。
     */
    fun finish(): String? {
        var usable = samples > 0
        if (usable) {
            try {
                muxer.stop()
            } catch (e: Exception) {
                // 磁盘满、行被别的程序删掉……都到这里。文件已经不可信，删行。
                Log.e(TAG, "停止 muxer 失败：${e.javaClass.simpleName}: ${e.message}")
                usable = false
            }
        }
        releaseQuietly()
        if (!usable) {
            store.discard(uri)
            return null
        }
        return if (store.publish(uri)) {
            Log.i(TAG, "已保存 $displayName（$samples 帧）")
            displayName
        } else {
            store.discard(uri)
            null
        }
    }

    /** 出错/放弃时用：什么都不抛，保证 fd 和 pending 行都不漏。 */
    fun abort() {
        releaseQuietly()
        store.discard(uri)
    }

    private fun releaseQuietly() {
        try {
            muxer.release()
        } catch (_: Exception) {
        }
        try {
            pfd.close()
        } catch (_: Exception) {
        }
    }

    companion object {
        private const val TAG = "Mp4Segment"

        /**
         * 开一段。**顺序不能改**：
         * insert 行 → 建 muxer → 轨道格式（含 csd）→ addTrack → setOrientationHint → start。
         *
         * 方向必须在 `start()` 之前设，轨道格式也是 —— `MediaMuxer` 一旦开始写就不再接受修改。
         *
         * @return null = 这一段开不了（相册写入被拒、csd 不完整、muxer 不认这个格式）。
         *         调用方按「录制失败」处理，**绝不能因此影响推流**。
         */
        fun open(
            store: MediaStoreVideoStore,
            displayName: String,
            orientationHint: Int,
            config: EncoderConfig,
        ): Mp4Segment? {
            val csd = config.csd ?: return null
            if (config.width <= 0 || config.height <= 0) return null

            val pending = store.createPending(displayName) ?: return null
            var muxer: MediaMuxer? = null
            try {
                muxer = MediaMuxer(
                    pending.pfd.fileDescriptor,
                    MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4,
                )
                // 首选编码器自己的 outputFormat（原样的 csd 缓冲区和 profile/level/色彩）。
                // 手搓一个只在还没收到 outputFormat 时兜底 —— 这台机器上 HEVC 手搓必坏：
                // 塞进 csd-0 的 84 字节它就是不认，照样收 500 多帧，直到 `stop()` 才回 -1007
                // （`MPEG4Writer: Missing codec specific data`）。H.264 手搓也得把 SPS、PPS
                // **分成 csd-0 / csd-1 两个 buf**，合并成一整块是同样的静默失败。
                val format = config.mediaFormat?.let { MediaFormat(it) }
                    ?: MediaFormat.createVideoFormat(
                        config.codec.mime,
                        config.width,
                        config.height,
                    ).apply {
                        val chunks = config.csdChunks.ifEmpty { listOf(csd) }
                        chunks.forEachIndexed { i, chunk ->
                            setByteBuffer("csd-$i", directBuffer(chunk))
                        }
                    }
                if (config.hdr) applyHdrColor(format)
                Log.i(
                    TAG,
                    "轨道格式：mime=${format.getString(MediaFormat.KEY_MIME)} " +
                        "${format.getInteger(MediaFormat.KEY_WIDTH)}x" +
                        "${format.getInteger(MediaFormat.KEY_HEIGHT)} " +
                        "csd0=${format.getByteBuffer("csd-0")?.remaining()} " +
                        "csd1=${format.getByteBuffer("csd-1")?.remaining()}",
                )
                val track = muxer.addTrack(format)
                muxer.setOrientationHint(orientationHint)
                muxer.start()
                return Mp4Segment(
                    store = store,
                    uri = pending.uri,
                    pfd = pending.pfd,
                    muxer = muxer,
                    track = track,
                    displayName = displayName,
                    openCodec = config.codec,
                    openWidth = config.width,
                    openHeight = config.height,
                    openHdr = config.hdr,
                    openCsd = csd,
                )
            } catch (e: Exception) {
                Log.e(TAG, "开新段失败：${e.javaClass.simpleName}: ${e.message}")
                try {
                    muxer?.release()
                } catch (_: Exception) {
                }
                try {
                    pending.pfd.close()
                } catch (_: Exception) {
                }
                store.discard(pending.uri)
                return null
            }
        }

        /**
         * 把 Annex-B 配置拷进直连缓冲区（见 `open()` 里的注释：muxer 只认直连的）。
         * 复制后 `flip()` 到「position=0、limit=长度」，和 MediaCodec 交出来的 csd 形态一致。
         */
        private fun directBuffer(bytes: ByteArray): ByteBuffer =
            ByteBuffer.allocateDirect(bytes.size).apply {
                put(bytes)
                flip()
            }

        /**
         * HDR 的色彩三件套，和 `VideoEncoder.applyHdrColor` 必须完全一致。
         *
         * 少了它们，相册/播放器会把一部 HLG 片子当成 SDR 播 —— 画面发灰、高光糊成一片。
         * HEVC 的 profile 由 SPS 自带，这里不用重复声明。
         */
        private fun applyHdrColor(format: MediaFormat) {
            format.setInteger(
                MediaFormat.KEY_COLOR_STANDARD,
                MediaFormat.COLOR_STANDARD_BT2020,
            )
            format.setInteger(
                MediaFormat.KEY_COLOR_TRANSFER,
                MediaFormat.COLOR_TRANSFER_HLG,
            )
            format.setInteger(
                MediaFormat.KEY_COLOR_RANGE,
                MediaFormat.COLOR_RANGE_LIMITED,
            )
        }
    }
}
