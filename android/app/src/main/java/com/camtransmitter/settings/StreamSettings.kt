package com.camtransmitter.settings

/**
 * 一路流的完整设置。
 *
 * ⚠️ **这里存的是用户意图，不代表设备真的接受了。** 真实生效值由
 * [com.camtransmitter.pipeline.StreamPipeline] 协商后经状态广播回灌 —— 界面只渲染回灌值，
 * 从不乐观更新。分辨率被静默降级、帧率被换区间这类情况，靠这个约定自动变得可见。
 *
 * 刻意用 `width`/`height`/`fps` 这些裸值，而不是 `android.util.Size` / `Range`：
 * 这个类要参与 [SettingsDiff] 的纯逻辑比较，不带任何 Android 类型就能在 PC 上单测。
 */
data class StreamSettings(
    val cameraId: String,

    /** 锁定的物理镜头 id；null = 用逻辑多摄，由系统自己挑镜头。 */
    val physicalId: String?,

    val width: Int,
    val height: Int,
    val fps: Int,

    /** 目标码率，bit/s。 */
    val bitrate: Int,

    /**
     * 变焦倍率。1.0 = 不裁切。
     *
     * 注意下限可能小于 1（本机 0.7）：那比逻辑摄像头的默认视野还广，
     * 说明这颗设备的逻辑相机本来就把超广角并了进来。
     */
    val zoom: Float,

    /** `CONTROL_VIDEO_STABILIZATION_MODE_*`；**-1 = 不要设置这一项**。 */
    val stabilization: Int,

    /** `CONTROL_AF_MODE_*`；**-1 = 不要设置这一项**。 */
    val afMode: Int,

    /** `CONTROL_AE_EXPOSURE_COMPENSATION` 的**档位索引**，不是 EV 值。 */
    val exposureCompensation: Int,

    /**
     * 10-bit HDR。
     *
     * 打开后走 **HEVC Main10 + BT.2020 + HLG**，相机的编码器输出面同时声明 `HLG10` 档位
     * （只配编码器不告诉相机的话，出来的「HDR」码流里其实是 SDR 数据）。
     * 关掉走 H.264 High / BT.709。两者都是 **REBUILD** 档 —— 编码器实例整个换掉。
     *
     * 这个值**不代表真的生效了**，和其余字段一样：设备给不了就收敛成 false。
     * 两道关卡，任一不过都是 false：
     * 1. 相机没声明 HLG10（[CameraCapabilities.supportsHdr]）→ 在 `coerceInto` 里就落回 false；
     * 2. 编码器配不起来 → 运行时降级到 SDR，由 `VideoEncoder.appliedHdr` 折回来。
     *
     * 第 2 条正是**声明了支持却编不出来**的情况，也就是探针存在的原因 ——
     * 一台设备在这件事上撒谎，画面上看不出来，只有 ffprobe 能证明。
     */
    val hdr: Boolean = false,

    /**
     * 手机端实时人像抠像。
     *
     * 打开后相机不再直接写编码器输入面，而是先经 GLES 中间面：分割 → 合成 → 编码。
     * 因此它是 **REBUILD** 档（相机会话的输出目标变了），但 TCP 连接不断。
     *
     * 关掉时整条链路回到原来的零拷贝路径，PC 推流 / RTMP / 相册录制的行为与没有这个功能时逐字节一致。
     */
    val mattingEnabled: Boolean = false,

    /**
     * 背景处理方式。合成器每帧都读它，所以切换是 **HOT** 档：
     * 不重建会话、不黑屏，下一帧就是新背景。
     *
     * `TRANSPARENT` 在预览里是棋盘格、推出去是绿幕（码流没有 alpha，见 [MattingBackground]）。
     */
    val mattingBackground: MattingBackground = MattingBackground.BLUR,
) {

    companion object {
        /** 默认码率。1080p30 的常见直播档位。 */
        const val DEFAULT_BITRATE = 6_000_000

        /**
         * 码率可调范围。面板的滑块和这里的钳制共用同一组边界，改一处就够。
         *
         * 上限从 20 Mbps 提到 100 Mbps：**码率基本只吃网络和带宽，不吃编码器**——
         * 硬件编码器按宏块并行，码率上去只是多吐点比特，不改变它每帧的计算量。
         * 4K60 在 20 Mbps 上是能看出压缩痕迹的，100 Mbps 基本就是视觉无损了。
         *
         * ⚠️ 这个上限在**无线**上多半跑不满。传输层现在的写是同步阻塞、不丢帧的
         * （见 TcpServer 注释），供大于求时帧率会自己掉下来，而不是丢帧——
         * 想真正吃到高码率，走 USB。这条限制等换成有界队列 + 丢最旧帧之后才好。
         */
        const val MIN_BITRATE = 1_000_000
        const val MAX_BITRATE = 100_000_000
        const val BITRATE_STEP = 500_000
    }

    /** 变焦显示成 `1.0×` 这种。 */
    fun zoomLabel(): String = String.format("%.1f×", zoom)
}
