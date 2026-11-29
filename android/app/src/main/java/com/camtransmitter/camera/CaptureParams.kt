package com.camtransmitter.camera

/**
 * 可以在**不重建相机会话**的前提下改掉的采集参数（「热参数」）。
 *
 * 对应 [com.camtransmitter.settings.ChangeKind.HOT]：改完只要 `setRepeatingRequest` 一次，
 * 会话、编码器输入面、TCP 连接全都不动，PC 端画面不中断。
 *
 * 分辨率/帧率**不在这里** —— 那两个一动，编码器的输入面尺寸就变了，必须换一个 MediaCodec
 * 实例，属于 [com.camtransmitter.settings.ChangeKind.REBUILD]。
 */
data class CaptureParams(
    /** 变焦倍率。含义随设备而异：见 [usesZoomRatioApi]。 */
    val zoom: Float,

    /** `CONTROL_VIDEO_STABILIZATION_MODE_*`；**-1 = 不下发这一项**。 */
    val stabilization: Int,

    /** `CONTROL_AF_MODE_*`；**-1 = 不下发这一项**。 */
    val afMode: Int,

    /** `CONTROL_AE_EXPOSURE_COMPENSATION` 档位索引。 */
    val exposureCompensation: Int,
)
