package com.camtransmitter.transport

import com.camtransmitter.encode.VideoCodec

/**
 * 编码器当前交出来的「配置 + 编码格式」。
 *
 * 做成**一个**值而不是让传输层分两次问，是为了避开一个很难重现的竞态：
 * 重建时（换分辨率、开关 HDR）pipeline 线程会把 `encoder` 字段整个换掉，
 * 而编码器的 drain 线程正在逐帧回查。分两次读的话中间可能被插进来，
 * 于是拿到**旧编码器的 SPS/PPS + 新编码器的格式**——
 * 结果就是给 PC 发一段标着 HEVC 的 H.264 配置，解码器从此初始化错。
 *
 * 一次读出一个对象，这种事就不可能发生：值要么全是旧的，要么全是新的。
 *
 * **`csd` 为 null 是正常状态**，不是错误：编码器还没吐出第一段配置缓冲时就是这样，
 * 此时只有 RAW 模式会用到它（没有配置就少前置一次 SPS/PPS），协议模式本来就等真正的配置包。
 */
class EncoderConfig(
    val csd: ByteArray?,
    val codec: VideoCodec,

    /**
     * 这一份配置对应的画面参数。只用于 RTMP 的 `onMetaData`（宽高的显示、帧率、码率），
     * 拿不到时是 0，消费方应当省略对应字段而不是写 0。
     *
     * **必须和 [csd] 来自同一个编码器实例** —— 这正是把五个字段放进同一个值的原因：
     * 重建期间 `active` 还是旧的，只读尺寸字段会拼出「新 CSD + 旧尺寸」。
     */
    val width: Int = 0,
    val height: Int = 0,
    val fps: Int = 0,
    val bitrate: Int = 0,

    /**
     * 编码器**实际**起来的动态范围档位（降级成 SDR 时这里是 false）。
     *
     * 相册录制要用它决定 MP4 轨道上要不要写 BT.2020/HLG 三件套 —— 写错的话
     * HDR 片子在相册里会被当成 SDR 播，看着发灰。传输层不使用这个字段。
     */
    val hdr: Boolean = false,

    /**
     * [csd] 的分块形态（`csd-0`、`csd-1`…），只有相册录制用。
     *
     * `MediaMuxer` 的 H.264 轨道要求 SPS 和 PPS **各占一个 buf** 才会生成 `avcC`；
     * 给合并后的一整块，它静默地不写配置、直到 `stop()` 才抛 -1007。
     * 传输层只用拼接好的 [csd]，不碰这个字段。
     */
    val csdChunks: List<ByteArray> = emptyList(),

    /**
     * 编码器 `outputFormat` 的副本，只有相册录制用（muxer 拿它建轨道）。
     *
     * 为什么不能只靠 [csd]：`MediaMuxer` 在 native 侧要的不只是 SPS/PPS 字节，
     * 还有 profile/level/色彩这些键；HEVC 上光塞 `csd-0` 会被判成
     * 「Missing codec specific data」，整个文件在 `stop()` 时才报废。
     * 传输层不读这个字段。
     */
    val mediaFormat: android.media.MediaFormat? = null,
) {
    companion object {
        /** 还没有编码器时的取值。当成「SDR、暂无配置」，和「编码器还没起来」表现一致。 */
        val EMPTY = EncoderConfig(null, VideoCodec.H264)
    }
}
