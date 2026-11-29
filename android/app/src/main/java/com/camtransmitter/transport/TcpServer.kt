package com.camtransmitter.transport

import android.util.Log
import com.camtransmitter.encode.VideoCodec
import java.io.IOException
import java.io.InputStream
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.net.SocketTimeoutException
import java.util.concurrent.atomic.AtomicReference

/**
 * 传输层：监听、识别客户端类型、把编码帧写出去。
 *
 * 监听 `0.0.0.0` 而不是 `127.0.0.1`，这样 `adb forward` 隧道和 Wi-Fi 局域网两条路都能用。
 * **协议层不知道也不关心走的是哪条**（见 `docs/protocol.md`）。
 *
 * ## 两种客户端，靠探测自动区分
 *
 * - **RAW** —— 裸 Annex-B，`ffplay -f h264` 就是这种。它**什么都不发**，
 *   所以靠「接入后 200ms 内没收到任何字节」认出来。
 * - **PROTOCOL** —— 接入先发 `CTXP` 握手，之后收发帧包和控制 JSON。
 *
 * 用意是不做手动开关：手动开关会让用户忘了切回 ffplay，而那种故障表现为
 * 「画面全花」，查起来离原因很远。
 *
 * ## 线程
 *
 * - accept 线程只做 accept，**绝不在它上面读探测字节** —— 那会卡住
 *   「新连接顶掉旧连接」这条语义：旧客户端还连着时新客户端就接不进来。
 * - 每个客户端一条独立线程：先探测，RAW 就此结束，PROTOCOL 则接着当 reader。
 * - 写侧在编码器的 drain 线程上（[writeVideo]），和控制通道的应答并发，
 *   串行交给 [FrameSender] 的锁。
 *
 * ⚠️ 已知限制（M1 起就有，本轮不修）：[writeVideo] 是同步阻塞的，PC 端消费过慢会把
 * 编码器的 drain 线程拖住，进而反压到编码器。走 `adb forward` 实测约 5 MB/s，
 * 而码率是 6 Mbps，有 6 倍余量。彻底方案（有界队列 + 独立写线程 + 丢最旧帧）留到 M2 之后。
 */
