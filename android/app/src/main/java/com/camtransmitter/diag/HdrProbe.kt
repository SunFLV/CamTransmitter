package com.camtransmitter.diag

import android.content.Context
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.params.DynamicRangeProfiles
import android.hardware.camera2.params.OutputConfiguration
import android.hardware.camera2.params.SessionConfiguration
import android.graphics.ImageFormat
import android.media.ImageReader
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.view.Surface
import com.camtransmitter.camera.CameraSelection
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit

/**
 * HEVC Main10 HDR 的 **go/no-go 探针**。
 *
 * ## 为什么必须先探针再写代码
 *
 * 这台设备（小米 17 Pro / SM8850）的编解码器能力**静态查不出来**：Qualcomm 的
 * `media_codecs_canoe_v1.xml` 全文件 0 条 profile 声明，Codec2 组件是**运行时**才上报
 * profile 的。之前「XML 里 grep 不到 main10 → 不支持」是假警报 —— 那个文件结构上就不含该信息。
 * 所以唯一的判定方式是真机跑一遍。
 *
 * ## 它回答的四个问题
 *
 * 1. **编码器声明了什么。** `MediaCodecList(ALL_CODECS)` 里 `video/hevc` 编码器的
 *    `profileLevels` 含不含 `HEVCProfileMain10HDR10` / `HDR10Plus`。
 * 2. **HDR `MediaFormat` 能不能 configure 出输入面。** 这一步挂了就没有下文。
 * 3. **相机会话接不接受这个面。** 走 `OutputConfiguration.setDynamicRangeProfile`（API 33+）
 *    把动态范围档位告诉相机 —— 相机不认这个档位就会 `onConfigureFailed`。
 * 4. **出来的码流是不是真 10-bit。** 扫两秒真画面存成 Annex-B 文件，用 ffprobe 验
 *    `pix_fmt=yuv420p10le` + `color_transfer=smpte2084`/`arib-std-b67`。
 *    前三步全绿但这一步是 8-bit 的话，说明编码器默默降级了 —— 那才是最容易骗过人的失败。
 *
 * ## 这是**一次性代码**
 *
 * 它不接进 [com.camtransmitter.pipeline.StreamPipeline]，不碰 `StreamSettings`，
 * 自己开关相机、自己建会话。用户在计划里明确要求「**没有探针结论前不要写 HDR 的正式链路**」。
 * 拿到结论之后，正式链路按结论写；这个类就该删掉。
 */
object HdrProbe {

    private const val TAG = "HdrProbe"

    /** 每个候选档位的采集时长。够编码器吐若干 GOP，又不至于让用户等太久。 */
    private const val CAPTURE_MS = 2000L

    /** 每路最多存这么多字节。1080p30 两秒大约 1–2MB，12MB 是安全上限。 */
    private const val MAX_BYTES = 12 * 1024 * 1024

    private const val WIDTH = 1920
    private const val HEIGHT = 1080

    /** 预览替身的尺寸。挑个小尺寸就行 —— 这里验的是「相机接不接受这个输出组合」，不是画质。 */
    private const val PREVIEW_WIDTH = 640
    private const val PREVIEW_HEIGHT = 480
    private const val FPS = 30
    private const val BITRATE = 20_000_000

    /** 一个待试的档位。 */
    private data class Candidate(
        /** 给用户看的名字。 */
        val label: String,
        /** `MediaFormat.KEY_PROFILE` 的值。 */
        val hevcProfile: Int,
        /** `MediaFormat.KEY_COLOR_TRANSFER` 的值 —— 它决定了 ffprobe 读到的是 smpte2084 还是 HLG。 */
        val transfer: Int,
        /** `OutputConfiguration.setDynamicRangeProfile` 的值；null = 不下发（API < 33）。 */
        val cameraRange: Long?,
        /** 存盘用的短名。 */
        val slug: String,
    )

