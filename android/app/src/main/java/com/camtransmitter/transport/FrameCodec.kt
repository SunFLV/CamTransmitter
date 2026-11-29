package com.camtransmitter.transport

/**
 * 线路协议里**不依赖 Android 框架**的那一半：帧头编解码 + 握手常量。
 *
 * 单独拎出来是为了能在 PC 上单测。这一层一旦算错（偏移差一位、端序搞反），
 * 表现出来是「PC 端解不出画面 / 整条流报废」，而真机上极难定位到是哪个字节出的问题 ——
 * 值此一类的错误必须靠单测挡在前面。
 *
 * 全部**小端**，与 `docs/protocol.md` 第 1、2 节一致。
 */
object FrameCodec {

    // ---- 帧包类型（协议 §2）----

    const val TYPE_VIDEO = 0
    const val TYPE_CONFIG = 1
    const val TYPE_CONTROL = 2
    const val TYPE_PING = 3
    const val TYPE_PONG = 4

    /** 关键帧（IDR）。协议里还定义了 bit2(重复帧)，本轮还没用到。 */
    const val FLAG_KEY_FRAME = 0x01

    /**
     * **只对 `type=1` 配置包有意义**：置位表示这段配置是 HEVC（H.265），清位是 H.264。
     *
     * 为什么编码格式要跟着配置包走，而不是放进 `evt:state` 的 JSON 里：
     * 开机时 HDR 是关的（H.264），用户中途打开 HDR 会**在同一条 TCP 连接上**换成 HEVC。
     * PC 端必须在收到那段配置**之前或同时**知道该用哪个解码器 —— 放进状态 JSON 的话
     * 两者是两条独立的消息，配置包完全可能先到（新的编码器一旦开始吐帧就会发配置，
     * 而状态广播是控制通道上的另一条路径）。跟着包走就没有这个顺序问题。
     *
     * `evt:state.settings.hdr` 仍然告诉 PC「HDR 是不是真开着」，那是给界面用的；
     * **解码器初始化只认这个位**。
     */
    const val FLAG_CODEC_HEVC = 0x02

    /** 帧头固定 16 字节：type(1) + flags(1) + reserved(2) + ptsUs(8) + size(4)。 */
    const val HEADER_SIZE = 16

    // ---- 握手（协议 §1）----

    const val MAGIC_REQUEST = "CTXP"
    const val MAGIC_RESPONSE = "CTXV"
    const val VERSION = 1

    /** PC → 手机：magic(4) + version(1) + flags(1)。 */
    const val HANDSHAKE_REQUEST_SIZE = 6

    /** 手机 → PC 的定长部分：magic(4) + version(1) + codec(1) + reserved(1) + reserved(1) + jsonLength(4)。 */
    const val HANDSHAKE_RESPONSE_SIZE = 12

    /**
     * 单个包 payload 的上限。挡住坏客户端用超大 size 把我们 OOM 掉。
     *
     * 16 MB，**和 PC 端 FrameCodec.MaxPayload 必须一致**。原来是 1 MB，注释写着
     * 「视频帧最大也就几百 KB」—— 那是 1080p30 6 Mbps 的结论。码率上限提到 100 Mbps
     * 之后，4K60 的一个 IDR 轻松超过 1 MB，超出上限的表现是 PC 端**每几秒断一次**，
     * 而这边日志一切正常（我们照发不误），很容易误判成网络问题。
     */
    const val MAX_PAYLOAD = 16 shl 20 // 16 MB

    data class Header(val type: Int, val flags: Int, val ptsUs: Long, val size: Int) {
        val isKeyFrame: Boolean get() = (flags and FLAG_KEY_FRAME) != 0
    }

    /** 把 16 字节帧头写进 [dst] 的 [off] 处。不分配，供写路径复用缓冲。 */
    fun writeHeader(dst: ByteArray, off: Int, type: Int, flags: Int, ptsUs: Long, size: Int) {
        require(off >= 0 && off + HEADER_SIZE <= dst.size) { "帧头写越界" }
        dst[off] = type.toByte()
        dst[off + 1] = flags.toByte()
        dst[off + 2] = 0
        dst[off + 3] = 0
        putLongLe(dst, off + 4, ptsUs)
        putIntLe(dst, off + 12, size)
    }

    fun readHeader(src: ByteArray, off: Int = 0): Header {
        require(off >= 0 && off + HEADER_SIZE <= src.size) { "帧头读越界" }
        return Header(
            type = src[off].toInt() and 0xFF,
            flags = src[off + 1].toInt() and 0xFF,
            ptsUs = getLongLe(src, off + 4),
            size = getIntLe(src, off + 12),
        )
    }

    /** 这 4 个字节是不是协议握手魔数。**裸流客户端（ffplay）什么都不发**，靠超时区分。 */
    fun isHandshakeMagic(b: ByteArray, off: Int = 0): Boolean =
        b.size - off >= 4 &&
            b[off] == 'C'.code.toByte() &&
            b[off + 1] == 'T'.code.toByte() &&
            b[off + 2] == 'X'.code.toByte() &&
            b[off + 3] == 'P'.code.toByte()

    /**
     * 拼握手响应：定长头 + UTF-8 JSON。
     *
     * @param codec 0=H264 1=H265。本轮只有 H264。
     */
    fun buildHandshakeResponse(json: String, codec: Int = 0): ByteArray {
        val body = json.toByteArray(Charsets.UTF_8)
        val out = ByteArray(HANDSHAKE_RESPONSE_SIZE + body.size)
        out[0] = 'C'.code.toByte()
        out[1] = 'T'.code.toByte()
        out[2] = 'X'.code.toByte()
        out[3] = 'V'.code.toByte()
        out[4] = VERSION.toByte()
        out[5] = codec.toByte()
        out[6] = 0
        out[7] = 0
        putIntLe(out, 8, body.size)
        System.arraycopy(body, 0, out, HANDSHAKE_RESPONSE_SIZE, body.size)
        return out
    }

    // ---- 小端读写 ----

    fun putIntLe(dst: ByteArray, off: Int, value: Int) {
        dst[off] = (value and 0xFF).toByte()
        dst[off + 1] = (value ushr 8 and 0xFF).toByte()
        dst[off + 2] = (value ushr 16 and 0xFF).toByte()
        dst[off + 3] = (value ushr 24 and 0xFF).toByte()
    }

    fun getIntLe(src: ByteArray, off: Int): Int =
        (src[off].toInt() and 0xFF) or
            (src[off + 1].toInt() and 0xFF shl 8) or
            (src[off + 2].toInt() and 0xFF shl 16) or
            (src[off + 3].toInt() and 0xFF shl 24)

    fun putLongLe(dst: ByteArray, off: Int, value: Long) {
        for (i in 0 until 8) {
            dst[off + i] = (value ushr (8 * i) and 0xFF).toByte()
        }
    }

    fun getLongLe(src: ByteArray, off: Int): Long {
        var v = 0L
        for (i in 0 until 8) {
            v = v or ((src[off + i].toLong() and 0xFF) shl (8 * i))
        }
        return v
    }
}