class TcpServer(
    private val port: Int,
    private val events: Events,
) {

    /** 客户端类型，由接入时的探测决定，之后不再改变。 */
    enum class Mode { RAW, PROTOCOL }

    /**
     * 传输层向上要的东西。刻意做成回调而不是让 [TcpServer] 持有流水线 ——
     * 这样传输层不认识 `StreamSettings`、不认识相机，只搬字节。
     */
    interface Events {
        /** 客户端接入或断开。`mode` 为 null 表示当前没有客户端。 */
        fun onClientChanged(mode: Mode?, label: String?)

        /** 收到一条控制消息。实现方负责翻译成 `pipeline.apply`。 */
        fun onControl(message: ControlMessage)

        /** 握手响应里那坨 JSON（设备名 + 当前设置 + 能力）。 */
        fun handshakeJson(): String

        /**
         * 当前编码器的配置与编码格式。**每帧都问一次。**
         *
         * 编码格式会在连接中途变（用户开 HDR 时整条流从 H.264 换成 HEVC），所以不能缓存。
         * 做成每帧回查而不是让传输层自己存一份，是为了让真相只有一个 ——
         * 编码器就是那个真相源，多存一份就多一个会漂移的地方。
         */
        fun currentConfig(): EncoderConfig

        /** 要一个 IDR。新客户端接入时调用。 */
        fun requestKeyFrame()
    }

    companion object {
        private const val TAG = "TcpServer"
        private const val ACCEPT_POLL_MS = 500
        private const val SEND_BUFFER_BYTES = 1 shl 20 // 1 MB

        /**
         * 探测「裸流还是协议」的等待时间。
         *
         * 裸流客户端什么都不发，所以这里是**纯等待**，代价是 ffplay 那条路的
         * 第一个画面要晚 [PROBE_TIMEOUT_MS] 才可能出来。200ms 是权衡后的值：
         * 再短会误判网络稍慢的协议客户端，再长 ffplay 的开场延迟就可感了。
         */
        private const val PROBE_TIMEOUT_MS = 200

        /** 握手剩余 2 字节的读取超时。这时已经确认是协议客户端了，可以给宽一点。 */
        private const val HANDSHAKE_TIMEOUT_MS = 2000
    }

    private class Client(val label: String, val mode: Mode, val sender: FrameSender)

    private var serverSocket: ServerSocket? = null
    private var acceptThread: Thread? = null
    private val client = AtomicReference<Client?>()
    private var clientThread: Thread? = null

    @Volatile
    private var running = false

    /**
     * 新客户端接入后，丢掉所有非关键帧，直到第一个关键帧过去为止。
     *
     * 客户端是**中途**接进来的，此刻流已经在跑，头几个缓冲全是引用 SPS/PPS 的 P 帧。
     * 客户端还没见过 SPS/PPS，解不了这些帧（ffmpeg 报 `non-existing PPS 0 referenced`），
     * 白白在开头留下花屏。
     *
     * 光靠「接入时请求一个 IDR」不够：从客户端注册进来到 IDR 真正产出之间还有约一帧的
     * 窗口，中间会漏出去一两个 P 帧。所以这里做硬保证 ——
     * **客户端看到的第一个帧一定是带配置的关键帧**。
     *
     * 这同时也是 M2 依赖的协议不变式：PC 端在收到配置包之前不该看到任何视频帧。
     */
    @Volatile
    private var awaitKeyFrame = false

    fun start() {
        check(serverSocket == null) { "服务端已经在监听" }

        val ss = ServerSocket().apply {
            reuseAddress = true
            bind(InetSocketAddress(InetAddress.getByName("0.0.0.0"), port))
            // 设超时是为了让 accept 周期性醒来重新检查 running 标志，否则 stop() 只能靠关 socket 打断
            soTimeout = ACCEPT_POLL_MS
        }
        serverSocket = ss
        running = true

        acceptThread = Thread(::acceptLoop, "tcp-accept").apply { start() }
        Log.i(TAG, "正在监听 0.0.0.0:$port")
    }

    /**
     * 由编码器线程调用。没有客户端时直接返回，不阻塞。
     *
     * @param ptsUs 取自 `SENSOR_TIMESTAMP`。RAW 模式下用不上（裸流没有帧头），
     *              协议模式下进帧头。
     * @param isKeyFrame 关键帧。客户端接入后第一个关键帧之前的所有帧都会被丢掉
     *                   （见 [awaitKeyFrame]）。
     */
    fun writeVideo(data: ByteArray, size: Int, ptsUs: Long, isKeyFrame: Boolean) {
        val c = client.get() ?: return
        if (awaitKeyFrame) {
            if (!isKeyFrame) return // 还没等到带配置的关键帧，丢掉
            awaitKeyFrame = false
        }
        // 一次取出来：分两次取的话，中间可能正好跨过一次重建，
        // 拿到旧编码器的 SPS/PPS 配新编码器的格式（见 EncoderConfig 的注释）
        val cfg = events.currentConfig()
        try {
            c.sender.sendVideo(
                data = data,
                size = size,
                ptsUs = ptsUs,
                isKeyFrame = isKeyFrame,
                csd = cfg.csd,
                hevc = cfg.codec == VideoCodec.HEVC,
            )
        } catch (e: IOException) {
            Log.w(TAG, "写入失败，断开客户端：${e.message}")
            dropClient(only = c)
        }
    }

    /**
     * 发一条控制通道 JSON。
     *
     * **只发给协议客户端。** RAW 客户端（ffplay）拿到一坨 JSON 会直接当成码流解，
     * 结果是花屏 —— 这比不发送糟糕得多。所以这里按模式挡一道。
     */
    fun sendControl(json: String) {
        val c = client.get() ?: return
        if (c.mode != Mode.PROTOCOL) return
        try {
            c.sender.sendControl(json)
        } catch (e: IOException) {
            Log.w(TAG, "控制消息发送失败，断开客户端：${e.message}")
            dropClient(only = c)
        }
    }

    fun stop() {
        running = false
        dropClient()

        try {
            serverSocket?.close()
        } catch (e: IOException) {
            Log.w(TAG, "关闭监听套接字异常：${e.message}")
        }
        serverSocket = null

        try {
            acceptThread?.join(1000)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        acceptThread = null

        // reader 线程靠 socket 被关掉来解除阻塞。它可能正好就是当前线程
        // （出错路径），那种情况下不能 join 自己。
        val ct = clientThread
        if (ct != null && ct !== Thread.currentThread()) {
            try {
                ct.join(500)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
        }
        clientThread = null

        Log.i(TAG, "服务端已停止")
    }

    // ---- 以下跑在各自的线程上 ----

    private fun acceptLoop() {
        while (running) {
            val ss = serverSocket ?: break

            val socket = try {
                ss.accept()
            } catch (_: SocketTimeoutException) {
                continue // 正常，只是醒来看看 running
            } catch (e: IOException) {
                if (running) Log.w(TAG, "accept 异常：${e.message}")
                continue
            }

            // accept 是阻塞的，所以这个连接可能是 stop() 已经开跑之后才到的
            // （running 在 stop() 第一行就置 false，但上面那次 accept 早就进了内核在等）。
            // 不挡住的话会起一个 serve 线程、把客户端发布到一个已经停掉的 server 上，
            // 那条连接就再也没人管了 —— 泄漏，而且手机上看起来「服务端已经停了但还是连着」。
            if (!running) {
                closeQuietly(socket)
                break
            }

            // 同一时间只服务一个客户端：新连接顶掉旧的。
            // ⚠️ 这里**不读任何字节** —— 探测放在新线程上，否则旧客户端连着时
            // 新连接要等满 200ms 才能被 accept，看起来像「连不上」。
            dropClient()

            val label = "${socket.inetAddress?.hostAddress}:${socket.port}"
            val t = Thread({ serve(socket, label) }, "tcp-client")
            clientThread = t
            t.start()
        }
    }

    /** 一个客户端的一生：探测 → （协议则握手）→ 发布 → （协议则当 reader）。 */
    private fun serve(socket: Socket, label: String) {
        try {
            socket.tcpNoDelay = true // 禁用 Nagle，实时流不需要攒包
            socket.sendBufferSize = SEND_BUFFER_BYTES
        } catch (e: Exception) {
            Log.w(TAG, "设置 socket 参数失败：${e.message}")
        }

        val input = try {
            socket.getInputStream()
        } catch (e: IOException) {
            Log.w(TAG, "取输入流失败：${e.message}")
            closeQuietly(socket)
            return
        }

        val mode = detectMode(socket, input, label)
        if (mode == null) {
            closeQuietly(socket)
            return
        }

        val sender = try {
            FrameSender(socket, mode)
        } catch (e: IOException) {
            Log.w(TAG, "取输出流失败：${e.message}")
            closeQuietly(socket)
            return
        }

        if (mode == Mode.PROTOCOL && !doHandshake(socket, input, sender, label)) {
            sender.close()
            return
        }

        // 顺序要紧：先挂 awaitKeyFrame，再发布客户端。
        // 反过来的话，从发布到 awaitKeyFrame=true 之间漏进来的几帧会先写到新客户端上，
        // 正好就是我们要避免的「开头的 P 帧」。
        awaitKeyFrame = true
        val c = Client(label, mode, sender)
        client.set(c)
        Log.i(TAG, "客户端已连接 $label（$mode，等第一个关键帧）")
        events.onClientChanged(mode, label)
        events.requestKeyFrame()

        if (mode == Mode.PROTOCOL) {
            // 之后是阻塞读：PC 空闲时不该占用 CPU。stop() / 客户端断开靠关 socket 打断。
            try {
                socket.soTimeout = 0
            } catch (e: IOException) {
                Log.w(TAG, "清除读超时失败：${e.message}")
            }
            readLoop(socket, input, c)
            dropClient(only = c)
        }
    }

    /**
     * 探测客户端类型。**只在这里读探测字节。**
     *
     * @return null 表示这个连接不像正常客户端（发了一半就没声了），应当直接断开。
     */
    private fun detectMode(socket: Socket, input: InputStream, label: String): Mode? {
        val probe = ByteArray(4)
        val got = try {
            socket.soTimeout = PROBE_TIMEOUT_MS
            readFully(input, probe, 0, probe.size)
        } catch (e: IOException) {
            Log.w(TAG, "探测读取失败 $label：${e.message}")
            return null
        }

        return when {
            // 一个字节都没发 —— ffplay 这类裸流客户端就长这样
            got == 0 -> Mode.RAW

            got < 4 -> {
                Log.w(TAG, "$label 只发了 $got 个字节就停了，不像正常客户端，断开")
                null
            }

            FrameCodec.isHandshakeMagic(probe) -> Mode.PROTOCOL

            else -> {
                Log.w(
                    TAG,
                    "$label 发的头 4 字节不是握手魔数" +
                        "（${probe.joinToString(" ") { "%02x".format(it) }}），断开",
                )
                null
            }
        }
    }

    /**
     * 读完握手请求剩下的 2 字节（version + flags），然后回 `CTXV` + JSON。
     *
     * **握手必须在把客户端发布出去之前写完**：发布之后编码器随时可能写进来一帧，
     * 那一帧会插在握手前面，PC 端就会把帧头当前面的握手字节解析 —— 一次性毁掉整条连接。
     */
    private fun doHandshake(
        socket: Socket,
        input: InputStream,
        sender: FrameSender,
        label: String,
    ): Boolean {
        val rest = try {
            socket.soTimeout = HANDSHAKE_TIMEOUT_MS
            val buf = ByteArray(FrameCodec.HANDSHAKE_REQUEST_SIZE - 4)
            if (readFully(input, buf, 0, buf.size) < buf.size) null else buf
        } catch (e: IOException) {
            Log.w(TAG, "握手读取失败 $label：${e.message}")
            null
        }

        if (rest == null) {
            Log.w(TAG, "$label 握手中途断了，断开")
            return false
        }

        val version = rest[0].toInt() and 0xFF
        val flags = rest[1].toInt() and 0xFF
        if (version != FrameCodec.VERSION) {
            // 不猜、不降级：版本不一致时两边的帧头布局可能不同，硬撑下去只会更难查
            Log.w(TAG, "$label 协议版本 $version 与手机端 ${FrameCodec.VERSION} 不一致，断开")
            return false
        }

        return try {
            sender.sendHandshake(events.handshakeJson())
            Log.i(TAG, "$label 握手完成（版本 $version，客户端 flags=$flags）")
            true
        } catch (e: IOException) {
            Log.w(TAG, "握手响应发送失败 $label：${e.message}")
            false
        }
    }

    /**
     * 协议客户端的读循环：解析帧包，分派控制消息。
     *
     * `soTimeout` 为 0（阻塞读），所以**不会因为 PC 空闲而空转**；断开由 [stop]
     * 或 [dropClient] 关 socket 触发，这里表现为 IOException。
     */
    private fun readLoop(socket: Socket, input: InputStream, self: Client) {
        val headerBuf = ByteArray(FrameCodec.HEADER_SIZE)

        while (running && client.get() === self) {
            val headerBytes = try {
                readFully(input, headerBuf, 0, FrameCodec.HEADER_SIZE)
            } catch (e: IOException) {
                if (running && client.get() === self) Log.i(TAG, "读循环结束 ${self.label}：${e.message}")
                return
            }
            if (headerBytes < FrameCodec.HEADER_SIZE) return // EOF

            val header = FrameCodec.readHeader(headerBuf)
            if (header.size < 0 || header.size > FrameCodec.MAX_PAYLOAD) {
                // 长度不合法就没法继续同步了：帧头后面跟多少字节已经无从得知。
                // 断开比「猜」安全 —— 猜错会一路错到底。
                Log.w(TAG, "${self.label} 报了非法的 payload 长度 ${header.size}，断开")
                return
            }

            val payload = ByteArray(header.size)
            if (header.size > 0) {
                val got = try {
                    readFully(input, payload, 0, header.size)
                } catch (e: IOException) {
                    if (running && client.get() === self) Log.i(TAG, "读 payload 失败 ${self.label}：${e.message}")
                    return
                }
                if (got < header.size) return
            }

            try {
                dispatch(self, header, payload)
            } catch (e: Exception) {
                // 一条坏消息不该把连接搞掉：记录并从下一帧继续
                Log.w(TAG, "处理消息时出错（类型 ${header.type}）：${e.message}")
            }
        }
    }

    private fun dispatch(self: Client, header: FrameCodec.Header, payload: ByteArray) {
        when (header.type) {
            FrameCodec.TYPE_CONTROL -> {
                val json = String(payload, Charsets.UTF_8)
                val message = ControlChannel.parse(json)
                if (message == null) {
                    sendError(null, "BAD_JSON", "控制消息不是合法 JSON")
                    return
                }
                Log.i(TAG, "收到控制消息：$json")
                events.onControl(message)
            }

            FrameCodec.TYPE_PING -> self.sender.sendPong()

            // 视频方向是手机 → PC，反着来的包说明对面把协议理解错了。不静默。
            FrameCodec.TYPE_VIDEO, FrameCodec.TYPE_CONFIG ->
                Log.w(TAG, "${self.label} 发来了视频包（类型 ${header.type}），方向应该是反的，已忽略")

            FrameCodec.TYPE_PONG ->
                Log.w(TAG, "${self.label} 发来了 pong，但心跳是手机应、PC 发")

            else -> Log.w(TAG, "${self.label} 发了未知的包类型 ${header.type}，已忽略")
        }
    }

    private fun sendError(seq: Long?, code: String, msg: String) {
        sendControl(ControlChannel.errorEvent(seq, code, msg))
    }

    private fun dropClient(only: Client? = null) {
        val c = client.get() ?: return
        if (only != null && c !== only) return
        if (!client.compareAndSet(c, null)) return

        awaitKeyFrame = false
        c.sender.close()
        Log.i(TAG, "客户端已断开 ${c.label}")
        events.onClientChanged(null, null)
    }

    /**
     * 读满 [len] 个字节。
     *
     * 返回**实际读到的字节数**：读满就是 [len]，读到一半超时或对端关闭就少于 [len]。
     * 不抛超时异常 —— 探测阶段正是靠「一个字节都没读到」来识别裸流客户端的。
     */
    private fun readFully(input: InputStream, buf: ByteArray, off: Int, len: Int): Int {
        var read = 0
        while (read < len) {
            val n = try {
                input.read(buf, off + read, len - read)
            } catch (_: SocketTimeoutException) {
                return read
            }
            if (n < 0) return read // EOF
            read += n
        }
        return read
    }

    private fun closeQuietly(socket: Socket) {
        try {
            socket.close()
        } catch (e: IOException) {
            Log.w(TAG, "关闭套接字异常：${e.message}")
        }
    }
}
