package com.camtransmitter.transport.rtmp

import android.util.Log
import java.io.IOException
import java.net.Socket
import java.net.SocketTimeoutException
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 一条观看端连接：握手、命令处理、媒体发送。
 *
 * 线程分工：
 * - **读线程**（构造它的线程，也是 [run] 的执行者）负责握手和命令循环；
 * - **写线程**在收到 `play` 之后启动，只做「取帧 → Annex-B 转 AVCC → FLV/chunk → socket」；
 * - **看门狗线程**只盯「写线程是否卡死」。
 *
 * 读线程和写线程都会往同一个 socket 写（读线程回 PingResponse / 命令应答），
 * 所以**所有写操作共用 [writeLock]**。chunk 流是有状态的，交错写会直接产生坏流。
 *
 * ## 队列和丢帧
 *
 * 队列只有 3 帧（30fps 下约 100 ms）。满了说明这个观看端已经跟不上：
 * 清空积压、回到「等关键帧」、请求一次 IDR。继续保留旧帧只会让延迟越积越大，
 * 而且被丢掉的 P 帧会让后续画面一直花到下一个 IDR —— 长痛不如短痛。
 */
class RtmpSession(
    private val socket: Socket,
    private val server: RtmpServer,
) {

    companion object {
        private const val TAG = "RtmpSession"

        /** 30fps 下约 100 ms。再大就是拿延迟换平滑，而 RTMP 的延迟已经够高了。 */
        private const val QUEUE_CAPACITY = 3

        /** 连上之后多久必须发来 `connect`。端口扫描和不说话的错误客户端靠它清掉。 */
        private const val COMMAND_TIMEOUT_MS = 10_000

        private const val WRITER_POLL_MS = 500L

        /** 写线程 15 秒没有任何进展就断开。只能靠看门狗发现，因为阻塞的 socket.write 自己不会超时。 */
        private const val STALL_TIMEOUT_NS = 15_000_000_000L

        private const val ACK_WINDOW_BYTES = 2_500_000L

        private const val CSID_CONTROL = 2
        private const val CSID_COMMAND = 3
        private const val CSID_DATA = 5
        private const val CSID_VIDEO = 6

        private const val MSG_VIDEO = 9
        private const val MSG_DATA = 18
        private const val MSG_COMMAND = 20
    }

    private val peer: String = socket.inetAddress?.hostAddress ?: "?"

    private val input = socket.getInputStream()
    private val output = socket.getOutputStream()
    private val chunkWriter = RtmpChunkWriter(output)
    private val writeLock = Any()

    private val queue = ArrayBlockingQueue<FrameRef>(QUEUE_CAPACITY)
    private val closeFlag = AtomicBoolean(false)

    @Volatile
    private var playing = false

    @Volatile
    private var closed = false

    /** 下一个发给该客户端的帧必须是关键帧。csd 变化、丢帧、开始播放都会置上。 */
    @Volatile
    private var waitingForKeyframe = true

    private var writer: Thread? = null
    private var watchdog: Thread? = null

    /** 写入侧状态，只由写线程访问。 */
    private var lastCsd: ByteArray? = null
    private var avc: Avc.Config? = null
    private var needSequenceHeader = false
    private var needMetadata = false
    private var basePtsUs = Long.MIN_VALUE
    private var lastTsMs = -1L

    @Volatile
    private var writeInProgress = false

    @Volatile
    private var lastWriteProgressNs = System.nanoTime()

    private var lastAckBytes = 0L
    private var sentControlPreamble = false

    val isPlaying: Boolean get() = playing && !closed

    // ------------------------------------------------------------ 主循环

    fun run() {
        try {
            socket.soTimeout = 5_000
            if (!RtmpHandshake.serverHandshake(input, output) { log(it) }) {
                close()
                return
            }

            socket.soTimeout = COMMAND_TIMEOUT_MS
            val reader = RtmpChunkReader(input)
            while (!closed) {
                val msg = reader.readMessage() ?: break
                handle(reader, msg)
                maybeAck(reader)
            }
        } catch (e: SocketTimeoutException) {
            log("等待命令超时（${e.message}）")
        } catch (e: IOException) {
            if (!closed) log("读写异常：${e.message}")
        } catch (e: Exception) {
            log("会话异常：${e.javaClass.simpleName}: ${e.message}")
        } finally {
            close()
        }
    }

    private fun handle(reader: RtmpChunkReader, msg: RtmpMessage) {
        when (msg.type) {
            1 -> {
                if (msg.payload.size < 4) throw IOException("Set Chunk Size 载荷太短")
                val n = be32(msg.payload, 0)
                reader.applyChunkSize(n.toInt())
                log("客户端 chunk size -> $n")
            }

            3 -> Unit                    // Acknowledgement：我们不需要用
            4 -> handleUserControl(msg)
            5 -> Unit                    // Window Ack Size：不回 Ack 也不影响播放
            6 -> Unit                    // Set Peer Bandwidth

            17 -> throw IOException("收到 AMF3 命令，本服务不支持")

            MSG_COMMAND -> handleCommand(msg)

            else -> {
                if (msg.type == 8 || msg.type == 9) {
                    throw IOException("客户端发来了媒体数据（type=${msg.type}），本服务只支持播放")
                }
                log("忽略消息类型 ${msg.type}（${msg.payload.size} 字节）")
            }
        }
    }

    private fun handleUserControl(msg: RtmpMessage) {
        val p = msg.payload
        if (p.size < 6) return
        val event = ((p[0].toInt() and 0xFF) shl 8) or (p[1].toInt() and 0xFF)
        val value = be32(p, 2).toInt()
        if (event == 6) {                       // PingRequest
            synchronized(writeLock) {
                chunkWriter.userControl(7, value) // PingResponse
                chunkWriter.flush()
            }
        }
    }

    // ------------------------------------------------------------ 命令

    private fun handleCommand(msg: RtmpMessage) {
        val r = Amf0.Reader(msg.payload)
        val name = r.readString()
        val txn = if (r.hasMore) r.readNumber() else 0.0
        if (r.hasMore) r.readValue()            // 命令对象，内容用不上
        log("命令 $name txn=$txn")

        when (name) {
            "connect" -> {
                sendControlPreamble()
                sendConnectResult(txn)
            }

            "createStream" -> sendCreateStreamResult(txn)

            "play" -> startPlay()

            "deleteStream", "closeStream" -> close()

            // 这些是推流方向的命令。我们是只读服务器，明确断开而不是假装接受。
            "publish", "releaseStream", "FCPublish" -> {
                log("收到 $name：本服务只支持播放，断开")
                close()
            }

            // 这几条不影响播放，不回 _error（回了反而会让客户端停在错误状态）
            "FCSubscribe", "_checkbw", "getStreamLength" -> Unit

            else -> log("忽略命令 $name")
        }
    }

    private fun sendControlPreamble() {
        if (sentControlPreamble) return
        sentControlPreamble = true
        synchronized(writeLock) {
            // 顺序按规范：先改块大小，再通告窗口，最后是带宽
            chunkWriter.setChunkSize(4096)
            chunkWriter.windowAckSize(2_500_000)
            chunkWriter.setPeerBandwidth(2_500_000, 2)
            chunkWriter.flush()
        }
    }

    private fun sendConnectResult(txn: Double) {
        val w = Amf0.Writer()
        w.string("_result")
        w.number(txn)

        w.objectStart()
        w.key("fmsVer"); w.string("FMS/3,0,1,123")
        w.key("capabilities"); w.number(31.0)
        w.key("mode"); w.number(1.0)
        w.objectEnd()

        w.objectStart()
        w.key("level"); w.string("status")
        w.key("code"); w.string("NetConnection.Connect.Success")
        w.key("description"); w.string("Connection succeeded.")
        w.key("objectEncoding"); w.number(0.0)
        w.objectEnd()

        writeCommand(CSID_COMMAND, 0, w.toByteArray())
    }

    private fun sendCreateStreamResult(txn: Double) {
        val w = Amf0.Writer()
        w.string("_result")
        w.number(txn)
        w.nullValue()
        w.number(1.0)               // 流 id；后续媒体都用 msid=1
        writeCommand(CSID_COMMAND, 0, w.toByteArray())
    }

    private fun writeCommand(csid: Int, msid: Int, payload: ByteArray) {
        synchronized(writeLock) {
            chunkWriter.writeMessage(csid, MSG_COMMAND, msid, 0, payload)
            chunkWriter.flush()
        }
    }

    private fun startPlay() {
        if (playing) return

        synchronized(writeLock) {
            writeOnStatusLocked("NetStream.Play.Reset", "Playing and resetting stream.")
            writeOnStatusLocked("NetStream.Play.Start", "Started playing stream.")
            writeOnStatusLocked("NetStream.Data.Start", "Data start.")
            // 数据消息，不是命令消息 —— 客户端会把它当命令去等 _result
            chunkWriter.writeMessage(CSID_DATA, MSG_DATA, 1, 0, Flv.sampleAccess())
            chunkWriter.flush()
        }

        queue.clear()
        waitingForKeyframe = true
        needSequenceHeader = true
        needMetadata = true
        lastCsd = null
        playing = true

        // 开始播放之后静默是正常的（相机停了也不该断），所以撤掉命令超时。
        // 真正的「卡死」由看门狗负责，它只看写线程有没有进展。
        try {
            socket.soTimeout = 0
        } catch (e: IOException) {
            log("清除读超时失败：${e.message}")
        }

        startWriter()
        startWatchdog()
        server.requestIdr()
        server.notifyViewersChanged()
        log("开始播放")
    }

    private fun writeOnStatusLocked(code: String, description: String) {
        val w = Amf0.Writer()
        w.string("onStatus")
        w.number(0.0)
        w.nullValue()
        w.objectStart()
        w.key("level"); w.string("status")
        w.key("code"); w.string(code)
        w.key("description"); w.string(description)
        w.key("details"); w.string("stream")
        w.objectEnd()
        chunkWriter.writeMessage(CSID_DATA, MSG_COMMAND, 1, 0, w.toByteArray())
    }

    private fun maybeAck(reader: RtmpChunkReader) {
        if (reader.bytesRead - lastAckBytes < ACK_WINDOW_BYTES) return
        lastAckBytes = reader.bytesRead
        synchronized(writeLock) {
            chunkWriter.acknowledgement(reader.bytesRead)
            chunkWriter.flush()
        }
    }

    // ------------------------------------------------------------ 入队（编码器线程）

    /**
     * 由 `RtmpServer.writeVideo` 在编码器 drain 线程上调用。
     *
     * 这里只做判断和入队，**不转换、不写 socket、不拿锁**（`ArrayBlockingQueue.offer` 是无锁的）。
     */
    fun offer(f: FrameRef) {
        if (!playing || closed) return

        if (waitingForKeyframe && !f.isKeyFrame) return

        if (queue.offer(f)) {
            // 关键帧已经进了队列，后面的 P 帧就都是它的后继，可以放行。
            // 如果这里不清标志，后面的帧会被一路丢到下一个 IDR —— 白白多等一秒。
            if (f.isKeyFrame) waitingForKeyframe = false
            return
        }

        // 队列满：这个客户端已经落后 8 帧以上
        queue.clear()
        waitingForKeyframe = true
        if (f.isKeyFrame && queue.offer(f)) {
            waitingForKeyframe = false
        } else {
            server.requestIdr()
        }
        log("观看端跟不上，丢弃积压并等待关键帧")
    }

    /** csd 换了（重建/HDR 开关）。旧队列里的帧都是旧参数编的，全部作废。 */
    fun onConfigChanged() {
        queue.clear()
        waitingForKeyframe = true
    }

    // ------------------------------------------------------------ 写线程

    private fun startWriter() {
        val t = Thread({ writerLoop() }, "rtmp-writer")
        t.isDaemon = true
        writer = t
        t.start()
    }

    private fun writerLoop() {
        try {
            while (!closed) {
                val f = queue.poll(WRITER_POLL_MS, TimeUnit.MILLISECONDS) ?: continue
                writeInProgress = true
                lastWriteProgressNs = System.nanoTime()
                try {
                    writeFrame(f)
                } finally {
                    writeInProgress = false
                    lastWriteProgressNs = System.nanoTime()
                }
            }
        } catch (e: InterruptedException) {
            Thread.currentThread().interrupt()
        } catch (e: IOException) {
            if (!closed) log("写出失败：${e.message}")
        } catch (e: Exception) {
            if (!closed) log("写出异常：${e.javaClass.simpleName}: ${e.message}")
        } finally {
            close()
        }
    }

    private fun writeFrame(f: FrameRef) {
        // 配置换代：这个帧带着一份没见过的 csd。
        if (f.csd !== lastCsd) {
            lastCsd = f.csd
            val parsed = Avc.parseCsd(f.csd)
            if (parsed == null) {
                log("csd 里解析不出 SPS/PPS，这一帧先跳过")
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

        val avcc = Avc.annexBToAvcc(f.data, f.size)
        if (avcc == null) {
            log("这一帧不是合法的 H.264 字节流，跳过")
            return
        }

        val ts = timestampMs(f.ptsUs)

        // 媒体和命令共用一把锁：chunk 流是有状态的，混写会产生坏流。
        synchronized(writeLock) {
            if (needMetadata) {
                chunkWriter.writeMessage(
                    CSID_DATA, MSG_DATA, 1, 0,
                    Flv.metadata(f.width, f.height, f.fps, f.bitrate),
                )
                needMetadata = false
            }
            val cfg = avc
            if (needSequenceHeader && cfg != null) {
                chunkWriter.writeMessage(CSID_VIDEO, MSG_VIDEO, 1, ts, Flv.videoSequenceHeader(cfg.record))
                needSequenceHeader = false
            }
            chunkWriter.writeMessage(CSID_VIDEO, MSG_VIDEO, 1, ts, Flv.videoFrame(avcc, f.isKeyFrame))
            chunkWriter.flush()
        }
    }

    /**
     * PTS（微秒）→ RTMP 时间戳（毫秒）。
     *
     * 以**这个客户端收到的第一帧**为基准，所以每个观看端都从 0 附近开始，
     * 重连之后时间轴也是干净的。编码器重建时**不重置基准** ——
     * 传感器时钟是连续的，重置反而可能产生一次倒退。
     *
     * 倒退（理论上不该出现）钳成 `last+1`，出口只保留低 32 位。
     */
    private fun timestampMs(ptsUs: Long): Long {
        if (basePtsUs == Long.MIN_VALUE) basePtsUs = ptsUs
        val rel = ptsUs - basePtsUs
        val ms = if (rel <= 0) 0 else rel / 1000
        val mono = if (ms <= lastTsMs) lastTsMs + 1 else ms
        lastTsMs = mono
        return mono and 0xFFFFFFFFL
    }

    // ------------------------------------------------------------ 看门狗 / 关闭

    private fun startWatchdog() {
        val t = Thread({
            while (!closed) {
                try {
                    Thread.sleep(1000)
                } catch (e: InterruptedException) {
                    break
                }
                if (writeInProgress && System.nanoTime() - lastWriteProgressNs > STALL_TIMEOUT_NS) {
                    log("15 秒没有写出任何数据，断开这个观看端")
                    close()
                    break
                }
            }
        }, "rtmp-watchdog")
        t.isDaemon = true
        watchdog = t
        t.start()
    }

    /** 幂等关闭。任何线程都可以调；关 socket 会同时解开阻塞中的读和写。 */
    fun close() {
        if (!closeFlag.compareAndSet(false, true)) return
        closed = true
        playing = false

        try {
            socket.close()
        } catch (_: IOException) {
        }

        writer?.interrupt()
        watchdog?.interrupt()
        server.onSessionClosed(this)
        log("会话关闭")
    }

    private fun log(message: String) {
        Log.i(TAG, "[$peer] $message")
    }

    private fun be32(buf: ByteArray, off: Int): Long =
        ((buf[off].toLong() and 0xFF) shl 24) or
            ((buf[off + 1].toLong() and 0xFF) shl 16) or
            ((buf[off + 2].toLong() and 0xFF) shl 8) or
            (buf[off + 3].toLong() and 0xFF)
}
