package com.camtransmitter.camera

import android.graphics.ImageFormat
import android.graphics.SurfaceTexture
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.hardware.camera2.params.StreamConfigurationMap
import android.os.Build
import android.util.Log
import android.util.Range
import android.util.Size
import com.camtransmitter.settings.CameraCapabilities
import com.camtransmitter.settings.LensInfo
import kotlin.math.abs
import kotlin.math.sqrt

/**
 * 摄像头能力查询与选择。
 *
 * M1 只需要「找一颗后置摄像头 + 挑一个支持的尺寸 + 挑一个帧率区间」。但这里的尺寸和
 * 帧率协商刻意写成了防御性的：硬编码 1920x1080 直接去开会话，在部分机型上会失败，
 * 而且失败信息非常晦涩（多半是 createCaptureSession 直接 onConfigureFailed，没有原因）。
 *
 * M2 的镜头枚举（getPhysicalCameraIds / LENS_INFO_AVAILABLE_FOCAL_LENGTHS）也归这里。
 */
object CameraSelection {

    private const val TAG = "CameraSelection"

    /** 默认想要的采集参数。设备给不了时会协商到最接近的。 */
    val DEFAULT_SIZE = Size(1920, 1080)
    const val DEFAULT_FPS = 30

    /** 一次只读协商的结果。见 [pickDefault]。 */
    data class Picked(val cameraId: String, val size: Size, val fpsRange: Range<Int>)

    /**
     * 变焦能力。**两种设备的语义完全不同**，所以要用哪个 API 必须一起带出来，
     * 不能让调用方自己猜（猜错的后果是倍率被当成裁切框用，画面直接废掉）。
     */
    data class ZoomRange(val min: Float, val max: Float, val usesRatioApi: Boolean)

