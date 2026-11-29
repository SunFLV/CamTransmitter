package com.camtransmitter.transport.rtmp

import android.util.Log
import com.camtransmitter.encode.VideoCodec
import com.camtransmitter.transport.EncoderConfig
import java.io.IOException
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.net.SocketTimeoutException
import java.util.concurrent.CopyOnWriteArrayList

/**
 * 交给单个观看端的一帧。
 *
 * **`data` 不做拷贝。** 依据是 `VideoEncoder.handleOutputBuffer` 每帧都新建
 * `ByteArray(info.size)`，这个数组交出后就没有人再写它，所以多个会话共享同一个引用是安全的。
 * 这也是入队能保持在「编码器线程上只做一次 offer」的原因。
 *
 * ⚠️ 如果将来 `VideoEncoder` 改成复用输出缓冲，**这里必须改成拷贝** ——
 * 否则队列里的帧会被下一帧覆盖，观看端看到的是花屏，而且只在慢客户端上复现。
 */
class FrameRef(
    val data: ByteArray,
    val size: Int,
    val ptsUs: Long,
    val isKeyFrame: Boolean,
    /** 这一帧所属的编码配置。用对象身份判断「换过 SPS/PPS 没有」。 */
    val csd: ByteArray,
    val width: Int,
    val height: Int,
    val fps: Int,
    val bitrate: Int,
)

/**
 * 手机上的 RTMP 播放服务器。
 *
 * 只服务「拉流」方向：客户端 `connect` / `createStream` / `play`，服务器把编码器
 * 输出的 H.264 按 FLV/AVC 封装发过去。不接推流、不带音频。
 *
 * ## 线程模型
 *
 * ```
 * 编码器 drain 线程 ── writeVideo ──┬── session.offer（只入队，不阻塞）
 *                                   └── ...
 * accept 线程 ── accept ── 每客户端一个读线程（握手 + 命令）
 *                                   └── play 之后另起一个写线程（转换 + 发 socket）
 * ```
 *
 * **drain 线程上绝不碰 socket。** 现有 TCP 那条路的写是同步阻塞的（已知限制），
 * 所以 `StreamPipeline` 会先调用本类、再调用 `TcpServer` —— 慢的 PC 客户端
 * 不能把 RTMP 的入队一起拖住。
 *
 * ## 慢客户端
 *
 * 每个会话一个有界队列（3 帧，约 100ms）。满了就清空积压、等下一个关键帧，并请求一次 IDR；
 * 15 秒没有任何写出进展则断开这一条连接。策略的细节在 [RtmpSession]。
 */
