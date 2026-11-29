package com.camtransmitter.encode

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.util.Log
import android.view.Surface
import com.camtransmitter.settings.CameraCapabilities
import com.camtransmitter.settings.StreamSettings
import java.nio.ByteBuffer

/**
 * Surface 输入的硬编码器（零拷贝路径）。
 *
 * 相机把帧直接写进 [inputSurface]，中间不经过 CPU —— 这段 Surface 就是 MediaCodec
 * 的输入面，由相机侧的 gralloc buffer 直接喂给编码器。
 *
 * ## 支持两档，按 [StreamSettings.hdr] 选
 *
 * | 请求 | 编码器 | 颜色 | 相机侧动态范围档位 |
 * |---|---|---|---|
 * | SDR | H.264 High | BT.709 | 不设置（STANDARD） |
 * | HDR | HEVC Main10 | BT.2020 + HLG | `HLG10` |
 *
 * ## 为什么带一套降级链
 *
 * 这台设备（小米 17 Pro / SM8850）的编解码器能力**静态查不出来**：Qualcomm 的
 * `media_codecs_canoe_v1.xml` 全文件 0 条 profile 声明，Codec2 组件是运行时才上报的。
 * 真机探针（见 [com.camtransmitter.diag.HdrProbe]）的结论是：**HLG10 可用且确实是 10-bit**，
 * **HDR10(PQ) 被相机拒绝**。所以降级链是这个顺序，不是计划里写的 HDR10 打头。
 *
 * 但「这台设备能跑」不等于「每台设备都能跑」，而 `MediaCodec.configure` 失败是要抛异常的 ——
 * 一次 HDR 请求配不起来就把整条流水线带崩，用户看到的是「点了 HDR 就崩」。
 * 所以这里按链逐个试：**HDR 挂了就退回 SDR H.264 保住流**，然后用 [appliedHdr]
 * 把真实生效的值告诉上层（上层据此把它折回 `active` —— 状态里绝不能写没生效的东西）。
 *
 * ## SPS/PPS 不再拼进 IDR
 *
 * **SPS/PPS 不拼进 IDR 的 payload**，而是单独交出去（[csd]）。这是协议要求：
 * 协议模式下配置要作为独立的 `type=1` 包发送（PC 端在收到它之前不解码），
 * 裸流模式下由 `FrameSender` 在 IDR 前重新拼回去 —— 拼回去的字节序列与拆分前
 * **逐字节一致**，所以 `ffplay` 的行为完全不受影响。
 *
 * 注意这个类不持有相机，也不知道传输层。它只负责「给我一个 Surface，我给你 Annex-B 帧」。
 */
