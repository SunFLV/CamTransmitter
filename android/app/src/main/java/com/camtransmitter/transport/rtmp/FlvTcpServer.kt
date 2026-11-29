package com.camtransmitter.transport.rtmp

import android.util.Log
import com.camtransmitter.encode.VideoCodec
import com.camtransmitter.transport.EncoderConfig
import java.io.IOException
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 给 OBS 用的**低延迟 FLV over TCP** 出口。
 *
 * 和 RTMP 那一路的区别只有一层薄薄的封装：RTMP 要做握手、分块、命令交互，
 * OBS 的媒体源还得为 RTMP URL 维持自己的播放缓冲。这里直接把编码器输出的
 * H.264 写成**裸 FLV 字节流**，OBS 侧：
 *
 * ```
 * 媒体源 → 取消「本地文件」 → 输入 tcp://<手机IP>:27184
 *         输入格式 flv → FFmpeg 选项 fflags=nobuffer
 * ```
 *
 * 仍然走 TCP（不是 UDP），所以不会有丢包花屏；但没有 RTMP 的会话状态，
 * 也没有 RTMP 客户端那一套默认缓冲，延迟主要剩编码 + 网络 + OBS 解码。
 *
 * 线程模型和 [RtmpServer] 一样：**drain 线程只入队，不碰 socket**。
 * 会话写线程单独跑，慢客户端不会反过来堵住编码器。
 */
class FlvTcpServer(
    private val port: Int,
    private val events: Events,
) {
    interface Events {
        fun currentConfig(): EncoderConfig
        fun requestKeyFrame()
        fun onViewersChanged(count: Int)
    }

    companion object {
        private const val TAG = "FlvTcpServer"
        private const val MAX_CLIENTS = 4
        private const val ACCEPT_TIMEOUT_MS = 500

        /**
         * 低延迟的关键：队列只放 2 帧（30fps 下 67ms）。
         * 满了就清空、等 IDR，绝不攒着旧帧慢慢发 —— 那等于把延迟藏进队列。
         */
        private const val QUEUE_CAPACITY = 2

        /** 内核发送缓冲 64 KB：6 Mbps 下约 85ms，比 RTMP 那路的 256 KB 更紧。 */
        private const val SEND_BUFFER_BYTES = 64 * 1024

        private const val IDR_COOLDOWN_NS = 500_000_000L
    }

    @Volatile
    private var running = false

    private var serverSocket: ServerSocket? = null
    private var acceptThread: Thread? = null
    private val sessions = CopyOnWriteArrayList<FlvTcpSession>()

    @Volatile
    private var lastCsd: ByteArray? = null

    private var lastIdrRequestNs = 0L

    val isRunning: Boolean get() = running
    val viewerCount: Int get() = sessions.count { it.isConnected }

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

        acceptThread = Thread({ acceptLoop(ss) }, "flv-tcp-accept").apply {
            isDaemon = true
            start()
        }
        Log.i(TAG, "低延迟 FLV 出口已监听 0.0.0.0:$port（OBS: tcp://<手机IP>:$port）")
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
            try { t.join(1000) } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
        }
        lastCsd = null
        Log.i(TAG, "低延迟 FLV 出口已停止")
    }

    private fun acceptLoop(ss: ServerSocket) {
        while (running) {
            try {
                val socket = ss.accept()
                if (sessions.size >= MAX_CLIENTS) {
                    Log.w(TAG, "FLV 出口客户端超过 $MAX_CLIENTS，拒绝 ${socket.inetAddress}")
                    try { socket.close() } catch (_: IOException) {}
                    continue
                }
                val session = FlvTcpSession(socket, this)
                sessions += session
                session.start()
                notifyViewers()
                Log.i(TAG, "OBS 已连上 ${socket.inetAddress.hostAddress}")
            } catch (_: IOException) {
                if (!running) break
            } catch (e: Exception) {
                Log.w(TAG, "accept 异常：${e.message}")
            }
        }
    }

    /**
     * drain 线程调用。只做配置快照 + 入队，不做格式转换、不写 socket。
     */
    fun writeVideo(data: ByteArray, size: Int, ptsUs: Long, isKeyFrame: Boolean) {
        if (!running || sessions.isEmpty()) return
        val cfg = try {
            events.currentConfig()
        } catch (e: Exception) {
            Log.w(TAG, "读编码配置失败：${e.message}")
            return
        }
        if (cfg.codec != VideoCodec.H264) return   // HEVC 这条出口不假装支持

        val csd = cfg.csd ?: return
        if (csd !== lastCsd) {
            lastCsd = csd
            sessions.forEach { it.onConfigChanged() }
            requestIdr()
        }

        val frame = FrameRef(
            data = data, size = size, ptsUs = ptsUs, isKeyFrame = isKeyFrame,
            csd = csd, width = cfg.width, height = cfg.height,
            fps = cfg.fps, bitrate = cfg.bitrate,
        )
        for (s in sessions) {
            try { s.offer(frame) } catch (_: Exception) {}
        }
    }

    @Synchronized
    fun requestIdr() {
        val now = System.nanoTime()
        if (now - lastIdrRequestNs < IDR_COOLDOWN_NS) return
        lastIdrRequestNs = now
        try { events.requestKeyFrame() } catch (e: Exception) {
            Log.w(TAG, "请求 IDR 失败：${e.message}")
        }
    }

    fun onSessionClosed(session: FlvTcpSession) {
        sessions.remove(session)
        notifyViewers()
    }

    private fun notifyViewers() {
        try { events.onViewersChanged(viewerCount) } catch (e: Exception) {
            Log.w(TAG, "上报观看端数失败：${e.message}")
        }
    }
}

