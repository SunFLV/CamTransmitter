package com.camtransmitter.transport.rtmp

import java.io.IOException
import java.io.OutputStream

/**
 * 出站 chunk 封装。
 *
 * 策略刻意保守：**每条消息的首块都用 fmt0 全头，续块一律 fmt3**。
 * 规范允许把时间戳/长度压缩成 fmt1/fmt2，但那要维护一整套 per-csid 的增量状态，
 * 省下的每帧十来个字节在视频面前毫无意义，换来的是「某天某个客户端解析器
 * 不认这种压缩」的一类难查问题。
 *
 * 时间戳 ≥ 0xFFFFFF 时用扩展时间戳；**每个 fmt3 续块都要重复这 4 字节**，
 * 少了它，播放器在长连接（约 4.6 小时）之后会把后续 chunk 的时间戳算错。
 *
 * `writeMessage` 内部**不加锁**：所有调用方（读线程回 ping、写线程发媒体）
 * 必须共用 `RtmpSession.writeLock`。chunk 流是有状态的，交错写会直接产生坏流。
 */
class RtmpChunkWriter(private val out: OutputStream) {

    companion object {
        const val DEFAULT_CHUNK_SIZE = 128
        const val MAX_EXTENDED = 0xFFFFFF
    }

    var chunkSize: Int = DEFAULT_CHUNK_SIZE
        private set

    fun writeMessage(
        csid: Int,
        type: Int,
        msid: Int,
        timestampMs: Long,
        payload: ByteArray,
        offset: Int = 0,
        size: Int = payload.size,
    ) {
        require(csid in 2..63) { "csid 必须能用 1 字节基本头表示：$csid" }
        val extended = timestampMs >= MAX_EXTENDED
        val tsField = if (extended) MAX_EXTENDED else timestampMs.toInt()

        // ---- 首块：fmt0 ----
        out.write((0 shl 6) or csid)
        writeU24(tsField)
        writeU24(size)
        out.write(type)
        writeLe32(msid)
        if (extended) writeBe32(timestampMs)

        var off = offset
        var remaining = size
        val first = minOf(chunkSize, remaining)
        if (first > 0) {
            out.write(payload, off, first)
            off += first
            remaining -= first
        }

        // ---- 续块：fmt3 ----
        while (remaining > 0) {
            out.write(0xC0 or csid)
            if (extended) writeBe32(timestampMs)
            val n = minOf(chunkSize, remaining)
            out.write(payload, off, n)
            off += n
            remaining -= n
        }
    }

    /**
     * 发 Set Chunk Size 并更新本地状态。
     *
     * **先发消息再改 `chunkSize`**：这条控制消息本身必须按旧尺寸切块。
     */
    fun setChunkSize(n: Int) {
        if (n !in 1..0xFFFFFF) throw IOException("非法 chunk size：$n")
        writeMessage(2, 1, 0, 0, u32(n))
        chunkSize = n
    }

    fun windowAckSize(n: Int) {
        writeMessage(2, 5, 0, 0, u32(n))
    }

    fun setPeerBandwidth(n: Int, limitType: Int) {
        val payload = ByteArray(5)
        payload[0] = ((n ushr 24) and 0xFF).toByte()
        payload[1] = ((n ushr 16) and 0xFF).toByte()
        payload[2] = ((n ushr 8) and 0xFF).toByte()
        payload[3] = (n and 0xFF).toByte()
        payload[4] = limitType.toByte()
        writeMessage(2, 6, 0, 0, payload)
    }

    /** User Control。事件 6 = PingRequest，7 = PingResponse。 */
    fun userControl(event: Int, value: Int) {
        val payload = ByteArray(6)
        payload[0] = ((event ushr 8) and 0xFF).toByte()
        payload[1] = (event and 0xFF).toByte()
        payload[2] = ((value ushr 24) and 0xFF).toByte()
        payload[3] = ((value ushr 16) and 0xFF).toByte()
        payload[4] = ((value ushr 8) and 0xFF).toByte()
        payload[5] = (value and 0xFF).toByte()
        writeMessage(2, 4, 0, 0, payload)
    }

    fun acknowledgement(totalBytes: Long) {
        writeMessage(2, 3, 0, 0, u32((totalBytes and 0xFFFFFFFFL).toInt()))
    }

    fun flush() {
        out.flush()
    }

    private fun u32(v: Int): ByteArray = byteArrayOf(
        ((v ushr 24) and 0xFF).toByte(),
        ((v ushr 16) and 0xFF).toByte(),
        ((v ushr 8) and 0xFF).toByte(),
        (v and 0xFF).toByte(),
    )

    private fun writeU24(v: Int) {
        out.write((v ushr 16) and 0xFF)
        out.write((v ushr 8) and 0xFF)
        out.write(v and 0xFF)
    }

    private fun writeBe32(v: Long) {
        out.write(((v ushr 24) and 0xFF).toInt())
        out.write(((v ushr 16) and 0xFF).toInt())
        out.write(((v ushr 8) and 0xFF).toInt())
        out.write((v and 0xFF).toInt())
    }

    private fun writeLe32(v: Int) {
        out.write(v and 0xFF)
        out.write((v ushr 8) and 0xFF)
        out.write((v ushr 16) and 0xFF)
        out.write((v ushr 24) and 0xFF)
    }
}