    /**
     * 降级顺序照抄计划：HDR10 → HLG10。
     *
     * SDR 的 HEVC / H.264 不在这里试 —— H.264 是现役基线，HEVC SDR 只是「10-bit 不行时
     * 退而求其次」的备选，等前两档的结论出来再定要不要测。
     */
    private val CANDIDATES: List<Candidate> = buildList {
        add(
            Candidate(
                label = "HDR10（PQ / BT.2020）",
                hevcProfile = MediaCodecInfo.CodecProfileLevel.HEVCProfileMain10HDR10,
                transfer = MediaFormat.COLOR_TRANSFER_ST2084,
                cameraRange = if (Build.VERSION.SDK_INT >= 33) {
                    DynamicRangeProfiles.HDR10
                } else {
                    null
                },
                slug = "hdr10",
            )
        )
        add(
            Candidate(
                label = "HLG10（HLG / BT.2020）",
                hevcProfile = MediaCodecInfo.CodecProfileLevel.HEVCProfileMain10HDR10,
                transfer = MediaFormat.COLOR_TRANSFER_HLG,
                cameraRange = if (Build.VERSION.SDK_INT >= 33) {
                    DynamicRangeProfiles.HLG10
                } else {
                    null
                },
                slug = "hlg10",
            )
        )
    }

    /** 一个候选档位跑完的结果。[failure] 非 null 表示中途挂了，后面的字段就没意义。 */
    private data class Attempt(
        val candidate: Candidate,
        val encoderConfigured: Boolean = false,
        val sessionConfigured: Boolean = false,
        val bytes: Int = 0,
        val file: File? = null,
        val failure: String? = null,
    )

    /** 探针的最终结论。 */
    data class Report(val verdict: String, val lines: List<String>)

    /**
     * 跑一遍探针。**必须在流水线空闲时调用** —— 它要独占相机。
     *
     * 整个过程在一条自己的线程上跑（要开关相机、要等编码器），完成后回调派发到主线程。
     */
    fun run(context: Context, onDone: (Report) -> Unit) {
        val main = Handler(context.mainLooper)
        Thread({
            val report = try {
                runBlocking(context)
            } catch (e: Exception) {
                Log.e(TAG, "探针自身崩了", e)
                Report("探针失败：${e.message}", listOf("探针自身抛出异常：${e.javaClass.simpleName}: ${e.message}"))
            }
            main.post { onDone(report) }
        }, "hdr-probe").start()
    }

    // ---- 下面是探针线程上的逻辑 ----

