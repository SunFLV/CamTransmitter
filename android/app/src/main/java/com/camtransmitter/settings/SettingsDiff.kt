package com.camtransmitter.settings

/**
 * 一次设置变更的代价档位。**档位是包含关系**：REBUILD 意味着连相机会话一起重建，
 * 所以它同时也覆盖了 SESSION 和 HOT 能做的事。
 */
enum class ChangeKind {
    /** 不碰会话、不碰编码器，只改采集请求参数或编码器运行参数。 */
    HOT,

    /** 要重建相机会话（换镜头），但编码器和 TCP 连接不动。 */
    SESSION,

    /** 连编码器一起重建（分辨率 / 帧率 / HDR）。 */
    REBUILD,
}

/**
 * 比较两份设置，算出这次变更最少要动到哪一层。
 *
 * **纯逻辑**：不碰 CameraManager、不碰 MediaCodec、不起线程。难调的正是「这次改动该不该
 * 重建会话」这种判断，所以把它从 Android 里摘出来单独想清楚。
 *
 * ⚠️ 有一条规则**不在这里**：锁定物理镜头时要用目标镜头的 caps 重跑一次尺寸协商，
 * 结果和请求值不一致就把请求值改成协商值并升级为 REBUILD —— 否则会出现
 * 「锁了镜头之后分辨率被静默降级 → onConfigureFailed」。那一步需要 [CameraCapabilities]，
 * 所以留在 [com.camtransmitter.pipeline.StreamPipeline] 的 apply 里做
 * （落在 `converge` 里，于是 SESSION 和 REBUILD 两条路都自动带上它）。
 *
 * 也正因为那一步在 [classify] **之前**发生，这里的 `physicalId` 差异只管「会话要重建」：
 * 尺寸真的被镜头钳下去了的话，下面的 `width/height` 那组自然会再补一个 REBUILD，
 * [worst] 取最高的那一档，两条路最后都走到同一次重建上。
 */
object SettingsDiff {

    /**
     * 算出 [old] → [new] 涉及的所有档位。空集表示两份设置完全一样。
     *
     * 返回集合而不是单个档位，是为了将来能在日志里说清「这次同时改了码率和分辨率」，
     * 而不是只报一个笼统的 REBUILD。实际决定走哪条路径请用 [worst]。
     */
    fun classify(old: StreamSettings, new: StreamSettings): Set<ChangeKind> {
        val kinds = linkedSetOf<ChangeKind>()

        // 采集请求参数 + 编码器运行参数，都有对应的 setParameters / setRepeatingRequest 热路径
        if (old.bitrate != new.bitrate ||
            old.zoom != new.zoom ||
            old.stabilization != new.stabilization ||
            old.afMode != new.afMode ||
            old.exposureCompensation != new.exposureCompensation ||
            // 背景模式只改 GPU 合成器的 uniform，不碰相机会话和编码器 —— 下一帧就生效。
            old.mattingBackground != new.mattingBackground
        ) {
            kinds += ChangeKind.HOT
        }

        // 换摄像头或换物理镜头：输出目标没变，但会话必须重建（setPhysicalCameraId 只在建会话时生效）
        if (old.cameraId != new.cameraId || old.physicalId != new.physicalId) {
            kinds += ChangeKind.SESSION
        }

        // 尺寸/帧率变了，编码器的输入面尺寸就变了，无法热改 —— 必须换一个 MediaCodec 实例
        if (old.width != new.width ||
            old.height != new.height ||
            old.fps != new.fps ||
            old.hdr != new.hdr ||
            // 开关抠像会把相机输出从「编码器输入面」换成「GLES SurfaceTexture」，
            // 相机会话和编码器都必须重建；但 TCP 连接仍然不动。
            old.mattingEnabled != new.mattingEnabled
        ) {
            kinds += ChangeKind.REBUILD
        }

        return kinds
    }

    /** 代价最高的那一档；null 表示没有任何变化。 */
    fun worst(kinds: Set<ChangeKind>): ChangeKind? = when {
        ChangeKind.REBUILD in kinds -> ChangeKind.REBUILD
        ChangeKind.SESSION in kinds -> ChangeKind.SESSION
        ChangeKind.HOT in kinds -> ChangeKind.HOT
        else -> null
    }
}
