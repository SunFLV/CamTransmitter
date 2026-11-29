package com.camtransmitter.transport.rtmp

import java.io.ByteArrayOutputStream

/**
 * H.264 字节流转换：Annex-B ↔ AVCC，以及 AVCDecoderConfigurationRecord 的构造。
 *
 * MediaCodec 出来的视频帧和 `csd` 都是 **Annex-B**（`00 00 01` / `00 00 00 01` 起始码），
 * 而 FLV/RTMP 的 AVC 载荷要求 **AVCC**（每个 NAL 前面 4 字节大端长度）。
 * 这一步在**每个客户端的写线程**上做，不在编码器的 drain 线程上做 ——
 * 后者被阻塞会直接拖垮整条流水线。
 *
 * `csd` 的三种形状都要认：
 * 1. Annex-B（MediaCodec 的正常输出）；
 * 2. 长度前缀的 AVCC（某些设备的 csd 直接就是这个）；
 * 3. 已经是 AVCDecoderConfigurationRecord（首字节 1）—— 仍然重建一份，
 *    因为它的 `lengthSizeMinusOne` 未必是 3，而我们的输出固定按 4 字节写。
 */
object Avc {

    class Config(
        val sps: List<ByteArray>,
        val pps: List<ByteArray>,
        val record: ByteArray,
    )

    private const val NAL_SPS = 7
    private const val NAL_PPS = 8
    private const val NAL_AUD = 9
    private const val MAX_SPS_PPS = 31

    /** 从编码器交出来的 `csd` 解析 SPS/PPS；认不出来返回 null。 */
    fun parseCsd(csd: ByteArray): Config? {
        if (csd.isEmpty()) return null

        if (csd.size >= 7 && csd[0].toInt() == 1 && (csd[5].toInt() and 0x03) == 3) {
            parseRecord(csd)?.let { (sps, pps) ->
                return if (sps.isEmpty() || pps.isEmpty()) null else Config(sps, pps, buildRecord(sps, pps))
            }
        }

        val nals = splitAnnexB(csd, csd.size) ?: splitAvcc(csd, csd.size) ?: return null
        val sps = nals.filter { nalType(it) == NAL_SPS }
        val pps = nals.filter { nalType(it) == NAL_PPS }
        if (sps.isEmpty() || pps.isEmpty()) return null
        return Config(sps, pps, buildRecord(sps, pps))
    }

    /**
     * Annex-B 帧 → AVCC。已经有长度前缀的输入直接原样搬。
     *
     * AUD（类型 9）丢掉：FLV 的 AVC 载荷不需要它，留着只会让部分解码器多一次空转。
     *
     * @return AVCC 数据；输入不是合法 H.264 字节流时返回 null（调用方跳过这一帧）。
     */
    fun annexBToAvcc(data: ByteArray, size: Int): ByteArray? {
        if (size <= 0) return null

        val nals = splitAnnexB(data, size) ?: splitAvcc(data, size) ?: return null

        var total = 0
        val kept = ArrayList<ByteArray>(nals.size)
        for (nal in nals) {
            if (nal.isEmpty() || nalType(nal) == NAL_AUD) continue
            kept.add(nal)
            total += 4 + nal.size
        }
        if (kept.isEmpty()) return null

        val out = ByteArray(total)
        var pos = 0
        for (nal in kept) {
            out[pos] = ((nal.size ushr 24) and 0xFF).toByte()
            out[pos + 1] = ((nal.size ushr 16) and 0xFF).toByte()
            out[pos + 2] = ((nal.size ushr 8) and 0xFF).toByte()
            out[pos + 3] = (nal.size and 0xFF).toByte()
            pos += 4
            nal.copyInto(out, pos)
            pos += nal.size
        }
        return out
    }

    /** 第一个 NAL 是不是 IDR。KeyFrame 标志缺失时的兜底判断。 */
    fun isIdr(avcc: ByteArray, size: Int): Boolean {
        if (size < 5) return false
        val len = ((avcc[0].toInt() and 0xFF) shl 24) or ((avcc[1].toInt() and 0xFF) shl 16) or
            ((avcc[2].toInt() and 0xFF) shl 8) or (avcc[3].toInt() and 0xFF)
        if (len <= 0 || 4 + len > size) return false
        return (avcc[4].toInt() and 0x1F) == 5
    }

    // ------------------------------------------------------------ 构造配置记录

