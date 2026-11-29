package com.camtransmitter.transport

import android.util.Log
import java.io.IOException
import java.io.OutputStream
import java.net.Socket

/**
 * 一个客户端连接的写侧。**两种模式共用这一份代码**，区别只在 [mode]：
 *
 * - **[TcpServer.Mode.RAW]** —— 裸 Annex-B 直接灌进去，一个字节都不加。`ffplay -f h264` 走这条。
 * - **[TcpServer.Mode.PROTOCOL]** —— 每个帧前面加 16 字节帧头（协议 §2）。
 *
 * 两种模式发出去的视频字节是**包含关系**：RAW 的内容正是 PROTOCOL 里 `type=0` 包的 payload
 * （外加 SPS/PPS 前置）。所以 M1 那条路不是一次性代码，它是协议的一个子集。
 *
 * 线程：编码器的 drain 线程调 [sendVideo]，控制通道的 reader 线程调 [sendControl]，
 * 两条线程都会写同一个 socket，所以整个类的写操作都在 [lock] 里串行。
 */
internal class FrameSender(
    private val socket: Socket,
    val mode: TcpServer.Mode,
) {

    private val out: OutputStream = socket.getOutputStream()

    /** 串行所有写操作。加锁的粒度是**一整个包**，不能只锁单次 write。 */
    private val lock = Any()

    /** 复用一块 16 字节的头，省掉每帧一次分配。只在 [lock] 内用。 */
    private val header = ByteArray(FrameCodec.HEADER_SIZE)

    /** 上一次发出去的 SPS/PPS。靠**对象身份**比较就够 —— 编码器每次捕获都会新建一个数组。 */
    private var lastConfig: ByteArray? = null

    /** 上一次发出去的配置是哪一档编码。和 [lastConfig] 一起判定「这段配置 PC 见过了没」。 */
    private var lastConfigHevc = false

    /**
     * 发一帧视频。
     *
     * @param csd 当前 SPS/PPS，可为 null（编码器还没吐出来）。由调用方现取，
     *            因为这个类不该持有编码器；而 [com.camtransmitter.encode.VideoEncoder.csd]
     *            是 volatile 的，取得很便宜。
     * @param hevc 当前编码格式是不是 HEVC。**每帧都要现取**，不能缓存 ——
     *             用户开 HDR 会在同一条连接上把编码格式换掉（见 [FrameCodec.FLAG_CODEC_HEVC]）。
     * @throws IOException 写失败。调用方（[TcpServer]）负责断开这个客户端。
     */
    fun sendVideo(
        data: ByteArray,
        size: Int,
        ptsUs: Long,
        isKeyFrame: Boolean,
        csd: ByteArray?,
        hevc: Boolean,
    ) {
        synchronized(lock) {
            when (mode) {
                TcpServer.Mode.RAW -> {
                    // 关键帧前重新插入 SPS/PPS —— 拆开之前编码器是在自己的缓冲里拼的，
                    // 这里拼出来的字节序列与那时**逐字节一致**，ffplay 不受影响。
                    if (isKeyFrame && csd != null) out.write(csd, 0, csd.size)
                    out.write(data, 0, size)
                }

                TcpServer.Mode.PROTOCOL -> {
                    // 配置变了（含第一次拿到）就先补一个 type=1 包。PC 端在收到它之前不解码。
                    // 换分辨率 / 开关 HDR 都会重建编码器，于是 csd 换了个对象、编码格式也可能变，
                    // 两个条件任一成立就要重发。
                    if (isKeyFrame && csd != null && (csd !== lastConfig || hevc != lastConfigHevc)) {
                        val configFlags = if (hevc) FrameCodec.FLAG_CODEC_HEVC else 0
                        writePacketLocked(FrameCodec.TYPE_CONFIG, configFlags, 0L, csd, 0, csd.size)
                        lastConfig = csd
                        lastConfigHevc = hevc
                    }
                    val flags = if (isKeyFrame) FrameCodec.FLAG_KEY_FRAME else 0
                    writePacketLocked(FrameCodec.TYPE_VIDEO, flags, ptsUs, data, 0, size)
                }
            }
        }
    }

    /** 发一条控制通道 JSON（协议 §3）。 */
    @Throws(IOException::class)
    fun sendControl(json: String) {
        val body = json.toByteArray(Charsets.UTF_8)
        synchronized(lock) {
            writePacketLocked(FrameCodec.TYPE_CONTROL, 0, 0L, body, 0, body.size)
        }
    }

    /**
     * 握手响应：定长头 + JSON，**不是**帧包格式（协议 §1.2）。
     *
     * 只在 reader 线程起跑前调用一次，此时还没有帧会写进来，但仍然走锁 ——
     * 「只在某条线程上调用」这种约定是将来最容易破的那种。
     */
    @Throws(IOException::class)
    fun sendHandshake(json: String) {
        val bytes = FrameCodec.buildHandshakeResponse(json)
        synchronized(lock) { out.write(bytes, 0, bytes.size) }
    }

    /**
     * 心跳应答：一个**空的 type=4 包**（协议 §4）。
     *
     * 心跳刻意不走控制通道的 JSON：它是纯保活，不该在应用层再解析一遍 JSON，
     * 也不该被 `evt:*` 那些真正的状态消息挤在同一个顺序里。
     */
    @Throws(IOException::class)
    fun sendPong() {
        synchronized(lock) {
            FrameCodec.writeHeader(header, 0, FrameCodec.TYPE_PONG, 0, 0L, 0)
            out.write(header, 0, FrameCodec.HEADER_SIZE)
        }
    }

    fun close() {
        try {
            socket.close()
        } catch (e: IOException) {
            Log.w(TAG, "关闭套接字异常：${e.message}")
        }
    }

    /**
     * 帧头 + payload 分两次 write。
     *
     * 开着小端序和 TCP_NODELAY，这两次 write 在极端情况下会发出两个 TCP 段 —— 不影响正确性，
     * 30fps 下每秒多几十个段可以忽略。**不合并成一个数组**是因为那要给每帧多拷一遍
     * payload（1080p 一帧上百 KB），为了省几十个报文头去动热路径不划算。
     */
    @Throws(IOException::class)
    private fun writePacketLocked(type: Int, flags: Int, ptsUs: Long, data: ByteArray, off: Int, size: Int) {
        FrameCodec.writeHeader(header, 0, type, flags, ptsUs, size)
        out.write(header, 0, FrameCodec.HEADER_SIZE)
        out.write(data, off, size)
    }

    companion object {
        private const val TAG = "FrameSender"
    }
}
