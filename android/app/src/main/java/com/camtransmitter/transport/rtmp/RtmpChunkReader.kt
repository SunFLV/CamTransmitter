package com.camtransmitter.transport.rtmp

import java.io.EOFException
import java.io.IOException
import java.io.InputStream

/** 从客户端收到的一条完整 RTMP 消息（已经跨 chunk 拼好）。 */
class RtmpMessage(
    val csid: Int,
    val type: Int,
    val msid: Int,
    val timestamp: Long,
    val payload: ByteArray,
)

/**
 * 入站 chunk 解析。
 *
 * 只承担「字节 → 消息」这一层，不解释命令。每个 csid 各有一份分片状态：
 * 一条消息可能被拆成很多个 chunk，而且不同 csid 的 chunk 可以交错出现。
 *
 * 版本字段和扩展时间戳按 RTMP 1.0 处理：
 * - 3 字节时间戳/增量等于 0xFFFFFF 时，后面紧跟 4 字节大端真实值；
 * - **该消息的每个 fmt3 续块都要重复这 4 字节**（FFmpeg 的发送端就是这么写的）。
 *
 * 单条消息上限 1 MiB。命令报文只有几十字节，超过这个数一定是坏客户端，
 * 与其分配一个巨大的数组，不如直接断开这条连接。
 */
class RtmpChunkReader(private val input: InputStream) {

    companion object {
        private const val MAX_MESSAGE = 1 shl 20
        private const val DEFAULT_CHUNK_SIZE = 128
    }

    var chunkSize: Int = DEFAULT_CHUNK_SIZE
        private set

    /** 累计读到的字节数，用于回 Acknowledgement。 */
    var bytesRead: Long = 0L
        private set

    private class State {
        /** 最近一次非 fmt3 的消息头类型；fmt3 新消息要用它决定时间戳怎么算。 */
        var fmt: Int = 0
        var timestamp: Long = 0
        var tsDelta: Long = 0
        var messageLength: Int = 0
        var messageType: Int = 0
        var msid: Int = 0
        var extended: Boolean = false
        var payload: ByteArray? = null
        var payloadLen: Int = 0
    }

    private val states = HashMap<Int, State>()

    /** 客户端通过 Set Chunk Size（类型 1）通告的新值。 */
    fun applyChunkSize(n: Int) {
        if (n in 1..0xFFFFFF) chunkSize = n else throw IOException("非法的 chunk size：$n")
    }

    /**
     * 读一条完整消息。对端在消息边界干净断开时返回 null。
     *
     * 中途断开、长度非法、AMF 层之外的协议破坏都抛 [IOException]，由会话层关掉这一条连接。
     */
    fun readMessage(): RtmpMessage? {
        while (true) {
            val b0 = readByteOrNull() ?: return null
            val fmt = b0 ushr 6
            val csid = when (val low = b0 and 0x3F) {
                0 -> 64 + readByte()
                1 -> 64 + readByte() + (readByte() shl 8)
                else -> low
            }

            val st = states.getOrPut(csid) { State() }

            if (fmt <= 2 && st.payload != null) {
                // 同一条 csid 上半条消息还没拼完就来了新头：这条流已经坏了，丢掉半条继续。
                st.payload = null
                st.payloadLen = 0
            }

            when (fmt) {
                0 -> {
                    val ts = readU24()
                    val len = readU24()
                    val type = readByte()
                    val msid = readLe32()
                    st.fmt = 0
                    st.extended = ts == 0xFFFFFF
                    st.timestamp = if (st.extended) readBe32() else ts.toLong()
                    st.tsDelta = 0
                    st.messageLength = checkedLength(len)
                    st.messageType = type
                    st.msid = msid
                    startMessage(st)
                }

                1 -> {
                    val delta = readU24()
                    val len = readU24()
                    val type = readByte()
                    st.fmt = 1
                    st.extended = delta == 0xFFFFFF
                    st.tsDelta = if (st.extended) readBe32() else delta.toLong()
                    st.timestamp += st.tsDelta
                    st.messageLength = checkedLength(len)
                    st.messageType = type
                    startMessage(st)
                }

                2 -> {
                    val delta = readU24()
                    st.fmt = 2
                    st.extended = delta == 0xFFFFFF
                    st.tsDelta = if (st.extended) readBe32() else delta.toLong()
                    st.timestamp += st.tsDelta
                    st.messageLength = checkedLength(st.messageLength)
                    startMessage(st)
                }

                else -> { // fmt == 3
                    // 续块和「新消息」都可能带扩展时间戳，且必须无条件读掉。
                    val ext = if (st.extended) readBe32() else -1L
                    if (st.payload == null) {
                        // 上一条已经读完，这是一个沿用旧头的新消息
                        if (st.fmt == 0) {
                            if (ext >= 0) st.timestamp = ext
                        } else {
                            if (ext >= 0) st.tsDelta = ext
                            st.timestamp += st.tsDelta
                        }
                        startMessage(st)
                    }
                }
            }

            val payload = st.payload ?: continue
            val remaining = st.messageLength - st.payloadLen
            val want = minOf(chunkSize, remaining)
            if (want > 0) {
                readFullyInto(payload, st.payloadLen, want)
                st.payloadLen += want
            }
            if (st.payloadLen >= st.messageLength) {
                val msg = RtmpMessage(csid, st.messageType, st.msid, st.timestamp, payload)
                st.payload = null
                st.payloadLen = 0
                return msg
            }
        }
    }

    private fun startMessage(st: State) {
        // 长度为 0 的消息（极少数控制报文）直接给一个空数组，下面的循环会立刻收下它。
        st.payload = if (st.messageLength == 0) ByteArray(0) else ByteArray(st.messageLength)
        st.payloadLen = 0
    }

    private fun checkedLength(len: Int): Int {
        if (len < 0 || len > MAX_MESSAGE) throw IOException("RTMP 消息长度非法：$len")
        return len
    }

    private fun readByteOrNull(): Int? {
        val b = input.read()
        if (b < 0) return null
        bytesRead++
        return b
    }

    private fun readByte(): Int = readByteOrNull() ?: throw EOFException("chunk 头读到一半就断了")

    private fun readU24(): Int =
        (readByte() shl 16) or (readByte() shl 8) or readByte()

    private fun readBe32(): Long =
        (readByte().toLong() shl 24) or
            (readByte().toLong() shl 16) or
            (readByte().toLong() shl 8) or
            readByte().toLong()

    private fun readLe32(): Int =
        readByte() or (readByte() shl 8) or (readByte() shl 16) or (readByte() shl 24)

    private fun readFullyInto(buf: ByteArray, off: Int, len: Int) {
        var done = 0
        while (done < len) {
            val r = input.read(buf, off + done, len - done)
            if (r < 0) throw EOFException("消息读到一半就断了（已读 ${off + done}/${off + len}）")
            done += r
            bytesRead += r
        }
    }
}
