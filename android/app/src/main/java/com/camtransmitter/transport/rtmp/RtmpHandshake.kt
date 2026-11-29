package com.camtransmitter.transport.rtmp

import java.io.EOFException
import java.io.InputStream
import java.io.OutputStream
import java.security.SecureRandom
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec

/**
 * RTMP 服务端握手。
 *
 * ## 为什么必须实现 digest（complex）握手
 *
 * 老式 simple 握手在 C1 的版本字段里写 0，服务端把 C1 原样回给客户端即可。
 * 但 FFmpeg / OBS 带的 librtmp 客户端会发 **complex** 握手：C1 里埋一段
 * HMAC-SHA256 摘要，服务端必须回一个同样带摘要的 S1，再回一个用 C1 摘要算出来的 S2。
 * 摘要不对，客户端在握手阶段就直接断开 —— 表现是「连上就重置」，连一条 RTMP 命令都看不到。
 *
 * 所以这里两条路都实现：**版本字段非零且摘要对得上**才走 complex，否则退回 simple。
 * FFmpeg 在 simple 模式下发的版本就是 0，绝不能无条件按 complex 处理。
 *
 * ## 常量来源
 *
 * 三个密钥串是本机 `third_party/ffmpeg-lgpl-shared/bin/avformat-62.dll` 里逐字节核对过的：
 * 两段版本字符串后面紧跟同一段 32 字节常量。拼起来就是握手规范里的 62/68 字节密钥。
 *
 * ## 摘要偏移：schema 0，且是**字节和**不是 BE32
 *
 *     offset = 12 + (buf[8] + buf[9] + buf[10] + buf[11]) % 728
 *
 * 这四个字节无论当字节和还是当 BE32 都是可以的（规范写的是和），但实现之间
 * 是按「和」对齐的 —— 写成 BE32 时大多数输入会算出不同的偏移，然后摘要校验失败。
 * 这里跟规范走字节和。
 *
 * ## 四段摘要/签名用的密钥不一样（用 ffprobe 实测过，别「统一」它们）
 *
 * | 用途 | 密钥 |
 * |---|---|
 * | C1 里那段摘要 | `PLAYER_KEY`（30 字节纯字符串） |
 * | S1 里那段摘要 | `SERVER_KEY`（36 字节纯字符串） |
 * | S2 尾部 32 字节签名 | `HMAC(SERVER_KEY + KEY2, C1 摘要)` |
 * | C2 尾部 32 字节签名 | `HMAC(PLAYER_KEY + KEY2, S1 摘要)` |
 *
 * 后两个不是静态密钥：先拿对端第一包里那 32 字节摘要当**消息**、本方 62/68 字节
 * 长密钥当**密钥**再 HMAC 一次，得到的 32 字节才是第二包签名的密钥。
 * 曾经把表里后两行写成静态的 `PLAYER_KEY + KEY2` / `SERVER_KEY + KEY2`，
 * 结果 S1 校验通过、S2 校验被 ffprobe 判 `Signature mismatch` —— 就是这里错的。
 */
object RtmpHandshake {

    private const val HANDSHAKE_SIZE = 1536
    private const val VERSION = 3

    /** 0.0.0.0 之外的「无版本」标记，nginx / SRS 用同一组字节。 */
    private val SERVER_VERSION = byteArrayOf(0x0D, 0x0E, 0x0A, 0x0D)

    private val PLAYER_KEY = "Genuine Adobe Flash Player 001".toByteArray(Charsets.US_ASCII)
    private val SERVER_KEY = "Genuine Adobe Flash Media Server 001".toByteArray(Charsets.US_ASCII)

    private val KEY2 = byteArrayOf(
        0xF0.toByte(), 0xEE.toByte(), 0xC2.toByte(), 0x4A,
        0x80.toByte(), 0x68, 0xBE.toByte(), 0xE8.toByte(),
        0x2E, 0x00, 0xD0.toByte(), 0xD1.toByte(),
        0x02, 0x9E.toByte(), 0x7E, 0x57,
        0x6E, 0xEC.toByte(), 0x5D, 0x2D,
        0x29, 0x80.toByte(), 0x6F, 0xAB.toByte(),
        0x93.toByte(), 0xB8.toByte(), 0xE6.toByte(), 0x36,
        0xCF.toByte(), 0xEB.toByte(), 0x31, 0xAE.toByte(),
    )

    private val random = SecureRandom()