    private fun runBlocking(context: Context): Report {
        val lines = mutableListOf<String>()

        val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
        val cameraId = CameraSelection.findDefaultCameraId(manager)
        if (cameraId == null) return Report("没有可用摄像头", listOf("设备上找不到任何摄像头。"))

        // 问题 1：编码器声明了什么
        val declared = inspectHevcEncoders()
        lines += "① HEVC 编码器声明的 profile："
        if (declared.isEmpty()) {
            lines += "  没有找到任何 video/hevc 编码器。"
        } else {
            declared.forEach { (name, profiles) ->
                lines += "  · $name"
                profiles.forEach { lines += "      $it" }
            }
        }
        val main10Declared = declared.values.any { profiles ->
            profiles.any { it.contains("Main10") }
        }
        lines += "  → Main10 " + if (main10Declared) "有声明" else "**没有任何声明**"

        // 问题 3 的前置：相机自己声明的动态范围档位。这条很便宜，先读了能少走弯路。
        lines += ""
        lines += "② 相机声明的动态范围档位："
        val cameraRanges = declaredCameraRangeProfiles(manager, cameraId)
        if (cameraRanges == null) {
            lines += "  API < 33，读不到 REQUEST_AVAILABLE_DYNAMIC_RANGE_PROFILES。"
        } else if (cameraRanges.isEmpty()) {
            lines += "  空集 —— 这颗相机不支持任何 10-bit 动态范围档位。"
        } else {
            cameraRanges.forEach { lines += "  · $it" }
        }

        // 问题 2/3/4：逐个候选档位真跑一遍
        val attempts = CANDIDATES.map { candidate ->
            lines += ""
            lines += "③ 试 ${candidate.label}"
            val attempt = tryCandidate(context, manager, cameraId, candidate) { line -> lines += line }
            if (attempt.failure != null) {
                lines += "  ✗ ${attempt.failure}"
            } else {
                lines += "  ✓ 采到 ${attempt.bytes} 字节 → ${attempt.file?.name}"
            }
            attempt
        }

        val succeeded = attempts.filter { it.failure == null && it.bytes > 0 }

        // ④ 双输出：正式流水线要同时挂预览面和编码器面，而相机通常要求同一会话里的
        //    各输出动态范围档位互相兼容。上面那几轮都是**单输出**，验不到这一条 ——
        //    而它恰恰是接正式链路时最先撞上的坑（「HDR 能用，但一加预览就 onConfigureFailed」）。
        val dual = CANDIDATES.firstOrNull { succeeded.any { s -> s.candidate.slug == it.slug } }
        val dualAttempt = if (dual == null) {
            lines += ""
            lines += "④ 双输出（预览 STANDARD + 编码器 HDR）：单输出都还没通，跳过"
            null
        } else {
            lines += ""
            lines += "④ 双输出：${dual.label} 编码器 + STANDARD 预览面"
            val attempt = tryCandidate(context, manager, cameraId, dual, dualOutput = true) { line ->
                lines += line
            }
            if (attempt.failure != null) {
                lines += "  ✗ ${attempt.failure}"
            } else {
                lines += "  ✓ 采到 ${attempt.bytes} 字节 → ${attempt.file?.name}"
            }
            attempt
        }
        val verdict = when {
            succeeded.isEmpty() -> "**不可用** —— 两档都没跑通，HDR 开关不该出现"
            dualAttempt?.failure != null ->
                "**单输出可用，但加预览面就挂** —— " +
                    succeeded.joinToString("、") { it.candidate.label } +
                    " 的单输出能跑，双输出被相机拒绝。正式流水线要同时挂预览面，" +
                    "所以等于**不可用**；除非单独再试「预览也用 HDR 档位」。"
            else -> "**可用** —— " + succeeded.joinToString("、") { it.candidate.label } +
                "（码流本身是 10-bit 与否要在 PC 上用 ffprobe 验，见下）"
        }

        lines += ""
        lines += "⑤ 下一步：把文件 pull 到 PC 验码流"
        val files = (attempts + listOfNotNull(dualAttempt)).mapNotNull { it.file }
        if (files.isEmpty()) {
            lines += "  没有产出文件。"
        } else {
            files.forEach { lines += "  adb pull ${it.absolutePath}" }
            lines += "  然后：ffprobe -show_streams <文件>，看 pix_fmt / color_transfer / color_primaries"
        }

        return Report(verdict, lines)
    }

    /** 问题 1：列出每个 HEVC 编码器声明的 profile。 */
    private fun inspectHevcEncoders(): Map<String, List<String>> {
        val out = linkedMapOf<String, List<String>>()
        for (info in MediaCodecList(MediaCodecList.ALL_CODECS).codecInfos) {
            if (info.isEncoder.not()) continue
            if (info.supportedTypes.none { it.equals(MediaFormat.MIMETYPE_VIDEO_HEVC, ignoreCase = true) }) continue

            val profiles = try {
                info.getCapabilitiesForType(MediaFormat.MIMETYPE_VIDEO_HEVC).profileLevels
                    .map { profileName(it.profile) }
                    .distinct()
                    .sorted()
            } catch (e: Exception) {
                listOf("查询失败：${e.message}")
            }
            out[info.name] = profiles.ifEmpty { listOf("（没有任何 profileLevels 条目）") }
        }
        return out
    }

    private fun profileName(profile: Int): String = when (profile) {
        MediaCodecInfo.CodecProfileLevel.HEVCProfileMain -> "Main"
        MediaCodecInfo.CodecProfileLevel.HEVCProfileMain10 -> "Main10"
        MediaCodecInfo.CodecProfileLevel.HEVCProfileMain10HDR10 -> "Main10HDR10"
        MediaCodecInfo.CodecProfileLevel.HEVCProfileMain10HDR10Plus -> "Main10HDR10Plus"
        else -> "profile#$profile"
    }