class RtmpServer(
    private val port: Int,
    private val events: Events,
) {

    interface Events {
        /** 每帧调用一次；必须在编码器实例更换的窗口里也给出**同一代**的 csd 和尺寸。 */
        fun currentConfig(): EncoderConfig

        fun requestKeyFrame()

        /** 观看端数量变化。跑在会话线程上，调用方自己切主线程。 */
        fun onViewersChanged(count: Int)

        /** 编码格式是否还能用 RTMP 送（H.264 = true）。同样跑在会话/编码线程上。 */
        fun onCodecSupported(supported: Boolean)
    }

    companion object {
        private const val TAG = "RtmpServer"

        private const val MAX_CLIENTS = 16
        private const val ACCEPT_TIMEOUT_MS = 500
        private const val HANDSHAKE_TIMEOUT_MS = 5_000

        /**
         * 内核发送缓冲。**不是越大越好**：它直接决定「慢客户端能积压多少延迟」。
         * 1 MB 在 6 Mbps 下是 1.3 秒，足够把队列的丢帧策略完全藏起来；
         * 256 KB 约 340 ms，和我们能接受的延迟同一个量级。
         */
        private const val SEND_BUFFER_BYTES = 256 * 1024

        /** 请求 IDR 的冷却时间：多个客户端同时掉队时不要每帧都去敲编码器。 */
        private const val IDR_COOLDOWN_NS = 500_000_000L
    }

    @Volatile
    private var running = false

    private var serverSocket: ServerSocket? = null
    private var acceptThread: Thread? = null

    private val sessions = CopyOnWriteArrayList<RtmpSession>()

    /** 上一次广播出去的 csd。只和它比**对象身份**：重建时即使字节相同也会是新数组。 */
    private var lastCsd: ByteArray? = null

    /** 上一次看到的编码格式，用于「刚切到 HEVC」只提示一次。 */
    private var lastCodec: VideoCodec? = null

    /** 当前编码格式对 RTMP 是否可用。初始按可用处理，第一帧再纠正。 */
    private var codecSupported = true

    private var lastIdrRequestNs = 0L

    val isRunning: Boolean get() = running

    val viewerCount: Int get() = sessions.count { it.isPlaying }

    /**
     * 开始监听。绑定失败直接抛 [IOException]（端口被占是最常见的），
     * 由调用方决定是否降级 —— 这里不吞异常，否则上层以为 RTMP 在跑。
     */
    fun start() {
        if (running) return
        val ss = ServerSocket()
        try {
            ss.reuseAddress = true
            ss.bind(InetSocketAddress(port))
            ss.soTimeout = ACCEPT_TIMEOUT_MS
        } catch (e: IOException) {
            try { ss.close() } catch (_: IOException) {}
            throw e
        }

        serverSocket = ss
        running = true
        lastCsd = null
        lastCodec = null
        codecSupported = true

        acceptThread = Thread({ acceptLoop(ss) }, "rtmp-accept").apply {
            isDaemon = true
            start()
        }
        Log.i(TAG, "RTMP 服务器已监听 0.0.0.0:$port")
    }

    fun stop() {
        if (!running && serverSocket == null) return
        running = false

        try { serverSocket?.close() } catch (_: IOException) {}
        serverSocket = null

        sessions.toList().forEach { it.close() }
        sessions.clear()

        val t = acceptThread
        acceptThread = null
        if (t != null && t !== Thread.currentThread()) {
            try {
                t.join(1000)
            } catch (e: InterruptedException) {
                Thread.currentThread().interrupt()
            }
        }

        lastCsd = null
        lastCodec = null
        Log.i(TAG, "RTMP 服务器已停止")
    }

    /**
     * 编码器每出一帧调一次，跑在 `video-drain` 线程上。
     *
     * 这里只做：取一次配置、比对 csd 身份、给每个会话入队。**不做格式转换、不写 socket。**
     */
    fun writeVideo(data: ByteArray, size: Int, ptsUs: Long, isKeyFrame: Boolean) {
        if (!running || sessions.isEmpty()) return

        val cfg = try {
            events.currentConfig()
        } catch (e: Exception) {
            Log.w(TAG, "读取编码配置失败，跳过这一帧：${e.message}")
            return
        }

        if (cfg.codec != VideoCodec.H264) {
            if (lastCodec != cfg.codec) {
                lastCodec = cfg.codec
                codecSupported = false
                Log.w(TAG, "RTMP 只支持 H.264，当前是 ${cfg.codec}（HDR），暂停发送")
                events.onCodecSupported(false)
            }
            return
        }

        if (!codecSupported) {
            // 从 HEVC 回到 H.264：旧客户端手里的序列参数已经作废，全部回到「等关键帧」。
            codecSupported = true
            lastCodec = VideoCodec.H264
            Log.i(TAG, "编码已回到 H.264，RTMP 恢复")
            events.onCodecSupported(true)
            sessions.forEach { it.onConfigChanged() }
            requestIdr()
        }

        val csd = cfg.csd ?: return
        if (csd !== lastCsd) {
            lastCsd = csd
            Log.i(TAG, "编码配置变了，所有观看端等新的 sequence header + 关键帧")
            sessions.forEach { it.onConfigChanged() }
            requestIdr()
        }

        val frame = FrameRef(
            data = data,
            size = size,
            ptsUs = ptsUs,
            isKeyFrame = isKeyFrame,
            csd = csd,
            width = cfg.width,
            height = cfg.height,
            fps = cfg.fps,
            bitrate = cfg.bitrate,
        )
        for (s in sessions) {
            try {
                s.offer(frame)
            } catch (e: Exception) {
                // 会话正在关闭；它自己的 close() 会把它摘掉，这里不能影响别的观看端
            }
        }
    }

    /** 请求一次关键帧，带 500 ms 冷却。任意线程可调。 */
    @Synchronized
    fun requestIdr() {
        val now = System.nanoTime()
        if (now - lastIdrRequestNs < IDR_COOLDOWN_NS) return
        lastIdrRequestNs = now
        try {
            events.requestKeyFrame()
        } catch (e: Exception) {
            Log.w(TAG, "请求关键帧失败：${e.message}")
        }
    }

    fun notifyViewersChanged() {
        try {
            events.onViewersChanged(viewerCount)
        } catch (e: Exception) {
            Log.w(TAG, "上报观看端数量失败：${e.message}")
        }
    }

    fun onSessionClosed(session: RtmpSession) {
        sessions.remove(session)
        notifyViewersChanged()
    }

    // ------------------------------------------------------------ accept

    private fun acceptLoop(ss: ServerSocket) {
        while (running) {
            val socket = try {
                ss.accept()
            } catch (e: SocketTimeoutException) {
                continue
            } catch (e: IOException) {
                if (running) Log.w(TAG, "accept 失败：${e.message}")
                break
            }

            try {
                if (sessions.size >= MAX_CLIENTS) {
                    Log.w(TAG, "观看端已达上限 $MAX_CLIENTS，拒绝 ${socket.inetAddress?.hostAddress}")
                    socket.close()
                    continue
                }
                socket.tcpNoDelay = true
                socket.sendBufferSize = SEND_BUFFER_BYTES
                socket.soTimeout = HANDSHAKE_TIMEOUT_MS

                val session = RtmpSession(socket, this)
                sessions.add(session)
                Thread({ session.run() }, "rtmp-client").apply {
                    isDaemon = true
                    start()
                }
            } catch (e: IOException) {
                Log.w(TAG, "建立会话失败：${e.message}")
                try { socket.close() } catch (_: IOException) {}
            }
        }
    }
}