    /**
     * 完成一次服务端握手。成功返回 true；读不到完整的握手包（对端断开）返回 false。
     *
     * [log] 只在握手阶段用，必须打出 complex/simple 的选择和摘要校验结果 ——
     * 这是「客户端连上就断」时唯一能定位问题的信息。
     */
    fun serverHandshake(input: InputStream, output: OutputStream, log: (String) -> Unit): Boolean {
        val c0 = readFully(input, 1)
        if (c0[0].toInt() and 0xFF != VERSION) {
            log("C0 版本不是 3（0x%02X），按 RTMP 3 继续".format(c0[0].toInt() and 0xFF))
        }

        val c1 = readFully(input, HANDSHAKE_SIZE)

        val version = be32(c1, 4)
        val c1DigestOffset = digestOffset(c1)
        val digestOk = version != 0L && verifyClientDigest(c1, c1DigestOffset)
        val complex = version != 0L && digestOk
        log(
            "C1 version=$version digest=" + (if (digestOk) "ok" else if (version == 0L) "n/a" else "bad") +
                " -> " + (if (complex) "complex" else "simple"),
        )

        val s1 = ByteArray(HANDSHAKE_SIZE)
        val s2 = ByteArray(HANDSHAKE_SIZE)

        // S1 开头 4 字节是时间戳（客户端只用它估算 RTT，回 0 也行），
        // 后面 4 字节是版本；complex 摘要的偏移正好是按 8..11 这四个字节算的。
        putBe32(s1, 0, System.currentTimeMillis() and 0xFFFFFFFFL)
        val s1DigestOffset: Int
        if (complex) {
            System.arraycopy(SERVER_VERSION, 0, s1, 4, 4)
            randomBytesInto(s1, 8, HANDSHAKE_SIZE - 8)
            val off = digestOffset(s1)
            s1DigestOffset = off
            hmac(SERVER_KEY, s1, 0, off, s1, off + 32, HANDSHAKE_SIZE - off - 32)
                .copyInto(s1, off)
        } else {
            s1DigestOffset = 0
            // simple：版本字段必须是 0，客户端据此知道这是老式握手
            // （s1[4..7] 上面已经全 0 了）
            randomBytesInto(s1, 8, HANDSHAKE_SIZE - 8)
        }

        if (complex) {
            randomBytesInto(s2, 0, 1504)
            // 会话密钥 = HMAC(服务端完整密钥, C1 里的 32 字节摘要)
            val sessionKey = hmac(concat(SERVER_KEY, KEY2), c1, c1DigestOffset, 32)
            hmac(sessionKey, s2, 0, 1504).copyInto(s2, 1504)
        } else {
            // simple：S2 是 C1 的逐字节拷贝
            c1.copyInto(s2)
        }

        val out = ByteArray(1 + 2 * HANDSHAKE_SIZE)
        out[0] = VERSION.toByte()
        s1.copyInto(out, 1)
        s2.copyInto(out, 1 + HANDSHAKE_SIZE)
        output.write(out)
        output.flush()

        // C2 读掉即可。complex 下可以校验，但**不匹配不拒绝**：
        // 不同实现的 C2 签名细节有差异，这里严格校验只会把能用的客户端挡在门外。
        val c2 = try {
            readFully(input, HANDSHAKE_SIZE)
        } catch (e: EOFException) {
            log("读 C2 时对端断开")
            return false
        }
        if (complex) {
            // C2 的会话密钥 = HMAC(播放器完整密钥, S1 里的 32 字节摘要)
            val sessionKey = hmac(concat(PLAYER_KEY, KEY2), s1, s1DigestOffset, 32)
            val expected = hmac(sessionKey, c2, 0, 1504)
            var mismatch = 0
            for (i in 0 until 32) {
                if (expected[i] != c2[1504 + i]) mismatch++
            }
            if (mismatch != 0) log("C2 摘要不匹配（$mismatch/32 字节），继续")
        }
        return true
    }

    /** schema 0 的摘要偏移。调用方保证 buf.size >= 12。 */
    private fun digestOffset(buf: ByteArray): Int {
        val sum = (buf[8].toInt() and 0xFF) + (buf[9].toInt() and 0xFF) +
            (buf[10].toInt() and 0xFF) + (buf[11].toInt() and 0xFF)
        return 12 + sum % 728
    }

    private fun verifyClientDigest(c1: ByteArray, off: Int): Boolean {
        // 先把「去掉摘要字段」的 1504 字节拼出来，再做一次 HMAC
        val without = ByteArray(HANDSHAKE_SIZE - 32)
        System.arraycopy(c1, 0, without, 0, off)
        System.arraycopy(c1, off + 32, without, off, HANDSHAKE_SIZE - off - 32)
        val expected = hmac(PLAYER_KEY, without)
        for (i in 0 until 32) {
            if (expected[i] != c1[off + i]) return false
        }
        return true
    }

    private fun hmac(key: ByteArray, data: ByteArray): ByteArray =
        hmac(key, data, 0, data.size)

    private fun hmac(key: ByteArray, data: ByteArray, off: Int, len: Int): ByteArray {
        val mac = Mac.getInstance("HmacSHA256")
        mac.init(SecretKeySpec(key, "HmacSHA256"))
        mac.update(data, off, len)
        return mac.doFinal()
    }

    private fun hmac(
        key: ByteArray,
        a: ByteArray, aOff: Int, aLen: Int,
        b: ByteArray, bOff: Int, bLen: Int,
    ): ByteArray {
        val mac = Mac.getInstance("HmacSHA256")
        mac.init(SecretKeySpec(key, "HmacSHA256"))
        mac.update(a, aOff, aLen)
        mac.update(b, bOff, bLen)
        return mac.doFinal()
    }

    private fun concat(a: ByteArray, b: ByteArray): ByteArray {
        val r = ByteArray(a.size + b.size)
        a.copyInto(r, 0)
        b.copyInto(r, a.size)
        return r
    }

    private fun randomBytesInto(buf: ByteArray, off: Int, len: Int) {
        val tmp = ByteArray(len)
        random.nextBytes(tmp)
        tmp.copyInto(buf, off)
    }

    private fun be32(buf: ByteArray, off: Int): Long =
        ((buf[off].toLong() and 0xFF) shl 24) or
            ((buf[off + 1].toLong() and 0xFF) shl 16) or
            ((buf[off + 2].toLong() and 0xFF) shl 8) or
            (buf[off + 3].toLong() and 0xFF)

    private fun putBe32(buf: ByteArray, off: Int, v: Long) {
        buf[off] = ((v ushr 24) and 0xFF).toByte()
        buf[off + 1] = ((v ushr 16) and 0xFF).toByte()
        buf[off + 2] = ((v ushr 8) and 0xFF).toByte()
        buf[off + 3] = (v and 0xFF).toByte()
    }

    private fun readFully(input: InputStream, n: Int): ByteArray {
        val buf = ByteArray(n)
        var off = 0
        while (off < n) {
            val r = input.read(buf, off, n - off)
            if (r < 0) throw EOFException("需要 $n 字节，只读到 $off")
            off += r
        }
        return buf
    }
}
