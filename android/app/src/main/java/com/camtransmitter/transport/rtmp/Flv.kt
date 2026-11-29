package com.camtransmitter.transport.rtmp

/**
 * FLV tag 载荷的构造。RTMP 的视频/数据消息体就是 FLV tag 的 payload。
 *
 * AVC 载荷的固定形状：
 *
 *     帧类型高 4 位 | 编码 id 低 4 位   // 1=关键帧, 2=中间帧；7=AVC
 *     AVCPacketType                    // 0=sequence header, 1=NALU
 *     CompositionTime（3 字节有符号）   // 恒 0：编码器不出 B 帧
 *     数据
 *
 * 这里只做 codec id 7（H.264）。HEVC 需要 Enhanced RTMP 的 codec id 12，
 * OBS/FFmpeg 的媒体源支持程度不一致，本服务器**明确不假装支持** ——
 * 编码器切到 HEVC 时上层会暂停发送并给出提示。
 */
object Flv {

    private const val CODEC_AVC = 7
    private const val FRAME_KEY = 1
    private const val FRAME_INTER = 2
    private const val AVC_SEQUENCE_HEADER = 0
    private const val AVC_NALU = 1

    /** `AVCDecoderConfigurationRecord` 包成 sequence header 载荷。 */
    fun videoSequenceHeader(record: ByteArray): ByteArray {
        val out = ByteArray(5 + record.size)
        out[0] = ((FRAME_KEY shl 4) or CODEC_AVC).toByte()
        out[1] = AVC_SEQUENCE_HEADER.toByte()
        // out[2..4] = CompositionTime = 0
        record.copyInto(out, 5)
        return out
    }

    /** 一帧 AVCC 数据包成 FLV 视频载荷。 */
    fun videoFrame(avcc: ByteArray, isKeyFrame: Boolean): ByteArray {
        val out = ByteArray(5 + avcc.size)
        val frameType = if (isKeyFrame) FRAME_KEY else FRAME_INTER
        out[0] = ((frameType shl 4) or CODEC_AVC).toByte()
        out[1] = AVC_NALU.toByte()
        avcc.copyInto(out, 5)
        return out
    }

    /**
     * `@setDataFrame` + `onMetaData`。
     *
     * 严格说这是**数据消息**（类型 18）而不是命令消息（类型 20）——
     * 塞进命令通道的话，播放器会把它当 `@setDataFrame` 命令去等 `_result`。
     *
     * 宽高拿不到（编码器还没上报）时直接省略这两个字段：写 0 会让 OBS 的
     * 媒体源显示成 0×0，比缺字段更糟。
     */
    fun metadata(width: Int, height: Int, fps: Int, bitrateBps: Int): ByteArray {
        val hasSize = width > 0 && height > 0
        val w = Amf0.Writer()
        w.string("@setDataFrame")
        w.string("onMetaData")

        var count = 3 // duration / videocodecid / encoder
        if (hasSize) count += 2
        if (bitrateBps > 0) count++
        if (fps > 0) count++
        w.ecmaArrayStart(count)

        w.key("duration")
        w.number(0.0)
        if (hasSize) {
            w.key("width")
            w.number(width.toDouble())
            w.key("height")
            w.number(height.toDouble())
        }
        w.key("videocodecid")
        w.number(CODEC_AVC.toDouble())
        if (bitrateBps > 0) {
            w.key("videodatarate")
            w.number(bitrateBps / 1000.0)
        }
        if (fps > 0) {
            w.key("framerate")
            w.number(fps.toDouble())
        }
        w.key("encoder")
        w.string("CamTransmitter")
        w.objectEnd()

        return w.toByteArray()
    }

    /** `|RtmpSampleAccess`：告诉播放器可以直接访问音视频数据。 */
    fun sampleAccess(): ByteArray {
        val w = Amf0.Writer()
        w.string("|RtmpSampleAccess")
        w.boolean(true)
        w.boolean(true)
        return w.toByteArray()
    }
}