    /**
     * 查变焦范围。
     *
     * API 30+ 用 `CONTROL_ZOOM_RATIO_RANGE`，那是真正的倍率语义，[ZoomRange.min] 可能小于 1
     * （本机 0.7 — 逻辑相机把超广角并进来了）。
     *
     * 24–29 只能拿 `SCALER_AVAILABLE_MAX_DIGITAL_ZOOM` 当上限，靠 `SCALER_CROP_REGION` 裁切实现。
     * 注意这条路在本项目的测试机（API 36）上**跑不到**，没有实测过。
     */
    fun zoomRangeOf(ch: CameraCharacteristics): ZoomRange {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            ch.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE)?.let {
                return ZoomRange(it.lower, it.upper, usesRatioApi = true)
            }
        }
        val maxDigital = ch.get(CameraCharacteristics.SCALER_AVAILABLE_MAX_DIGITAL_ZOOM) ?: 1f
        return ZoomRange(1f, maxDigital.coerceAtLeast(1f), usesRatioApi = false)
    }


    /**
     * 只读地选出默认的「摄像头 / 尺寸 / 帧率」。
     *
     * **不打开相机**，所以在 `Activity.onCreate` 里也能安全调 —— 界面需要在第一次 layout
     * 之前就知道采集宽高比，好给预览面定下正确的比例（晚了会触发 surface 销毁重建）。
     */
    fun pickDefault(manager: CameraManager): Picked? {
        val cameraId = findDefaultCameraId(manager) ?: return null
        val characteristics = manager.getCameraCharacteristics(cameraId)
        return Picked(
            cameraId = cameraId,
            size = pickSize(characteristics, DEFAULT_SIZE),
            fpsRange = pickFpsRange(characteristics, DEFAULT_FPS),
        )
    }

    /**
     * 只读地列出 [cameraId] 这颗摄像头的全部能力，供设置面板填充下拉框。
     *
     * 同样是**只读**的，不打开相机，所以界面线程上直接调也没问题（几次 binder 调用，毫秒级）。
     * 换镜头之后必须重新调 —— 超广角和长焦支持的尺寸/帧率区间根本不是同一套。
     */
    fun enumerate(manager: CameraManager, cameraId: String): CameraCapabilities {
        val ch = manager.getCameraCharacteristics(cameraId)

        val sizes = supportedPrivateSizes(
            ch.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
        ).sortedByDescending { it.width.toLong() * it.height }

        val fpsRanges = ch
            .get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)
            ?.toList()
            .orEmpty()

        val zoom = zoomRangeOf(ch)

        val stabilization = ch
            .get(CameraCharacteristics.CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES)
            ?.toList()
            .orEmpty()

        val afModes = ch
            .get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES)
            ?.toList()
            .orEmpty()

        val evRange = ch.get(CameraCharacteristics.CONTROL_AE_COMPENSATION_RANGE)
        val evStep = ch.get(CameraCharacteristics.CONTROL_AE_COMPENSATION_STEP)

        val physicalIds = physicalCameraIdsOf(ch)
        val caps = CameraCapabilities(
            cameraId = cameraId,
            sizes = sizes,
            fpsRanges = fpsRanges,
            zoomMin = zoom.min,
            zoomMax = zoom.max,
            usesZoomRatioApi = zoom.usesRatioApi,
            stabilizationModes = stabilization,
            afModes = afModes,
            exposureRange = (evRange?.lower ?: 0)..(evRange?.upper ?: 0),
            exposureStepEv = evStep?.toFloat() ?: 0f,
            lenses = enumerateLenses(manager, physicalIds),
            dynamicRangeProfiles = dynamicRangeProfilesOf(ch),
            defaultSize = pickSize(ch, DEFAULT_SIZE),
            defaultFps = pickFpsRange(ch, DEFAULT_FPS).upper,
        )

        Log.i(
            TAG,
            "能力枚举 camera=$cameraId：尺寸 ${sizes.size} 档 / 帧率 ${fpsRanges.size} 档 / " +
                "变焦 ${zoom.min}..${zoom.max}${if (zoom.usesRatioApi) "(倍率)" else "(裁切)"} / " +
                "防抖 $stabilization / 对焦 $afModes / EV ${caps.exposureRange} / " +
                "镜头 ${caps.lenses.joinToString { "${it.id}=${it.displayName()}" +
                    (if (it.focal35mm != null) "(${it.focal35mm.toInt()}mm)" else "") }} / " +
                "动态范围 ${if (caps.dynamicRangeProfiles.isEmpty()) "仅 SDR" else caps.dynamicRangeProfiles}",
        )
        return caps
    }

    /**
     * 相机声明的动态范围档位（`REQUEST_AVAILABLE_DYNAMIC_RANGE_PROFILES`）。
     *
     * 拿不到时一律返回空集，有两种原因但上层不用区分：API < 33 没有这个特性，
     * 或者设备确实只有 SDR。**两种都不该让 HDR 开关出现**（见 [CameraCapabilities.supportsHdr]）。
     *
     * ⚠️ 这里只读**相机**的能力。编码器能不能编 10-bit 在这台设备上静态查不出来
     * （Codec2 组件是运行时上报 profile 的），只能靠编码器的降级链兜底。
     */
    private fun dynamicRangeProfilesOf(ch: CameraCharacteristics): List<Long> {
        if (Build.VERSION.SDK_INT < 33) return emptyList()
        return try {
            // API 33 里这个类是单数的 DynamicRangeProfile，34 起改成复数的 DynamicRangeProfiles，
            // 并且整个类就是一个档位集合（不再是单个档位的包装）。按 34+ 的形状写，compileSdk 是 36。
            ch.get(CameraCharacteristics.REQUEST_AVAILABLE_DYNAMIC_RANGE_PROFILES)
                ?.supportedProfiles
                ?.toList()
                .orEmpty()
        } catch (e: Exception) {
            Log.w(TAG, "读取动态范围档位失败：${e.message}")
            emptyList()
        }
    }

    /**
     * 逻辑多摄后面挂着的物理镜头 id。
     *
     * 单摄机型返回空集，有些 OEM 则干脆把这个 key 设成 null —— 两种都当「没有」处理，
     * 上层会退回用变焦近似镜头切换。
     */
    private fun physicalCameraIdsOf(ch: CameraCharacteristics): List<String> {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P) return emptyList()
        return try {
            ch.physicalCameraIds.toList()
        } catch (e: Exception) {
            Log.w(TAG, "读取物理镜头列表失败：${e.message}")
            emptyList()
        }
    }

    /**
     * 把物理镜头 id 变成「超广角 / 主摄 / 长焦」。
     *
     * 用的是两个 Camera2 就有的能力：
     * - `LENS_INFO_AVAILABLE_FOCAL_LENGTHS` —— 这颗镜头的实际焦距（毫米）
     * - `SENSOR_INFO_PHYSICAL_SIZE` —— 传感器的物理宽高（毫米）
     *
     * **等效 35mm 焦距按对角线换算**，这是相机行业的通行算法（135 画幅对角线 43.27mm）：
     * ```
     * 裁切系数 = 43.27 / sqrt(w² + h²)
     * 等效焦距 = 实际焦距 × 裁切系数
     * ```
     *
     * **为什么不用 `CONTROL_ZOOM_RATIO_RANGE` 反推。** 逻辑相机的倍率范围下限（本机 0.7×）
     * 描述的是它允许的裁切范围，不是某颗镜头的视野；而物理超广角打开后视野**比那个下限还宽**。
     * 拿倍率反推会把超广角算窄。焦距是镜头自己的物理属性，不受这些上层语义影响。
     *
     * 拿不到焦距或传感器尺寸时不猜 —— 退回 `物理镜头 N`，并在日志里说清楚是哪个 key 缺了。
     * 一个编出来的「超广角」标签比「物理镜头 4」更难查。
     */
    fun enumerateLenses(manager: CameraManager, ids: List<String>): List<LensInfo> {
        val raw = ids.map { id -> id to readLensGeometry(manager, id) }

        // 参照系：等效焦距最接近 26mm 的那颗（手机主摄的经验值）。
        // 都拿不到等效焦距就没有倍率可言，全为 null。
        val reference = raw
            .mapNotNull { (_, g) -> g?.focal35mm }
            .minByOrNull { abs(it - MAIN_LENS_REFERENCE_MM) }

        return raw.map { (id, geometry) ->
            if (geometry == null || geometry.focal35mm == null) {
                LensInfo(id = id, label = "物理镜头 $id", focalMm = geometry?.focalMm, focal35mm = null, zoomVsMain = null)
            } else {
                LensInfo(
                    id = id,
                    label = labelFor(geometry.focal35mm),
                    focalMm = geometry.focalMm,
                    focal35mm = geometry.focal35mm,
                    zoomVsMain = if (reference == null || reference <= 0f) null else geometry.focal35mm / reference,
                )
            }
        }
    }

    /** 一颗镜头的几何信息。任一项拿不到就整体作废 —— 等效焦距需要两个都在。 */
    private data class LensGeometry(val focalMm: Float, val focal35mm: Float)

    private fun readLensGeometry(manager: CameraManager, id: String): LensGeometry? = try {
        // 物理镜头 id 通常不在 getCameraIdList() 里，但 getCameraCharacteristics 接受它。
        // 少数机型会在这里抛，抛了就当拿不到 —— 不影响别的镜头。
        val ch = manager.getCameraCharacteristics(id)

        val focal = ch.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS)
            ?.firstOrNull()
        val sensor = ch.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE)

        if (focal == null || sensor == null || sensor.width <= 0f || sensor.height <= 0f) {
            Log.w(TAG, "镜头 $id 缺少焦距或传感器尺寸，退回通用标签")
            null
        } else {
            val diagonal = sqrt(sensor.width * sensor.width + sensor.height * sensor.height)
            LensGeometry(focal, focal * (FULL_FRAME_DIAGONAL_MM / diagonal))
        }
    } catch (e: Exception) {
        Log.w(TAG, "读取镜头 $id 的几何信息失败：${e.message}")
        null
    }

    /**
     * 按等效焦距给个名字。
     *
     * 阈值取的是手机上的常见档位：20mm 以下是超广角，23–26mm 是主摄，
     * 45mm 往上已经不是「主摄」而是专门的中长焦了，90mm 往上是长焦/潜望。
     */
    private fun labelFor(focal35mm: Float): String = when {
        focal35mm < 20f -> "超广角"
        focal35mm < 45f -> "主摄"
        focal35mm < 90f -> "中焦"
        else -> "长焦"
    }

    /** 135 画幅（36×24mm）的对角线。等效焦距换算的基准。 */
    private const val FULL_FRAME_DIAGONAL_MM = 43.266f

    /** 主摄的经验等效焦距。只用来挑参照系，不参与任何计算。 */
    private const val MAIN_LENS_REFERENCE_MM = 26f

    /** 优先返回后置摄像头；没有就退回第一颗可用的。 */
    fun findDefaultCameraId(manager: CameraManager): String? {
        val ids = manager.cameraIdList
        if (ids.isEmpty()) return null

        for (id in ids) {
            val facing = manager.getCameraCharacteristics(id)
                .get(CameraCharacteristics.LENS_FACING)
            if (facing == CameraCharacteristics.LENS_FACING_BACK) return id
        }
        return ids.first()
    }

    /**
     * 从设备自己声明的尺寸列表里挑一个尽量接近 [desired] 的。
     * 相机不接受任意尺寸，必须从它声明的列表里选。
     */
    fun pickSize(characteristics: CameraCharacteristics, desired: Size): Size {
        val map = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
        if (map == null) {
            Log.w(TAG, "拿不到 StreamConfigurationMap，直接用 $desired")
            return desired
        }
        return pickSizeFrom(supportedPrivateSizes(map), desired)
    }

    /**
     * 协商尺寸的**纯逻辑**部分：给定可选列表和目标值，挑最接近的一个。
     *
     * 和 [pickSize] 分开，是因为冷重建时手上只有
     * [com.camtransmitter.settings.CameraCapabilities] 里缓存的尺寸列表，没有
     * `CameraCharacteristics`。协商规则只该有一份实现。
     */
    fun pickSizeFrom(available: List<Size>, desired: Size): Size {
        if (available.isEmpty()) {
            Log.w(TAG, "设备未声明任何 PRIVATE 输出尺寸，直接用 $desired")
            return desired
        }

        available.firstOrNull { it.width == desired.width && it.height == desired.height }
            ?.let { return it }

        // 不超过目标宽高；如果全都超了就用全集
        val pool = available
            .filter { it.width <= desired.width && it.height <= desired.height }
            .ifEmpty { available }

        // 先在宽高比相近的里挑，否则容易选出个 4:3 的大尺寸，画面会被拉伸变形
        val desiredRatio = desired.width.toDouble() / desired.height
        val ratioTolerant = pool.filter { size ->
            val ratio = size.width.toDouble() / size.height
            abs(ratio - desiredRatio) / desiredRatio < 0.05
        }

        val best = (ratioTolerant.ifEmpty { pool })
            .maxByOrNull { it.width.toLong() * it.height }
            ?: desired

        if (best != desired) {
            Log.i(TAG, "尺寸协商：请求 $desired -> 实际 $best")
        }
        return best
    }

    @Suppress("DEPRECATION")
    private fun supportedPrivateSizes(map: StreamConfigurationMap?): List<Size> {
        // MediaCodec 的输入面是不透明(PRIVATE)缓冲，对应 ImageFormat.PRIVATE。
        // 更老的 API 上没有 PRIVATE 这个常量可用，退回 SurfaceTexture 的尺寸列表
        // ——在这些版本里两者是同一套。
        if (map == null) {
            Log.w(TAG, "拿不到 StreamConfigurationMap")
            return emptyList()
        }
        val byFormat = try {
            map.getOutputSizes(ImageFormat.PRIVATE)
        } catch (e: IllegalArgumentException) {
            Log.w(TAG, "getOutputSizes(PRIVATE) 不可用: ${e.message}")
            null
        }
        return (byFormat ?: map.getOutputSizes(SurfaceTexture::class.java))
            ?.toList()
            .orEmpty()
    }

    /**
     * 挑帧率区间。
     *
     * 优先要 [fps, fps] 这种固定区间：它给出恒定节拍。动态区间（如 [15,30]）在暗光下
     * 会自动掉帧，下游封装和播放都会受影响。
     */
    fun pickFpsRange(characteristics: CameraCharacteristics, fps: Int): Range<Int> {
        val available = characteristics
            .get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)
            ?.toList()
            .orEmpty()

        Log.i(TAG, "可选帧率区间: ${available.joinToString()}")
        return pickFpsRangeFrom(available, fps)
    }

    /**
     * 协商帧率区间的**纯逻辑**部分。理由同 [pickSizeFrom]：冷重建时手上只有缓存的能力快照。
     *
     * **只把 `upper` 当作「帧率」**：报给编码器的帧率必须和相机真正跑的节拍一致，
     * 而相机跑的上限就是 `upper`。动态区间（如 [15,30]）的下限只在暗光下才用到。
     */
    fun pickFpsRangeFrom(available: List<Range<Int>>, fps: Int): Range<Int> {
        if (available.isEmpty()) return Range(fps, fps)

        available.firstOrNull { it.lower == fps && it.upper == fps }?.let { return it }
        available.filter { it.upper == fps }.maxByOrNull { it.lower }?.let { return it }
        available.filter { it.upper <= fps }.maxByOrNull { it.upper }?.let { return it }

        val fallback = available.maxByOrNull { it.upper }!!
        Log.w(TAG, "找不到合适的 $fps fps 固定区间，退回 $fallback")
        return fallback
    }
}