    private fun buildRecord(sps: List<ByteArray>, pps: List<ByteArray>): ByteArray {
        val first = sps.firstOrNull { it.size >= 4 && nalType(it) == NAL_SPS }
            ?: throw IllegalArgumentException("没有可用的 SPS")
        val numSps = sps.size.coerceAtMost(MAX_SPS_PPS)
        val numPps = pps.size.coerceAtMost(MAX_SPS_PPS)

        val out = ByteArrayOutputStream(64)
        out.write(0x01)                       // configurationVersion
        out.write(first[1].toInt() and 0xFF)  // AVCProfileIndication
        out.write(first[2].toInt() and 0xFF)  // profile_compatibility
        out.write(first[3].toInt() and 0xFF)  // AVCLevelIndication
        out.write(0xFF)                       // 6 位保留 + lengthSizeMinusOne=3
        out.write(0xE0 or numSps)             // 3 位保留 + SPS 数量
        for (i in 0 until numSps) {
            val n = sps[i]
            writeU16(out, n.size)
            out.write(n)
        }
        // ⚠️ PPS 数量是**完整 1 字节**，没有 3 位保留位 —— 只有上面的 SPS 数量有。
        // 这里曾经误写成 `0xE0 or numPps`（=225），FFmpeg 读完第一个 PPS 后
        // 继续按 225 个去读，撞上 High-profile 扩展就报 "Error decoding the extradata"。
        out.write(numPps)
        for (i in 0 until numPps) {
            val n = pps[i]
            writeU16(out, n.size)
            out.write(n)
        }

        // High 系列 profile 要求后面再跟一段扩展。我们 SDR 的 H.264 固定是 4:2:0 8-bit：
        // chroma_format_idc=1、两个 bit_depth_minus8=0、没有 SPS extension。
        // 写成别的值会让解码器按错误位深/色度初始化，画面直接是花的。
        val profile = first[1].toInt() and 0xFF
        if (profile == 100 || profile == 110 || profile == 122 || profile == 144) {
            out.write(0xFD) // 111111 + chroma_format_idc(1)
            out.write(0xF8) // 11111 + bit_depth_luma_minus8(0)
            out.write(0xF8) // 11111 + bit_depth_chroma_minus8(0)
            out.write(0x00) // numOfSequenceParameterSetExt
        }
        return out.toByteArray()
    }

    private fun parseRecord(csd: ByteArray): Pair<List<ByteArray>, List<ByteArray>>? {
        var pos = 6
        val numSps = csd[5].toInt() and 0x1F
        if (numSps <= 0) return null
        val sps = ArrayList<ByteArray>(numSps)
        repeat(numSps) {
            if (pos + 2 > csd.size) return null
            val len = ((csd[pos].toInt() and 0xFF) shl 8) or (csd[pos + 1].toInt() and 0xFF)
            pos += 2
            if (len <= 0 || pos + len > csd.size) return null
            sps.add(csd.copyOfRange(pos, pos + len))
            pos += len
        }
        if (pos >= csd.size) return null
        val numPps = csd[pos++].toInt() and 0xFF
        if (numPps <= 0) return null
        val pps = ArrayList<ByteArray>(numPps)
        repeat(numPps) {
            if (pos + 2 > csd.size) return null
            val len = ((csd[pos].toInt() and 0xFF) shl 8) or (csd[pos + 1].toInt() and 0xFF)
            pos += 2
            if (len <= 0 || pos + len > csd.size) return null
            pps.add(csd.copyOfRange(pos, pos + len))
            pos += len
        }
        return sps to pps
    }

    // ------------------------------------------------------------ NAL 切分

    private fun nalType(nal: ByteArray): Int = if (nal.isEmpty()) -1 else nal[0].toInt() and 0x1F

    /**
     * 按起始码切 Annex-B。找不到起始码返回 null。
     *
     * 搜 `00 00 01` 就够了：4 字节起始码 `00 00 00 01` 会在第二个字节处命中，
     * 而 NAL 的起点正好是命中位置 + 3，不需要再做偏移修正。
     */
    private fun splitAnnexB(data: ByteArray, size: Int): List<ByteArray>? {
        var i = 0
        var found = false
        while (i + 2 < size) {
            if (data[i].toInt() == 0 && data[i + 1].toInt() == 0 && data[i + 2].toInt() == 1) {
                found = true
                break
            }
            i++
        }
        if (!found) return null

        val out = ArrayList<ByteArray>()
        var start = -1
        i = 0
        while (i + 2 < size) {
            if (data[i].toInt() == 0 && data[i + 1].toInt() == 0 && data[i + 2].toInt() == 1) {
                if (start >= 0) addTrimmed(data, start, i, out)
                i += 3
                start = i
            } else {
                i++
            }
        }
        if (start >= 0) addTrimmed(data, start, size, out)
        return out
    }

    /** 末尾的 0 是 `trailing_zero_8bits`，不是 NAL 内容，剪掉。 */
    private fun addTrimmed(data: ByteArray, start: Int, end: Int, out: MutableList<ByteArray>) {
        var e = end
        while (e > start && data[e - 1].toInt() == 0) e--
        if (e > start) out.add(data.copyOfRange(start, e))
    }

    /**
     * 按 AVCC 的 4 字节长度前缀切。长度必须**正好**走完缓冲区，
     * 否则说明这段数据不是 AVCC（比如是损坏的 Annex-B），返回 null 让调用方换一条路。
     */
    private fun splitAvcc(data: ByteArray, size: Int): List<ByteArray>? {
        var pos = 0
        val out = ArrayList<ByteArray>()
        while (pos + 4 <= size) {
            val len = ((data[pos].toInt() and 0xFF) shl 24) or ((data[pos + 1].toInt() and 0xFF) shl 16) or
                ((data[pos + 2].toInt() and 0xFF) shl 8) or (data[pos + 3].toInt() and 0xFF)
            pos += 4
            if (len <= 0 || pos + len > size) return null
            out.add(data.copyOfRange(pos, pos + len))
            pos += len
        }
        return if (pos == size) out else null
    }

    private fun writeU16(out: ByteArrayOutputStream, v: Int) {
        out.write((v ushr 8) and 0xFF)
        out.write(v and 0xFF)
    }
}
