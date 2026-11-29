package com.camtransmitter.settings

/**
 * 一次**部分**设置变更 —— 只带要改的字段，其余为 null 表示「不动」。
 *
 * 存在的理由是控制通道的形状：PC 端的设置面板一次性提交整份表单，但用户可能只动了一项。
 * 如果 PC 必须发完整设置，那它就得先把手机当前值抄一遍再改 —— 这既多一次往返，
 * 又引入「抄的时候状态已经变了」的竞态。改成补丁之后，**PC 只需要描述差异**。
 *
 * 另一个好处是**多字段变更是原子的**：`applyTo` 一次性合成一份新设置交给
 * [com.camtransmitter.pipeline.StreamPipeline]，中间不会被别的意图插进来半途生效。
 *
 * 纯逻辑，不带 Android 类型，可在 PC 上单测。
 */
data class SettingsPatch(
    val cameraId: String? = null,

    /**
     * 物理镜头。三态，靠「null 和空串不同」区分：
     * - `null` —— 不改
     * - `""` —— **回逻辑摄像头**（清掉锁定）
     * - `"2"` —— 锁定到这颗物理镜头
     */
    val physicalId: String? = null,

    val width: Int? = null,
    val height: Int? = null,
    val fps: Int? = null,
    val bitrate: Int? = null,
    val zoom: Float? = null,
    val stabilization: Int? = null,
    val afMode: Int? = null,
    val exposureCompensation: Int? = null,
    val hdr: Boolean? = null,

    /** 手机端抠像开关。REBUILD：相机输出目标从编码器面换成 GLES 中间面。 */
    val mattingEnabled: Boolean? = null,

    /** 背景模式。HOT：合成器每帧读配置，不需要重建。 */
    val mattingBackground: MattingBackground? = null,
) {

    /** 什么都没带。用来识别空操作，避免白广播一轮状态。 */
    val isEmpty: Boolean
        get() = cameraId == null && physicalId == null && width == null && height == null &&
            fps == null && bitrate == null && zoom == null && stabilization == null &&
            afMode == null && exposureCompensation == null && hdr == null &&
            mattingEnabled == null && mattingBackground == null

    fun applyTo(base: StreamSettings): StreamSettings = base.copy(
        cameraId = cameraId ?: base.cameraId,
        // 空串表示「回逻辑摄像头」，转成 null；null 才是「不改」
        physicalId = if (physicalId != null) physicalId.ifEmpty { null } else base.physicalId,
        width = width ?: base.width,
        height = height ?: base.height,
        fps = fps ?: base.fps,
        bitrate = bitrate ?: base.bitrate,
        zoom = zoom ?: base.zoom,
        stabilization = stabilization ?: base.stabilization,
        afMode = afMode ?: base.afMode,
        exposureCompensation = exposureCompensation ?: base.exposureCompensation,
        hdr = hdr ?: base.hdr,
        mattingEnabled = mattingEnabled ?: base.mattingEnabled,
        mattingBackground = mattingBackground ?: base.mattingBackground,
    )
}