    /** 问题 3 的前置：相机声明支持的动态范围档位。API 33 以下返回 null。 */
    private fun declaredCameraRangeProfiles(manager: CameraManager, cameraId: String): List<String>? {
        if (Build.VERSION.SDK_INT < 33) return null
        return try {
            // 注意类型：API 33 里这个类是单数的 DynamicRangeProfile，34 起改成复数的
            // DynamicRangeProfiles，并且**整个类就是一个档位集合**（不再是单个档位的包装）。
            // 这里按 34+ 的形状写，因为 compileSdk 是 36。
            manager.getCameraCharacteristics(cameraId)
                .get(CameraCharacteristics.REQUEST_AVAILABLE_DYNAMIC_RANGE_PROFILES)
                ?.supportedProfiles
                ?.map { rangeProfileName(it) }
                ?.sorted()
                .orEmpty()
        } catch (e: Exception) {
            listOf("查询失败：${e.message}")
        }
    }

    private fun rangeProfileName(profile: Long): String = when (profile) {
        DynamicRangeProfiles.STANDARD -> "STANDARD（SDR）"
        DynamicRangeProfiles.HDR10 -> "HDR10"
        DynamicRangeProfiles.HLG10 -> "HLG10"
        DynamicRangeProfiles.HDR10_PLUS -> "HDR10+"
        DynamicRangeProfiles.DOLBY_VISION_10B_HDR_REF -> "Dolby Vision 10-bit HDR (ref)"
        DynamicRangeProfiles.DOLBY_VISION_10B_HDR_OEM -> "Dolby Vision 10-bit HDR (oem)"
        DynamicRangeProfiles.DOLBY_VISION_8B_HDR_REF -> "Dolby Vision 8-bit HDR (ref)"
        DynamicRangeProfiles.DOLBY_VISION_8B_HDR_OEM -> "Dolby Vision 8-bit HDR (oem)"
        else -> "档位 #$profile"
    }

