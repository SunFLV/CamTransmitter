package com.camtransmitter.settings

import android.hardware.camera2.CaptureRequest
import android.util.Range
import android.util.Size
import com.camtransmitter.camera.CameraSelection

/**
 * 一颗摄像头声明出来的能力。设置面板的下拉框全靠它填充，[SettingsDiff] 的升级规则也靠它。
 *
 * 这份东西是**只读**的：从 [CameraCharacteristics] 查出来之后不会再变，
 * 所以换镜头（cameraId / physicalId 变了）必须重新枚举一份。
 */
data class CameraCapabilities(
    val cameraId: String,

    /** 支持的采集尺寸，已按像素数从大到小排好序 —— 面板直接按这个顺序列。 */
    val sizes: List<Size>,

    /** `CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES` 原样。 */
    val fpsRanges: List<Range<Int>>,

    val zoomMin: Float,
    val zoomMax: Float,

    /**
     * true = 走 `CaptureRequest.CONTROL_ZOOM_RATIO`（API 30+）；
     * false = 只能改 `SCALER_CROP_REGION` 做数字裁切。
     */
    val usesZoomRatioApi: Boolean,

    /** `CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES`；空 = 不支持防抖。 */
    val stabilizationModes: List<Int>,

    /** `CONTROL_AF_AVAILABLE_MODES`；空 = 不支持对焦控制。 */
    val afModes: List<Int>,

    /** `CONTROL_AE_COMPENSATION_RANGE` 的档位索引范围。 */
    val exposureRange: IntRange,

    /** 每档代表多少 EV（`CONTROL_AE_COMPENSATION_STEP`）。用来把档位显示成 `-1.5 EV`。 */
    val exposureStepEv: Float,

    /**
     * 逻辑多摄后面挂着的物理镜头，**带人话名字**。
     *
     * 空集表示这颗是普通单摄，锁镜头只能退回变焦近似（见计划的「风险 2」）。
     *
     * 这里放的是 [LensInfo] 而不是裸 id 列表，是因为「哪颗是超广角」得靠焦距+传感器尺寸
     * 才推得出来，而那是设备侧的知识。只报 id 的话 PC 面板就只好显示「物理镜头 2/3/4」。
     */
    val lenses: List<LensInfo>,

    /**
     * `REQUEST_AVAILABLE_DYNAMIC_RANGE_PROFILES` 里设备声明的档位 id。
     *
     * 空的含义有两种，但处理方式一样：这台设备要么不支持任何 10-bit 档位，
     * 要么 API < 33 根本查不到。**两种情况下 [supportsHdr] 都是 false**，
     * 也就都不该让用户看到 HDR 开关 —— 一个打开就自动弹回去的开关比没有开关更糟。
     *
     * ⚠️ 这个列表说的是**相机**愿意采什么。**编码器**能不能编 10-bit 是另一回事，
     * 而且在这台设备上静态查不出来（见 [com.camtransmitter.encode.VideoEncoder] 的类注释），
     * 只能运行时降级兜底。两个条件都要满足，HDR 才真的成立。
     */
    val dynamicRangeProfiles: List<Long>,

    /** 协商出来的默认采集尺寸，供 [defaultSettings] 用。 */
    val defaultSize: Size,

    /** 协商出来的默认帧率。 */
    val defaultFps: Int,
) {

    val supportsStabilization: Boolean get() = stabilizationModes.isNotEmpty()
    val supportsFocus: Boolean get() = afModes.isNotEmpty()

    /** 能锁哪些物理镜头。空集 = 只能靠变焦近似。 */
    val physicalIds: List<String> get() = lenses.map { it.id }

    /**
     * 能不能开 HDR。
     *
     * 判据是**相机自己声明了 HLG10**，因为我们只实现这一档（真机探针里 HLG10 通、HDR10 被拒）。
     * 将来要把 HDR10 也接上，这里要改成「含 HLG10 或 HDR10」，并且编码器那条降级链
     * 也要跟着加档位 —— 两处必须一起改。
     *
     * **这不是完整的答案**：它只覆盖了相机这一半，编码器那一半只能运行时才知道
     * （见 [com.camtransmitter.encode.VideoEncoder]）。所以这里是「开关该不该出现」，
     * 「开关打开后是不是真的生效」由 `evt:state` 回灌的 `hdr` 回答。
     */
    val supportsHdr: Boolean get() = dynamicRangeProfiles.contains(HLG10)

    /** 曝光补偿的档位边界与跨度。滑块按档位走，显示时才乘 [exposureStepEv] 变成 EV。 */
    val exposureMin: Int get() = exposureRange.first
    val exposureMax: Int get() = exposureRange.last
    val exposureSpan: Int get() = exposureRange.last - exposureRange.first

    /**
     * 帧率下拉框的可选项。
     *
     * **只列固定区间**（[30,30] 这种）：它给出恒定节拍，下游封装和播放都省心。
     * 动态区间（[15,30]）会让相机在暗光下自己掉帧，不适合当用户能选的档位。
     * 设备一个固定区间都没声明时才退回用所有区间的上限。
     */
    val fpsOptions: List<Int>
        get() = fpsRanges.filter { it.lower == it.upper }
            .map { it.upper }
            .distinct()
            .sorted()
            .ifEmpty { fpsRanges.map { it.upper }.distinct().sorted() }

    /** 该设备下的一份合理默认值。相机从来没被配置过时用它开局。 */
    fun defaultSettings(): StreamSettings = StreamSettings(
        cameraId = cameraId,
        physicalId = null,
        width = defaultSize.width,
        height = defaultSize.height,
        fps = defaultFps,
        bitrate = StreamSettings.DEFAULT_BITRATE,
        // 默认不裁切。设备的下限可能是 0.7×（超广角并进了逻辑相机），
        // 但那不是「默认」，1.0× 才是 M1 以来的既有行为。
        zoom = 1f.coerceIn(zoomMin, zoomMax),
        stabilization = if (stabilizationModes.contains(STABILIZATION_ON)) {
            STABILIZATION_ON
        } else {
            -1
        },
        afMode = if (afModes.contains(CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO)) {
            CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO
        } else {
            -1
        },
        exposureCompensation = 0.coerceIn(exposureRange),
        hdr = false,
    )

    /**
     * 把一份设置**完全收敛到本设备能给的范围内**，返回的值就是「实际会生效的值」。
     *
     * 两件事都必需：
     *
     * - **尺寸/帧率要协商。** 相机不接受任意尺寸，只接受它声明过的。这一步算出的值就是
     *   冷重建真正会用的值 —— 让它在重建**之前**发生，是为了能拿它和当前值比较：
     *   否则「请求 24fps 但设备只有 25」会每次都判定成有变化，每次选 24 都白重建一次。
     * - **热参数要钳制。** 越界的变焦倍率/对焦模式会让 `setRepeatingRequest` 直接失败，
     *   而失败的表现是**画面冻在上一帧**，不是抛到界面上 —— 特别难查。
     * - **HDR 要按设备能力收敛。** 设备给不了 10-bit 就落到 false。这不是「拒绝」，
     *   是「照做了，但设备给的就是这个值」—— 回灌出去的 hdr:false 会让 PC 面板上的开关
     *   自己弹回去，用户当场看得见，不需要任何额外提示。
     */
    fun coerceInto(s: StreamSettings): StreamSettings {
        val size = CameraSelection.pickSizeFrom(sizes, Size(s.width, s.height))
        return s.copy(
            cameraId = cameraId,
            width = size.width,
            height = size.height,
            fps = CameraSelection.pickFpsRangeFrom(fpsRanges, s.fps).upper,
            bitrate = s.bitrate.coerceIn(StreamSettings.MIN_BITRATE, StreamSettings.MAX_BITRATE),
            zoom = s.zoom.coerceIn(zoomMin, zoomMax),
            stabilization = if (s.stabilization < 0 || stabilizationModes.contains(s.stabilization)) {
                s.stabilization
            } else {
                -1
            },
            afMode = if (s.afMode < 0 || afModes.contains(s.afMode)) s.afMode else -1,
            exposureCompensation = s.exposureCompensation.coerceIn(exposureRange),
            hdr = s.hdr && supportsHdr,
        )
    }

    /** 把档位索引换算成 EV 值，显示用。 */
    fun evOf(index: Int): Float = index * exposureStepEv

    /** 把 EV 值换算回档位索引，并在设备支持的范围内钳制。 */
    fun indexOfEv(ev: Float): Int = if (exposureStepEv == 0f) {
        0
    } else {
        Math.round(ev / exposureStepEv).coerceIn(exposureRange)
    }

    companion object {
        const val STABILIZATION_OFF = CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE_OFF
        const val STABILIZATION_ON = CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE_ON

        /**
         * `DynamicRangeProfiles.HLG10` 的档位 id。
         *
         * 写字面量而不是引那个类：它要 API 33 才有，而这里只做集合比较、不下发档位，
         * 为了一个纯数字加一道版本门不值得。真正下发时（[com.camtransmitter.camera.Camera2Controller]）
         * 才有版本判断。
         *
         * [com.camtransmitter.encode.VideoEncoder] 也引它 —— **档位编号只在这里定义一次**，
         * 两边各写一个 2L 的话，改的时候就只会改到一处。
         */
        const val HLG10 = 2L
    }
}
