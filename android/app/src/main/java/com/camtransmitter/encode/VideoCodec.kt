package com.camtransmitter.encode

import android.media.MediaFormat

/**
 * 线路上的视频编码格式。
 *
 * [protocolId] 就是握手响应第 5 字节的值（见 `docs/protocol.md` §1.2），两个地方共用一份定义 ——
 * 各写各的常量迟早会漂移，而漂移的表现是「PC 端拿 H.264 解码器去解 HEVC 码流」，
 * 那个故障看起来像画面全花，离真正的原因很远。
 *
 * **HDR 和 HEVC 目前是一一对应的**：10-bit 只有 HEVC Main10 这条路（H.264 没有 10-bit 规格），
 * 而 SDR 只用 H.264。所以 PC 端从 `evt:state.settings.hdr` 就能推出该用哪个解码器。
 * 将来如果加了「SDR HEVC」这种档位，这个对应关系就不成立了，那时要把 codec 显式放进状态里。
 */
enum class VideoCodec(
    /** MediaCodec 的 MIME。 */
    val mime: String,
    /** 握手 / 帧包里用的编号。 */
    val protocolId: Int,
    /** 日志和 JSON 里显示的名字。 */
    val label: String,
) {
    H264(MediaFormat.MIMETYPE_VIDEO_AVC, 0, "h264"),
    HEVC(MediaFormat.MIMETYPE_VIDEO_HEVC, 1, "h265"),
    ;

    companion object {
        /** 从握手字节还原。不认识的编号回 H.264 —— 它是基线，猜错的代价最小。 */
        fun fromProtocolId(id: Int): VideoCodec =
            entries.firstOrNull { it.protocolId == id } ?: H264
    }
}