/**
 * 一条 OBS 连接。连接建立后立刻写 FLV header，之后每帧写一个 video tag。
 * 没有握手、没有命令、没有 ack —— OBS 的 `flv` demuxer 只要字节流。
 */
class FlvTcpSession(
    private val socket: Socket,
    private val server: FlvTcpServer,
) {
    companion object {
        private const val TAG = "FlvTcpSession"
        private const val QUEUE_CAPACITY = 2
        private const val POLL_MS = 500L
    }

    private val queue = ArrayBlockingQueue<FrameRef>(QUEUE_CAPACITY)
    private val closed = AtomicBoolean(false)
    private val output = socket.getOutputStream()

    @Volatile
    private var waitingForKeyframe = true

    @Volatile
    private var writer: Thread? = null

    private var lastCsd: ByteArray? = null
    private var avc: Avc.Config? = null
    private var needMetadata = true
    private var needSequenceHeader = true
    private var basePtsUs = Long.MIN_VALUE
    private var lastTsMs = -1L

    val isConnected: Boolean get() = !closed.get()

    fun start() {
        val t = Thread({ writerLoop() }, "flv-tcp-writer").apply { isDaemon = true }
        writer = t
        t.start()
    }

    fun offer(f: FrameRef) {
        if (closed.get()) return
        if (waitingForKeyframe && !f.isKeyFrame) return
        if (queue.offer(f)) {
            if (f.isKeyFrame) waitingForKeyframe = false
            return
        }
        // 落后 2 帧以上：宁可黑一帧到 IDR，也不把旧帧慢慢喂给 OBS。
        queue.clear()
        waitingForKeyframe = true
        if (f.isKeyFrame && queue.offer(f)) waitingForKeyframe = false
        else server.requestIdr()
    }

    fun onConfigChanged() {
        queue.clear()
        waitingForKeyframe = true
    }

    fun close() {
        if (!closed.compareAndSet(false, true)) return
        try { socket.close() } catch (_: IOException) {}
        server.onSessionClosed(this)
    }

    private fun writerLoop() {
        try {
            socket.tcpNoDelay = true
            socket.sendBufferSize = 64 * 1024
            writeHeader()

            while (!closed.get()) {
                val f = queue.poll(POLL_MS, TimeUnit.MILLISECONDS) ?: continue
                writeFrame(f)
            }
        } catch (e: IOException) {
            if (!closed.get()) Log.i(TAG, "OBS 断开了：${e.message}")
        } catch (e: Exception) {
            Log.w(TAG, "FLV 写线程异常：${e.message}")
        } finally {
            close()
        }
    }

    private fun writeHeader() {
        val b = ByteArray(13)
        b[0] = 'F'.code.toByte()
        b[1] = 'L'.code.toByte()
        b[2] = 'V'.code.toByte()
        b[3] = 1              // FLV version
        b[4] = 0x01           // video only
        // b[5..8] = offset 9 (big endian)
        b[8] = 9
        // b[9..12] = PreviousTagSize0 = 0
        output.write(b)
        output.flush()
    }

    private fun writeFrame(f: FrameRef) {
        if (f.csd !== lastCsd) {
            lastCsd = f.csd
            val parsed = Avc.parseCsd(f.csd)
            if (parsed == null) {
                waitingForKeyframe = true
                return
            }
            avc = parsed
            needSequenceHeader = true
            needMetadata = true
            if (!f.isKeyFrame) {
                waitingForKeyframe = true
                return
            }
        }
        if (waitingForKeyframe) {
            if (!f.isKeyFrame) return
            waitingForKeyframe = false
            needSequenceHeader = true
        }
        val avcc = Avc.annexBToAvcc(f.data, f.size) ?: return
        val ts = timestampMs(f.ptsUs)

        if (needMetadata) {
            writeTag(18, Flv.metadata(f.width, f.height, f.fps, f.bitrate), ts)
            needMetadata = false
        }
        if (needSequenceHeader) {
            avc?.let { writeTag(9, Flv.videoSequenceHeader(it.record), ts) }
            needSequenceHeader = false
        }
        writeTag(9, Flv.videoFrame(avcc, f.isKeyFrame), ts)
        output.flush()
    }

    /** FLV tag：1 字节类型 + 3 字节长度 + 4 字节时间戳 + 3 字节 StreamID + 载荷 + 4 字节前 tag 长度。 */
    private fun writeTag(type: Int, payload: ByteArray, tsMs: Long) {
        val size = payload.size
        val buf = ByteBuffer.allocate(11 + size + 4).order(ByteOrder.BIG_ENDIAN)
        buf.put(type.toByte())
        buf.put((size ushr 16).toByte())
        buf.put((size ushr 8).toByte())
        buf.put(size.toByte())
        val low = tsMs and 0x00FFFFFFL
        buf.put((low ushr 16).toByte())
        buf.put((low ushr 8).toByte())
        buf.put(low.toByte())
        buf.put((tsMs ushr 24).toByte())
        buf.put(0); buf.put(0); buf.put(0)      // StreamID
        buf.put(payload)
        val prev = 11 + size
        buf.put((prev ushr 24).toByte())
        buf.put((prev ushr 16).toByte())
        buf.put((prev ushr 8).toByte())
        buf.put(prev.toByte())
        output.write(buf.array())
    }

    private fun timestampMs(ptsUs: Long): Long {
        if (basePtsUs == Long.MIN_VALUE) basePtsUs = ptsUs
        val rel = ptsUs - basePtsUs
        val ms = if (rel <= 0) 0L else rel / 1000
        val mono = if (ms <= lastTsMs) lastTsMs + 1 else ms
        lastTsMs = mono
        return mono and 0xFFFFFFFFL
    }
}
