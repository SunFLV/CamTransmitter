package com.camtransmitter.camera

import android.content.Context
import android.graphics.Rect
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.params.OutputConfiguration
import android.hardware.camera2.params.SessionConfiguration
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.util.Range
import android.view.Surface
import java.util.concurrent.Executor

/**
 * Camera2 会话管理：把同一路相机画面同时送到预览面和编码器输入面。
 *
 * 两个输出挂在一个会话上，所以相机只开一次、只跑一条流水线。这是刻意的设计：
 * 后续 M2 要在同一份编码结果上再接一路 RTMP，扇出发生在**编码之后**，
 * 绝不第二次打开相机（相机会话是独占的，第二次打开必然失败）。
 *
 * 所有相机回调都在自己的 HandlerThread 上，不占用主线程。
 *
 * **热参数**（变焦/防抖/对焦/曝光）走 [updateParams]，只重新下发一次重复请求，
 * 会话、编码器输入面、TCP 连接全都不动 —— 见 [CaptureParams]。
 */
class Camera2Controller(
    private val context: Context,
    private val onError: (String) -> Unit,
) {

    companion object {
        private const val TAG = "Camera2Controller"

        /** [stop] 里等相机线程退出的上限。到点就走，不等它 —— 理由见 [stop]。 */
        private const val STOP_TIMEOUT_MS = 500L
    }

    /**
     * 一次会话建立之后就不再变的东西。热更新要用它重建 CaptureRequest，
     * 否则就得把 previewSurface / fpsRange 这些一路透传下来。
     */
    private class SessionState(
        val device: CameraDevice,
        val session: CameraCaptureSession,
        /** 本次会话真正挂着的相机输出面：零拷贝时是「预览 + 编码器」，抠像时只有 GLES 中间面。 */
        val outputs: List<Surface>,
        val fpsRange: Range<Int>,
        /** `SENSOR_INFO_ACTIVE_ARRAY_SIZE`，低版本做裁切变焦时算裁切框用。 */
        val activeArray: Rect?,
        val zoom: CameraSelection.ZoomRange,
        /** 设备声明过的对焦模式。**不在表里的值会让整个 request 被拒、会话直接死。** */
        val afModes: List<Int>,
        val stabilizationModes: List<Int>,
    )

    private var thread: HandlerThread? = null
    private var handler: Handler? = null

    private var state: SessionState? = null

    /** 当前生效的热参数。由 [updateParams] 改写，[buildRequest] 读。 */
    private var params = CaptureParams(
        zoom = 1f,
        stabilization = -1,
        afMode = -1,
        exposureCompensation = 0,
    )

    val isRunning: Boolean get() = state != null

    /**
     * @param previewSurface 屏幕上那个预览面的 Surface（就是 `SurfaceView` 自己的那个，
     *                       见 `MainActivity.previewSurface`）。**它只是个普通的相机输出面** ——
     *                       它在屏幕上多大、怎么显示是 `PreviewLayout` 的事，这里一个像素都不管。
     * @param encoderSurface [com.camtransmitter.encode.VideoEncoder.inputSurface]
     * @param fpsRange       必须是设备在 CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES 里声明过的区间，
     *                       用没声明过的值会让会话创建失败
     * @param initial        开局的热参数；之后靠 [updateParams] 改
     * @param encoderDynamicRange 编码器输出面该声明的动态范围档位
     *                       （`DynamicRangeProfiles.HLG10` 等）；null = SDR，不下发。
     *                       **由编码器决定再传进来**，因为「相机要怎么采」取决于
     *                       「编码器实际配成了哪一档」（HDR 配不起来会降级成 SDR）。
     * @param physicalId 锁定的物理镜头；null = 用逻辑多摄，由系统自己挑。
     * @param mattingInput 抠像打开时的 GLES 中间面。非 null 时相机**只**输出到这里，
     *                     [previewSurface] / [encoderSurface] 改由 GLES 渲染；
     *                     null 时走原来的两路零拷贝。
     * @param describe 这次组合的人话描述，**只用来写报错**。
     *                 「相机不接受这个组合」后面必须跟得上「哪个组合」，
     *                 否则用户拿着一句没有主语的错误无从下手。
     *
     * **没有方向参数**：HAL 这一层给不了（见 [createSession] 里的说明）。
     */
    fun start(
        cameraId: String,
        previewSurface: Surface,
        encoderSurface: Surface,
        fpsRange: Range<Int>,
        initial: CaptureParams,
        encoderDynamicRange: Long? = null,
        physicalId: String? = null,
        describe: String = "",
        mattingInput: Surface? = null,
    ) {
        check(thread == null) { "相机已经在运行了" }
        params = initial

        val ht = HandlerThread("cam-transmitter").apply { start() }
        thread = ht
        handler = Handler(ht.looper)

        val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
        val callback = object : CameraDevice.StateCallback() {
            override fun onOpened(device: CameraDevice) {
                Log.i(TAG, "相机已打开 id=${device.id}")
                createSession(
                    device,
                    previewSurface,
                    encoderSurface,
                    fpsRange,
                    encoderDynamicRange,
                    physicalId,
                    describe,
                    mattingInput,
                )
            }

            override fun onDisconnected(device: CameraDevice) {
                Log.w(TAG, "相机被断开（多半是被其他应用抢占了）")
                device.close()
                if (state?.device === device) state = null
                onError("相机被其他应用占用或断开")
            }

            override fun onError(device: CameraDevice, error: Int) {
                Log.e(TAG, "相机错误，错误码 $error")
                device.close()
                if (state?.device === device) state = null
                onError("相机打开失败，错误码 $error")
            }
        }

        try {
            manager.openCamera(cameraId, callback, handler)
        } catch (e: SecurityException) {
            onError("没有相机权限：${e.message}")
        } catch (e: IllegalArgumentException) {
            onError("摄像头 id 无效：$cameraId")
        } catch (e: Exception) {
            onError("打开相机异常：${e.message}")
        }
    }

    /**
     * 热更新采集参数：只重新下发一次重复请求，**不重建会话**。
     *
     * 调用方可以从任何线程调；真正的动作会被派到相机线程上，和会话建立串行。
     * 参数非法（设备没声明过的对焦/防抖模式）不会让会话崩掉，只会记一条警告并跳过该项。
     */
    fun updateParams(new: CaptureParams) {
        val h = handler
        if (h == null) {
            Log.w(TAG, "相机没在跑，热更新被丢弃")
            return
        }
        h.post {
            val s = state ?: return@post
            params = new
            try {
                s.session.setRepeatingRequest(buildRequest(s), null, h)
                Log.i(
                    TAG,
                    "热参数已下发：变焦=${new.zoom} 防抖=${new.stabilization} " +
                        "对焦=${new.afMode} EV档=${new.exposureCompensation}",
                )
            } catch (e: Exception) {
                // 单次 setRepeatingRequest 失败不会自动结束会话，但画面会冻在上一帧，
                // 所以要让上层知道 —— 静默失败是最难查的一类故障。
                Log.e(TAG, "热更新下发失败", e)
                onError("应用相机参数失败：${e.message}")
            }
        }
    }

    /**
     * 停相机。**调用方可能是流水线线程，所以这里必须是有界的。**
     *
     * `session.close()` 和 `device.close()` 都是**无界**的 binder 调用。它们真的卡住过一次：
     * MIX Flip 折叠态请求了一个这设备其实给不了的组合之后，相机 HAL 挂了，
     * `close()` 再也没返回 —— 错误提示倒是发出去了，但流水线线程永远回不来，
     * 界面停在「已停止」而 App 再也起不动，只能杀进程。
     *
     * 所以两个 close 都挪到相机**自己的** HandlerThread 上，调用方只等一个有界的
     * [STOP_TIMEOUT_MS]。超时就大声记一行然后走人：宁可漏一个没关掉的相机设备
     * （下次启动会报 `ERROR_CAMERA_IN_USE`，至少是句能读懂的话），
     * 也不要让流水线线程给一个坏掉的 HAL 陪葬。
     */
    fun stop() {
        val h = handler
        val t = thread
        val s = state
        state = null

        if (h != null && t != null && t.isAlive) {
            h.post {
                try {
                    s?.session?.close()
                } catch (e: Exception) {
                    Log.w(TAG, "关闭会话异常: ${e.message}")
                }

                try {
                    s?.device?.close()
                } catch (e: Exception) {
                    Log.w(TAG, "关闭相机异常: ${e.message}")
                }
            }
        } else {
            // 线程已经没了（或者压根没起来）。就地关 —— 这条路走不到 binder 卡死那一步，
            // 因为线程不在就说明没人还在用这个设备。
            try {
                s?.session?.close()
            } catch (e: Exception) {
                Log.w(TAG, "关闭会话异常: ${e.message}")
            }

            try {
                s?.device?.close()
            } catch (e: Exception) {
                Log.w(TAG, "关闭相机异常: ${e.message}")
            }
        }

        // quitSafely 会把**已经排进队列**的消息跑完，上面那条 close 就在里面。
        t?.quitSafely()
        try {
            t?.join(STOP_TIMEOUT_MS)
            if (t != null && t.isAlive) {
                Log.e(
                    TAG,
                    "相机线程 ${STOP_TIMEOUT_MS}ms 内没退出来 —— 多半是某个 close 卡在 binder 上了。" +
                        "不等了，放流水线线程走（可能漏一个没关掉的设备）",
                )
            }
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        thread = null
        handler = null

        Log.i(TAG, "相机已停止")
    }

    private fun createSession(
        device: CameraDevice,
        previewSurface: Surface,
        encoderSurface: Surface,
        fpsRange: Range<Int>,
        encoderDynamicRange: Long?,
        physicalId: String?,
        describe: String,
        mattingInput: Surface?,
    ) {
        val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
        val ch = try {
            manager.getCameraCharacteristics(device.id)
        } catch (e: Exception) {
            Log.e(TAG, "拿不到相机能力，热参数将无法防御性校验", e)
            null
        }

        val callback = object : CameraCaptureSession.StateCallback() {
            override fun onConfigured(session: CameraCaptureSession) {
                state = SessionState(
                    device = device,
                    session = session,
                    outputs = if (mattingInput != null) listOf(mattingInput) else listOf(previewSurface, encoderSurface),
                    fpsRange = fpsRange,
                    activeArray = ch?.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE),
                    zoom = ch?.let { CameraSelection.zoomRangeOf(it) }
                        ?: CameraSelection.ZoomRange(1f, 1f, usesRatioApi = true),
                    afModes = ch?.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES)
                        ?.toList().orEmpty(),
                    stabilizationModes = ch
                        ?.get(CameraCharacteristics.CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES)
                        ?.toList().orEmpty(),
                )
                try {
                    session.setRepeatingRequest(buildRequest(state!!), null, handler)
                    Log.i(
                        TAG,
                        if (mattingInput != null) {
                            "预览请求已提交，单路输出到抠像中间面（预览/编码器由 GLES 送）"
                        } else {
                            "预览请求已提交，两路输出（预览 + 编码器）都在跑"
                        },
                    )
                } catch (e: Exception) {
                    Log.e(TAG, "提交预览请求失败", e)
                    onError("发起预览请求失败：${e.message}")
                }
            }

            override fun onConfigureFailed(session: CameraCaptureSession) {
                // 这个回调不给原因，所以只能把**请求的那个组合**报出来 ——
                // 预检放行之后还是失败（假阳、或者预检本身问不出来），这里是最后一道。
                Log.e(TAG, "相机会话配置失败：$describe")
                onError("相机会话配置失败：$describe")
            }
        }

        // 编码器输出面要一起声明动态范围档位。**只配编码器、不告诉相机是不够的** ——
        // 相机会照 SDR 采，于是那条「HLG」码流里装的其实是 SDR 数据。
        // 画面上几乎看不出差别，要拿 ffprobe 看 pix_fmt 才发现：
        // 和「HDR 打开后是 8-bit」一样，属于最难查的一类谎话。
        //
        // 预览面**故意不下发档位**（保持 STANDARD）：真机探针验过
        // 「HLG10 编码器 + STANDARD 预览」这个组合是能配起来的，
        // 而且出来的码流和单输出时逐字节一致。
        // 抠像时相机根本不往编码器面写（GLES 才写），所以那条面不进会话，
        // 动态范围档位自然也无从声明 —— StreamPipeline 已经把 HDR 收敛成 SDR 了。
        val sessionOutputs = if (mattingInput != null) {
            listOf(OutputConfiguration(mattingInput))
        } else {
            val encoderOutput = OutputConfiguration(encoderSurface)
            if (encoderDynamicRange != null) {
                if (Build.VERSION.SDK_INT >= 33) {
                    try {
                        encoderOutput.setDynamicRangeProfile(encoderDynamicRange)
                        Log.i(TAG, "编码器输出面已声明动态范围档位 $encoderDynamicRange")
                    } catch (e: Exception) {
                        // 这里**不做降级重试**：相机会话是异步配的，重试要等 onConfigureFailed，
                        // 而那个回调不给原因，分不清是「档位不认」还是「尺寸组合不认」。
                        Log.e(TAG, "相机拒绝动态范围档位 $encoderDynamicRange", e)
                        onError("相机不接受它自己声明支持的动态范围档位 $encoderDynamicRange")
                        return
                    }
                } else {
                    Log.w(TAG, "API ${Build.VERSION.SDK_INT} < 33，无法声明动态范围档位")
                    onError("这台 Android 版本太老（API < 33），不支持 HDR 采集")
                    return
                }
            }
            listOf(OutputConfiguration(previewSurface), encoderOutput)
        }

        // 这里**没有**方向相关的调用，是因为 HAL 这一层根本给不了：
        // `OutputConfiguration.setDisplayRotation` 这个 API 不存在（compileSdk 36 的
        // android.jar 里查无此方法）；`setMirrorMode` 存在但对 MediaCodec 输入面是 no-op；
        // `SCALER_ROTATE_AND_CROP` 这台设备没声明（`availableRotateAndCropModes = [0]`）。
        //
        // 所以方向只有一处，就是 PC 那一侧：
        // - **手机屏幕上那个预览不转**，朝向照旧由 HAL 给，`previewSurface` 就是一个普通的
        //   相机输出面。做过一脚本机预览旋转（0/90/180/270），撤掉了 —— 理由见
        //   `PreviewLayout` 的类注释：16:9 的画面转 90° 在横屏上只能缩成一条，不划算。
        // - **推出去的码流原样不动**，由 PC 在解码时转（PC 侧 `AppSettings.Rotation`：
        //   「那是这台电脑的显示偏好，不是手机设置」）
        //   —— 这正好符合「手机只出一路流，转码/分叉放 PC 端」。

        if (physicalId != null) {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P) {
                onError("Android ${Build.VERSION.SDK_INT} 不支持锁定物理镜头（要 API 28 以上）")
                return
            }
            try {
                sessionOutputs.forEach { it.setPhysicalCameraId(physicalId) }
                Log.i(TAG, "输出面已锁定物理镜头 $physicalId")
            } catch (e: IllegalArgumentException) {
                // id 不是这台设备的物理镜头。不接住的话它会一路飘到 onConfigureFailed，
                // 而那个回调不给原因 —— 用户只会看到一句「配置失败」，无从下手。
                Log.e(TAG, "相机不接受物理镜头 $physicalId", e)
                onError("相机不接受物理镜头 $physicalId：${e.message}")
                return
            }
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            val executor = Executor { command -> handler?.post(command) }
            val config = SessionConfiguration(
                SessionConfiguration.SESSION_REGULAR,
                sessionOutputs,
                executor,
                callback,
            )

            // 预检**不是闸门**：它只当场写一行日志、给报错提供线索，
            // 权威交给 createCaptureSession + 那边的看门狗。理由见下面那条注释。
            probeConfigurationSupported(device, config, describe)

            device.createCaptureSession(config)
        } else {
            @Suppress("DEPRECATION")
            device.createCaptureSession(
                sessionOutputs.map { it.surface },
                callback,
                handler,
            )
        }
    }

    /**
     * 建会话之前先问一句这个组合行不行。
     *
     * **这个 API 是建议性的，而且在这台设备上是稳定假阴，所以它只能当提示，不能当闸门。**
     *
     * 真机证据（17 Pro，`dumpsys media.camera -a` 那台）：在已打开的 device 上问过一张真值表，
     * 结论和尺寸、帧率、HDR **全都无关**，唯一的自变量是**输出面是不是那个真实的预览面**：
     *
     * | 输出面 | 结果 |
     * |---|---|
     * | 只有编码器面 / `ImageReader`(PRIVATE) 替身 | 通过 |
     * | 含真实预览面（`SurfaceView` 的 Surface，哪怕只有它一个） | 不通过 |
     * | 动态范围档位 0 / 4（HDR10） | 抛 `IllegalArgumentException`，HAL 返回 0x80000000 |
     *
     * （中途试过把预览面换成 `TextureView` 做旋转，那个版本这张表没重验过；现在已经换回
     * `SurfaceView`，和当初测的就是同一个面了。）结论（「不是闸门，只记日志放行」）不受影响 ——
     * 那是 `createCaptureSession` 建得起来这个事实决定的，跟预检说什么无关。
     *
     * 同一个 1080p 输出，换成 `ImageReader` 就通过、用真预览面就不通过 —— 所以它拒的是
     * 那个面本身，不是组合。而 `createCaptureSession` 用**同一个 config** 建得起来、
     * 两路输出都正常出帧。把它当闸门就是**每次启动都误杀**，而且没有任何补救余地：
     * 用户看到的是一句「相机不接受这个组合」，界面上却没有任何一项能改对
     * （3840x2160 + HDR 那台机器上撞到的就是这一次，怎么降都不对，因为问题根本不在这条组合上）。
     *
     * 所以这里只做两件事：记一行日志、给一句可操作的提示。放行之后：
     * - 假阴 → 会话照样建起来，问题当场消失
     * - 真不支持 → `onConfigureFailed`（那个回调不给原因，所以报错文本里带上 $describe）
     *   或者 [com.camtransmitter.pipeline.StreamPipeline] 的 3 秒看门狗接住
     *
     * 问不出来（旧设备、抛异常）同样放行，理由和上面一样。
     */
    private fun probeConfigurationSupported(
        device: CameraDevice,
        config: SessionConfiguration,
        describe: String,
    ) {
        try {
            if (!device.isSessionConfigurationSupported(config)) {
                // 提示里的三个方向必须和看门狗那句措辞一致 —— 同一个故障在两处报出来
                // 却给两套说法，用户会以为是两个不同的问题。
                Log.w(
                    TAG,
                    "会话预检说这个组合不行：$describe。" +
                        "（这个 API 有假阴，仍然照建；真失败会走 onConfigureFailed 或看门狗）" +
                        "如果真失败了：换个分辨率、关掉 HDR，或者换回逻辑摄像头再试",
                )
            }
        } catch (e: Exception) {
            Log.w(TAG, "会话预检问不出来（${e.message}），照建交给 createCaptureSession")
        }
    }

    private fun buildRequest(s: SessionState): CaptureRequest {
        return s.device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
            s.outputs.forEach { addTarget(it) }
            set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO)
            // 用固定帧率区间（如 [30,30]）给出恒定节拍，而不是让 AE 在暗光下自动掉帧
            set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, s.fpsRange)
            set(
                CaptureRequest.CONTROL_AE_ANTIBANDING_MODE,
                CaptureRequest.CONTROL_AE_ANTIBANDING_MODE_AUTO,
            )

            // 录制场景要用 CONTINUOUS_VIDEO：CONTINUOUS_PICTURE 会让对焦在画面里来回抽搐。
            // 但设备没声明过的模式会让整个 request 被拒（会话直接死），所以先对照能力表。
            if (params.afMode >= 0 && isSupported(params.afMode, s.afModes, "对焦")) {
                set(CaptureRequest.CONTROL_AF_MODE, params.afMode)
            }

            if (params.stabilization >= 0 &&
                isSupported(params.stabilization, s.stabilizationModes, "防抖")
            ) {
                set(CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE, params.stabilization)
            }

            // 档位索引由 CameraCapabilities.indexOfEv 钳制过；超出范围会让 request 被拒
            set(
                CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION,
                params.exposureCompensation,
            )

            applyZoom(this, s)
        }.build()
    }

    /** 能力表为空 = 该设备不报这项能力，当作「支持」放行，让相机会话自己去判断。 */
    private fun isSupported(value: Int, available: List<Int>, label: String): Boolean {
        if (available.isEmpty() || available.contains(value)) return true
        Log.w(TAG, "设备未声明该$label 模式 $value，本次跳过（可选：$available）")
        return false
    }

    /**
     * 变焦。走哪条路取决于设备：API 30+ 是真正的倍率，低版本只能裁切。
     *
     * 倍率会按设备声明的范围钳制 —— 越界的值会让 `setRepeatingRequest` 抛异常。
     */
    private fun applyZoom(builder: CaptureRequest.Builder, s: SessionState) {
        val zoom = params.zoom.coerceIn(s.zoom.min, s.zoom.max)

        if (s.zoom.usesRatioApi) {
            builder.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom)
            return
        }

        // 裁切路径：只能放大，1.0× 就是全幅
        val active = s.activeArray ?: return
        if (zoom <= 1f) {
            builder.set(CaptureRequest.SCALER_CROP_REGION, active)
            return
        }

        val w = (active.width() / zoom).toInt().coerceAtLeast(1)
        val h = (active.height() / zoom).toInt().coerceAtLeast(1)
        val left = (active.centerX() - w / 2).coerceIn(active.left, active.right - w)
        val top = (active.centerY() - h / 2).coerceIn(active.top, active.bottom - h)
        builder.set(CaptureRequest.SCALER_CROP_REGION, Rect(left, top, left + w, top + h))
    }
}