class VideoEncoder(
    private val settings: StreamSettings,
    private val onFrame: (data: ByteArray, size: Int, ptsUs: Long, isKeyFrame: Boolean) -> Unit,
) {

    companion object {
        private const val TAG = "VideoEncoder"
        private const val DEQUEUE_TIMEOUT_US = 10_000L

        /** 静止画面时让编码器重复上一帧，避免码流彻底断掉导致 PC 端判定连接超时。 */
        private const val REPEAT_FRAME_AFTER_US = 100_000L
    }

    /**
     * 一档编码规格。降级链就是它的有序列表。
     *
     * [dynamicRange] 非 null 时，相机的**编码器输出面**要一起声明这个档位
     * （`OutputConfiguration.setDynamicRangeProfile`）—— 只设编码器侧、不告诉相机，
     * 相机就会按 SDR 采，出来的 HLG 码流里装的其实是 SDR 数据。画面上看不出来，
     * 要 ffprobe 才发现，是最难查的一类谎话。
     */
    private data class Variant(
        val codec: VideoCodec,
        val hdr: Boolean,
        val dynamicRange: Long?,
        val label: String,
    )

    private var codec: MediaCodec? = null
    private var drainThread: Thread? = null
    private var variant: Variant? = null

    @Volatile
    private var running = false

    /**
     * SPS/PPS（Annex-B），来自配置缓冲或 outputFormat 的 csd-0..csd-N。
     *
     * 传输层会读它（RAW 模式每个 IDR 前要重新插入），所以是 volatile 的 ——
     * 写在 drain 线程上，读在 accept/客户端线程上。
     */
    @Volatile
    var csd: ByteArray? = null
        private set

    /**
     * 同一份配置，但保持编码器**分块**交出来的样子（`csd-0`、`csd-1`…）。
     *
     * 只有相册录制用：[csd] 拼好的数组是给传输层往 IDR 前面插的，而 `MediaMuxer`
     * 要的是**分块的** —— H.264 的 `csd-0`（SPS）和 `csd-1`（PPS）各一个 buf，它才会
     * 在 native 侧拼出 `avcC`；只给一个合并的 buf，它**不报错却也不写 avcC**，
     * 直到 `stop()` 才抛出 -1007（logcat：`MPEG4Writer: Missing codec specific data`）。
     *
     * 配置缓冲那条路给的是已经拼好的一个 blob，这里按 Annex-B 起始码重新切回 NAL 单元。
     */
    @Volatile
    var csdChunks: List<ByteArray> = emptyList()
        private set

    /**
     * 编码器自己的 `outputFormat` 副本，只有相册录制用。
     *
     * `MediaMuxer.addTrack` 最认这个：它带着编码器原样的 csd 缓冲区，以及 profile、level、
     * 色彩这些我们手搓不出来的键。H.264 手搓还勉强能用（csd-0/csd-1 分开塞），
     * **HEVC 手搓在这台机器上直接是「Missing codec specific data」** —— 所以优先用它，
     * 手搓只作为还没收到 outputFormat 时的兜底。
     */
    @Volatile
    var outputFormat: MediaFormat? = null
        private set

    /**
     * 捕获到（或换掉了）SPS/PPS 时回调，跑在 drain 线程上。
     *
     * 协议模式靠它决定什么时候补发一个 `type=1` 配置包。设成可变的而不是构造参数，
     * 是因为 [VideoEncoder] 的构造点不关心协议层，让调用方按需挂。
     */
    @Volatile
    var onCsd: ((ByteArray) -> Unit)? = null

    /** 交给相机会话使用的输入面。必须在 [start] 返回 true 之后才能取。 */
    var inputSurface: Surface? = null
        private set

    /** 真正起来的编码格式。只读，**不是**请求的那个 —— 见 [appliedHdr]。 */
    val appliedCodec: VideoCodec get() = variant?.codec ?: VideoCodec.H264

    /**
     * 这个编码器实例自己的设置（尺寸/帧率/码率）。
     *
     * **不要拿 pipeline 的 `active` 代替它。** 重建时 `active` 要等 [start] 返回之后
     * 才被更新，而新编码器的第一批输出可能已经跑出来了 —— 那段时间里 `active`
     * 还是上一代的尺寸。传输层每帧要打 `onMetaData`，读这里才是和 CSD 同代的真值。
     */
    val appliedSettings: StreamSettings get() = settings

    /**
     * 真正生效的 HDR 状态。
     *
     * **这是「设置里的 hdr 到底是不是真的」的唯一答案。** 降级链退到 SDR 时它是 false，
     * 调用方必须拿它覆盖掉请求值再广播 —— 否则 PC 面板会显示 HDR 已开而码流是 8-bit。
     */
    val appliedHdr: Boolean get() = variant?.hdr ?: false

    /** 相机会话的编码器输出面该声明的动态范围档位；SDR 时为 null。 */
    val dynamicRangeProfile: Long? get() = variant?.dynamicRange

    val isRunning: Boolean get() = running

    /**
     * 建编码器。按 [planFor] 的顺序逐个试，第一个配起来的就用它。
     *
     * @return false = 所有档位都没起来，**编码器已经收拾干净**，调用方该把整条流水线收掉。
     *         不抛异常：失败在这里是完全预期的一条路径（设备能力不可静态判定），
     *         用返回值表达比用异常清楚。
     */
    fun start(): Boolean {
        check(codec == null) { "编码器已经在运行了" }

        for (v in planFor(settings.hdr)) {
            val c = try {
                configure(v)
            } catch (e: Exception) {
                Log.w(TAG, "档位「${v.label}」配不起来，试下一档：${e.javaClass.simpleName}: ${e.message}")
                continue
            }
            variant = v
            codec = c
            running = true
            drainThread = Thread(::drainLoop, "video-drain").apply { start() }

            if (v.hdr != settings.hdr) {
                // 请求 HDR 却起来了 SDR —— 必须留一条显眼的日志。
                // 界面上看不出区别（HDR 和 SDR 的画面差异很小），只有码流能证明。
                Log.w(TAG, "请求 hdr=${settings.hdr}，实际降级到「${v.label}」")
            }
            Log.i(
                TAG,
                "编码器已启动 ${settings.width}x${settings.height}@${settings.fps} " +
                    "${settings.bitrate / 1000}kbps 档位=「${v.label}」" +
                    "动态范围=${v.dynamicRange ?: "STANDARD"}",
            )
            return true
        }

        Log.e(TAG, "所有编码档位都配不起来，hdr=${settings.hdr}")
        return false
    }

    /**
     * 降级链。
     *
     * - 请求 SDR：只有一档，没有任何退路可言（它本来就是基线）。
     * - 请求 HDR：**HLG10 → SDR H.264**。HDR10(PQ) 不在链上 —— 真机探针里它被相机拒了，
     *   留在链上只是每次多花一次注定失败的会话尝试。API < 33 时相机没法被告知档位
     *   （没有 `setDynamicRangeProfile`），出来的会是「HLG 标记的 SDR 数据」，所以直接不给 HDR。
     */
    private fun planFor(hdr: Boolean): List<Variant> {
        val sdr = Variant(VideoCodec.H264, hdr = false, dynamicRange = null, label = "SDR H.264")
        if (!hdr) return listOf(sdr)

        if (Build.VERSION.SDK_INT < 33) {
            Log.w(TAG, "API ${Build.VERSION.SDK_INT} < 33，相机不支持动态范围档位，HDR 不可用")
            return listOf(sdr)
        }
        return listOf(
            Variant(
                VideoCodec.HEVC,
                hdr = true,
                dynamicRange = CameraCapabilities.HLG10,
                label = "HDR HLG10",
            ),
            sdr,
        )
    }

    /** 建一个 MediaCodec 并 start。**任何一步失败都抛异常**，由 [start] 捕获后换下一档。 */
    private fun configure(v: Variant): MediaCodec {
        val format = MediaFormat.createVideoFormat(v.codec.mime, settings.width, settings.height).apply {
            setInteger(
                MediaFormat.KEY_COLOR_FORMAT,
                MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface,
            )
            setInteger(MediaFormat.KEY_BIT_RATE, settings.bitrate)
            setInteger(MediaFormat.KEY_FRAME_RATE, settings.fps)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1) // 秒
            setInteger(
                MediaFormat.KEY_BITRATE_MODE,
                MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR,
            )
            setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, REPEAT_FRAME_AFTER_US)

            if (v.hdr) applyHdrColor(this)
        }

        val c = MediaCodec.createEncoderByType(v.codec.mime)

        // 低延迟模式能显著减少编码器内部的帧缓冲，但不是所有编码器都支持，
        // 所以必须先查能力再设，否则 configure 会直接抛异常。
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val caps = c.codecInfo.getCapabilitiesForType(v.codec.mime)
            if (caps.isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency)) {
                format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                Log.i(TAG, "已启用 low-latency 模式")
            } else {
                Log.w(TAG, "该设备编码器不支持 FEATURE_LowLatency，跳过（延迟会略高）")
            }
        }

        try {
            c.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            // createInputSurface() 必须在 start() 之前调用，否则抛 IllegalStateException
            inputSurface = c.createInputSurface()
            c.start()
        } catch (e: Exception) {
            // 半启动的实例必须自己收拾掉：MediaCodec 是稀缺资源，
            // 泄漏一个没 release 的实例会让下一次重建在 configure 处失败
            try {
                c.release()
            } catch (_: Exception) {
            }
            inputSurface?.release()
            inputSurface = null
            throw e
        }
        return c
    }

    /**
     * HDR 的色彩三件套。**缺一不可**：
     *
     * - `KEY_PROFILE` = Main10 是 10-bit 的前提，不设就出来 8-bit
     * - `KEY_COLOR_STANDARD` = BT.2020 是 HDR 的色域
     * - `KEY_COLOR_TRANSFER` = HLG 决定了 ffprobe 读到的是 `arib-std-b67`（HDR10 会是 `smpte2084`）
     *
     * 真机实测这三个设下去确实是 `profile=Main 10` + `pix_fmt=yuv420p10le` ——
     * 也就是说「设了 profile 就真的出 10-bit」在这台设备上成立。
     * 但这一点**每台设备都要重新验**，因为编码器默默降级成 8-bit 是不报错的。
     */
    private fun applyHdrColor(format: MediaFormat) {
        format.setInteger(
            MediaFormat.KEY_PROFILE,
            MediaCodecInfo.CodecProfileLevel.HEVCProfileMain10HDR10,
        )
        format.setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT2020)
        format.setInteger(MediaFormat.KEY_COLOR_TRANSFER, MediaFormat.COLOR_TRANSFER_HLG)
        // 限量范围：广播链路（HLG 本来就是为广播设计的）和 PC 端解码器的默认假设一致
        format.setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED)
    }

    /**
     * 请求一个 IDR 帧。改分辨率/帧率后必须调用，否则 PC 端要等到下一个周期性关键帧
     * 才能恢复画面。
     */
    fun requestKeyFrame() {
        val c = codec ?: return
        try {
            c.setParameters(Bundle().apply {
                putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0)
            })
        } catch (e: IllegalStateException) {
            Log.w(TAG, "requestKeyFrame 失败（编码器可能已停止）: ${e.message}")
        }
    }

    /** 运行中动态改码率，不需要重建编码器。 */
    fun setBitrate(bps: Int) {
        val c = codec ?: return
        try {
            c.setParameters(Bundle().apply {
                putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, bps)
            })
        } catch (e: IllegalStateException) {
            Log.w(TAG, "setBitrate 失败: ${e.message}")
        }
    }

    fun stop() {
        if (!running && codec == null) return
        running = false

        drainThread?.let { t ->
            t.interrupt()
            try {
                t.join(500)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
        }
        drainThread = null

        codec?.let { c ->
            // stop() 在未 start 或已 stop 的状态下会抛 IllegalStateException，吞掉即可
            try {
                c.stop()
            } catch (e: IllegalStateException) {
                Log.w(TAG, "编码器 stop 时状态异常: ${e.message}")
            }
            c.release()
        }
        codec = null
        variant = null

        inputSurface?.release()
        inputSurface = null
        csd = null
        csdChunks = emptyList()
        outputFormat = null

        Log.i(TAG, "编码器已停止")
    }

    private fun drainLoop() {
        val c = codec ?: return
        val info = MediaCodec.BufferInfo()

        while (running) {
            val index = try {
                c.dequeueOutputBuffer(info, DEQUEUE_TIMEOUT_US)
            } catch (e: IllegalStateException) {
                Log.w(TAG, "编码器已停止，退出 drain 循环: ${e.message}")
                break
            }

            when {
                index == MediaCodec.INFO_TRY_AGAIN_LATER -> continue

                index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
                    // 有些编码器不单独吐配置缓冲，而是把 SPS/PPS 放在 outputFormat 里
                    captureCsdFromFormat(c.outputFormat)
                    continue
                }

                index < 0 -> continue

                else -> {
                    try {
                        handleOutputBuffer(c, index, info)
                    } finally {
                        c.releaseOutputBuffer(index, false)
                    }
                }
            }
        }
    }

    private fun handleOutputBuffer(c: MediaCodec, index: Int, info: MediaCodec.BufferInfo) {
        val buffer = c.getOutputBuffer(index)
        if (buffer == null || info.size == 0) return

        buffer.position(info.offset)
        buffer.limit(info.offset + info.size)

        val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
        val isKeyFrame = (info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0

        if (isConfig) {
            val config = ByteArray(info.size)
            buffer.get(config)
            setCsd(config, splitAnnexB(config))
            Log.i(TAG, "捕获到 SPS/PPS，共 ${config.size} 字节")
            return
        }

        // pts 为 0 的缓冲是编码器启动时的填充帧，没有意义，丢掉
        if (info.presentationTimeUs <= 0) return

        // 只交出去编码器**原样输出**的 payload。SPS/PPS 要不要前置、怎么前置，
        // 由传输层按模式决定（见类注释），这里不掺和。
        val out = ByteArray(info.size)
        buffer.get(out)

        onFrame(out, info.size, info.presentationTimeUs, isKeyFrame)
    }

    private fun setCsd(bytes: ByteArray, chunks: List<ByteArray>) {
        csd = bytes
        // AVC 只拿到一整块（SPS+PPS 挤在 csd-0 里、或来自 CODE_CONFIG 缓冲）时，
        // 按起始码再切一刀：muxer 的 avcC 必须由两个 buf 拼出来。HEVC 保持整块
        // （VPS/SPS/PPS 本来就都在 csd-0 里）。
        csdChunks = if (variant?.codec == VideoCodec.H264 && chunks.size == 1) {
            splitAnnexB(chunks[0])
        } else {
            chunks
        }
        onCsd?.invoke(bytes)
    }

    /**
     * 按 Annex-B 起始码把一个 blob 切成 NAL 单元（每块都带着自己的起始码）。
     * 切不动（没有起始码）就原样返回一个块。
     */
    private fun splitAnnexB(bytes: ByteArray): List<ByteArray> {
        val starts = mutableListOf<Int>()
        var i = 0
        while (i + 3 <= bytes.size) {
            if (bytes[i] == 0.toByte() && bytes[i + 1] == 0.toByte()) {
                if (bytes[i + 2] == 1.toByte()) {
                    starts += i
                    i += 3
                    continue
                }
                if (i + 4 <= bytes.size && bytes[i + 2] == 0.toByte() && bytes[i + 3] == 1.toByte()) {
                    starts += i
                    i += 4
                    continue
                }
            }
            i++
        }
        if (starts.size <= 1) return listOf(bytes)
        return (0 until starts.size).map { n ->
            val from = starts[n]
            val to = if (n + 1 < starts.size) starts[n + 1] else bytes.size
            bytes.copyOfRange(from, to)
        }
    }

    /**
     * 从 `outputFormat` 里取 csd。
     *
     * ⚠️ **要按 csd-0、csd-1、csd-2… 的顺序全部拼起来**，不能只认 csd-0 + csd-1：
     * H.264 是两个（SPS、PPS），而 **HEVC 把 VPS/SPS/PPS 全塞在 csd-0 里**，
     * 有些编码器还会用到 csd-2。按固定两个取的话 HEVC 上会直接拿不到配置 ——
     * 而表现是「HDR 打开后 PC 端一直黑屏，日志里一句配置都没记」，很难往这里想。
     */
    private fun captureCsdFromFormat(format: MediaFormat) {
        val chunks = mutableListOf<ByteBuffer>()
        var i = 0
        while (true) {
            val buf = format.getByteBuffer("csd-$i") ?: break
            chunks += buf
            i++
        }
        if (chunks.isEmpty()) return
        // 留一份副本给相册录制（muxer 要原样的 csd 缓冲区和 profile 等键）
        outputFormat = MediaFormat(format)

        val parts = chunks.map { buf ->
            // 读的是副本：真身是编码器放进 MediaFormat 里的缓冲区，位置被我们推到头的话，
            // 交给 muxer 的那份（outputFormat）就会变成一个 0 字节的 csd，静默失败。
            val dup = buf.duplicate()
            val len = dup.remaining()
            val part = ByteArray(len)
            dup.get(part, 0, len)
            part
        }
        val out = ByteArray(parts.sumOf { it.size })
        var off = 0
        for (part in parts) {
            part.copyInto(out, off)
            off += part.size
        }

        setCsd(out, parts)
        Log.i(TAG, "从 outputFormat 捕获到 $i 段配置，共 ${out.size} 字节")
    }
}