    /**
     * 真跑一档：配编码器 → 开相机 → 建会话 → 采 [CAPTURE_MS] 毫秒 → 收尾。
     *
     * 任何一步失败都**立刻记下来并返回**，不做「再试试别的参数」的补救 ——
     * 探针要的是干净的 go/no-Go，不是「调一调也许能行」。
     *
     * @param dualOutput true = 再挂一路 **STANDARD 档位的预览面**，模拟正式流水线的形状。
     *   用 `ImageReader` 当替身而不是真的 `SurfaceView`：探针跑在后台线程、没有界面，
     *   而 ImageReader 的 `OutputConfiguration` 默认就是 STANDARD，正是要试的那种组合。
     */
    private fun tryCandidate(
        context: Context,
        manager: CameraManager,
        cameraId: String,
        candidate: Candidate,
        dualOutput: Boolean = false,
        log: (String) -> Unit,
    ): Attempt {
        val slug = if (dualOutput) "${candidate.slug}-dual" else candidate.slug
        val thread = HandlerThread("hdr-probe-$slug").apply { start() }
        val handler = Handler(thread.looper)
        val chunks = ByteArrayOutputStream()
        var codec: MediaCodec? = null
        var device: CameraDevice? = null
        var session: CameraCaptureSession? = null
        var surface: Surface? = null
        var previewReader: ImageReader? = null

        try {
            // --- 问题 2：HDR MediaFormat 能不能 configure 出输入面 ---
            val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_HEVC, WIDTH, HEIGHT).apply {
                setInteger(
                    MediaFormat.KEY_COLOR_FORMAT,
                    MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface,
                )
                setInteger(MediaFormat.KEY_BIT_RATE, BITRATE)
                setInteger(MediaFormat.KEY_FRAME_RATE, FPS)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
                setInteger(
                    MediaFormat.KEY_BITRATE_MODE,
                    MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR,
                )
                setInteger(MediaFormat.KEY_PROFILE, candidate.hevcProfile)
                setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT2020)
                setInteger(MediaFormat.KEY_COLOR_TRANSFER, candidate.transfer)
                setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED)
            }

            val c = try {
                MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_HEVC)
            } catch (e: Exception) {
                return Attempt(candidate, failure = "找不到 HEVC 编码器：${e.message}")
            }
            codec = c

            try {
                c.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            } catch (e: Exception) {
                return Attempt(candidate, failure = "configure 失败（该档位不被编码器接受）：${e.message}")
            }

            val inputSurface = try {
                c.createInputSurface()
            } catch (e: Exception) {
                return Attempt(candidate, failure = "createInputSurface 失败：${e.message}")
            }
            surface = inputSurface

            try {
                c.start()
            } catch (e: Exception) {
                return Attempt(candidate, failure = "编码器 start 失败：${e.message}")
            }
            log("  · 编码器已 configure + start，输入面就绪")

            // --- 问题 3：相机会话接不接受这个面 ---
            val opened = CountDownLatch(1)
            var openError: String? = null
            manager.openCamera(cameraId, object : CameraDevice.StateCallback() {
                override fun onOpened(d: CameraDevice) {
                    device = d
                    opened.countDown()
                }
                override fun onDisconnected(d: CameraDevice) {
                    d.close()
                    openError = "相机被断开"
                    opened.countDown()
                }
                override fun onError(d: CameraDevice, error: Int) {
                    d.close()
                    openError = "打开相机失败，错误码 $error"
                    opened.countDown()
                }
            }, handler)

            if (!opened.await(5, TimeUnit.SECONDS)) {
                return Attempt(candidate, encoderConfigured = true, failure = "等待相机打开超时")
            }
            openError?.let {
                return Attempt(candidate, encoderConfigured = true, failure = it)
            }
            val cam = device ?: return Attempt(candidate, encoderConfigured = true, failure = "相机为 null")

            val outCfg = OutputConfiguration(inputSurface)
            if (candidate.cameraRange != null) {
                try {
                    outCfg.setDynamicRangeProfile(candidate.cameraRange)
                } catch (e: Exception) {
                    return Attempt(
                        candidate,
                        encoderConfigured = true,
                        failure = "setDynamicRangeProfile 失败（相机不接受这个档位）：${e.message}",
                    )
                }
            } else {
                log("  · API < 33，不下发动态范围档位，只靠编码器侧 HDR 格式")
            }

            val outputs = mutableListOf(outCfg)

            // 双输出：再加一路 STANDARD 档位的预览面（ImageReader 替身）。
            // 必须把它的图像一直取走并 close，否则 BufferQueue 满了会让整个会话卡住 ——
            // 那种卡住看起来像「HDR 不行」，其实只是没人消费预览帧。
            if (dualOutput) {
                val reader = ImageReader.newInstance(
                    PREVIEW_WIDTH,
                    PREVIEW_HEIGHT,
                    ImageFormat.YUV_420_888,
                    3,
                )
                reader.setOnImageAvailableListener({ r ->
                    try {
                        r.acquireLatestImage()?.close()
                    } catch (_: Exception) {
                    }
                }, handler)
                previewReader = reader
                outputs += OutputConfiguration(reader.surface)
                log("  · 已加一路 STANDARD 预览面 ${PREVIEW_WIDTH}x$PREVIEW_HEIGHT（ImageReader 替身）")
            }

            val sessionReady = CountDownLatch(1)
            var sessionError: String? = null
            val config = SessionConfiguration(
                SessionConfiguration.SESSION_REGULAR,
                outputs,
                { r -> handler.post(r) },
                object : CameraCaptureSession.StateCallback() {
                    override fun onConfigured(s: CameraCaptureSession) {
                        session = s
                        sessionReady.countDown()
                    }
                    override fun onConfigureFailed(s: CameraCaptureSession) {
                        sessionError = if (dualOutput) {
                            "onConfigureFailed —— 相机不接受「STANDARD 预览 + 该档位编码器」的组合" +
                                "（同一会话里各输出的动态范围档位必须互相兼容）"
                        } else {
                            "onConfigureFailed —— 相机拒绝了这个输出配置（该档位大概率不被支持）"
                        }
                        sessionReady.countDown()
                    }
                },
            )
            cam.createCaptureSession(config)

            if (!sessionReady.await(5, TimeUnit.SECONDS)) {
                return Attempt(candidate, encoderConfigured = true, failure = "等待会话配置超时")
            }
            sessionError?.let {
                return Attempt(candidate, encoderConfigured = true, failure = it)
            }
            val s = session ?: return Attempt(candidate, encoderConfigured = true, failure = "会话为 null")
            log("  · 相机会话已接受该输出面")

            // --- 问题 4：采两秒真画面 ---
            val fpsRange = CameraSelection.pickFpsRangeFrom(
                manager.getCameraCharacteristics(cameraId)
                    .get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)
                    ?.toList().orEmpty(),
                FPS,
            )
            val request = cam.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                addTarget(inputSurface)
                // 预览面也得进 target，否则它一帧都不产出 —— 而它不产出是不会报错的，
                // 只会在 BufferQueue 上默默积压，把整个会话拖死
                previewReader?.let { addTarget(it.surface) }
                set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO)
                set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, fpsRange)
                set(CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE, CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE_ON)
            }.build()

            // 采集和排出编码器要同时进行：编码器的输出缓冲是有限的，只喂不排会直接卡死。
            val collector = Thread({
                val info = MediaCodec.BufferInfo()
                val deadline = System.currentTimeMillis() + CAPTURE_MS
                while (System.currentTimeMillis() < deadline && chunks.size() < MAX_BYTES) {
                    val index = try {
                        c.dequeueOutputBuffer(info, 20_000L)
                    } catch (e: IllegalStateException) {
                        break
                    }
                    if (index < 0) continue
                    try {
                        if (info.size > 0) {
                            val buf = c.getOutputBuffer(index)
                            if (buf != null) {
                                buf.position(info.offset)
                                buf.limit(info.offset + info.size)
                                val arr = ByteArray(info.size)
                                buf.get(arr)
                                synchronized(chunks) { chunks.write(arr) }
                            }
                        }
                    } finally {
                        c.releaseOutputBuffer(index, false)
                    }
                }
            }, "hdr-probe-drain")
            collector.start()

            s.setRepeatingRequest(request, null, handler)
            collector.join(CAPTURE_MS + 2000)

            val bytes = synchronized(chunks) { chunks.size() }
            if (bytes == 0) {
                return Attempt(
                    candidate,
                    encoderConfigured = true,
                    sessionConfigured = true,
                    failure = "会话跑起来了但编码器一个字节都没吐 —— 相机可能没往这个面送帧",
                )
            }

            val dir = File(context.getExternalFilesDir(null), "hdrprobe").apply { mkdirs() }
            val file = File(dir, "hdr-$slug.h265")
            file.writeBytes(synchronized(chunks) { chunks.toByteArray() })
            log("  · 相机 + 编码器 + 会话全通，10-bit 是否真的生效留给 ffprobe 判定")

            return Attempt(
                candidate = candidate,
                encoderConfigured = true,
                sessionConfigured = true,
                bytes = bytes,
                file = file,
            )
        } catch (e: Exception) {
            Log.e(TAG, "试 ${candidate.label} 时抛异常", e)
            return Attempt(candidate, failure = "${e.javaClass.simpleName}: ${e.message}")
        } finally {
            // 收尾顺序和正式流水线一致：**先停相机再停编码器**（会话里挂着编码器的输入面）
            try {
                session?.close()
            } catch (_: Exception) {
            }
            try {
                device?.close()
            } catch (_: Exception) {
            }
            try {
                codec?.stop()
            } catch (_: Exception) {
            }
            try {
                codec?.release()
            } catch (_: Exception) {
            }
            try {
                previewReader?.close()
            } catch (_: Exception) {
            }
            try {
                surface?.release()
            } catch (_: Exception) {
            }
            thread.quitSafely()
        }
    }
}
