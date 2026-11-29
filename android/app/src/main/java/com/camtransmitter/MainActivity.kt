package com.camtransmitter

import android.Manifest
import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.content.pm.ApplicationInfo
import android.content.res.Configuration
import android.content.pm.PackageManager
import android.hardware.camera2.CameraManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.util.Log
import android.view.Surface
import android.view.SurfaceHolder
import android.view.View
import android.view.WindowManager
import android.widget.Toast
import android.window.OnBackInvokedDispatcher
import com.camtransmitter.camera.CameraSelection
import com.camtransmitter.databinding.ActivityMainBinding
import com.camtransmitter.diag.CoverDisplayProbe
import com.camtransmitter.diag.HdrProbe
import com.camtransmitter.matting.MattingEngine
import com.camtransmitter.pipeline.StreamPipeline
import com.camtransmitter.record.MediaStoreVideoStore
import com.camtransmitter.record.RecordingStatus
import com.camtransmitter.settings.CameraCapabilities
import com.camtransmitter.settings.MattingBackend
import com.camtransmitter.settings.StreamSettings
import com.camtransmitter.settings.UiPrefs
import com.camtransmitter.ui.SettingsDialogController

/**
 * 界面壳：预览比例、权限、开始/停止、状态栏、设置面板。
 *
 * 真正的采集流水线和设置真相源全在 [StreamPipeline] 里 —— 这里只做两件事：
 * 把用户操作翻译成 `pipeline.start/stop/apply`，把流水线广播的状态渲染出来。
 *
 * **界面从不乐观更新**：点了什么不直接改本地状态，等 `onState` 回灌。
 * 这样「设置被设备钳制了」「PC 那边改了」这两种情况不需要任何额外代码就自动正确。
 *
 * 验证方式（PC 上）：
 *   tools/dev/ffplay-tunnel.sh                    # 默认走 USB 隧道
 *   tools/dev/ffplay-tunnel.sh --wifi 192.168.1.64
 *
 * ⚠️ 隧道方向是 `adb forward tcp:27183 tcp:27183`（PC 监听 → 手机），**不是 reverse**。
 * 用 reverse 会让 adbd 先占住手机上的 27183，App 去 bind 就 EADDRINUSE 启动失败。
 */
class MainActivity : Activity(), SurfaceHolder.Callback {

    companion object {
        private const val TAG = "MainActivity"
        private const val REQ_CAMERA = 100
        private const val REQ_PICK_BACKGROUND = SettingsDialogController.REQ_PICK_BACKGROUND

        /**
         * 诊断探针的命令行入口（**仅 debug 包**）：
         *
         * ```
         * adb shell am start -n com.camtransmitter/.MainActivity --ez coverProbe true
         * adb shell am start -n com.camtransmitter/.MainActivity --ez coverProbe true \
         *     --ei coverProbeDelayMs 25000      # 先等 25 秒再枚举，够把手机合上
         * ```
         *
         * 为什么手动的「长按设置」不够用：**MIUI 会把 adb 的输入注入一起禁掉**
         * （`SecurityException: ... requires the INJECT_EVENTS permission`，
         * 对应开发者选项里那个「USB调试（安全设置）」开关，而它在没插卡的机器上根本打不开）。
         * 那台机器上 `adb shell input` 全线不可用，手动路径连第一步都点不动。
         */
        private const val EXTRA_COVER_PROBE = "coverProbe"
        private const val EXTRA_COVER_PROBE_DELAY = "coverProbeDelayMs"

        /**
         * 调试入口：界面起来后自动按一次「开始」（**仅 debug 包**）：
         *
         * ```
         * adb shell am start -n com.camtransmitter/.MainActivity --ez start true
         * ```
         *
         * 和上面同一个原因：这台机器上 `adb shell input tap` 被禁掉，
         * 而 RTMP 的端到端验证又必须让流水线真的跑起来。等到预览面就绪才兑现，
         * 因为 `startPipeline` 需要的正是那个面。
         */
        private const val EXTRA_START = "start"

        /**
         * 调试入口：开机就打开「保存视频」，以及到点自动关掉（**仅 debug 包**）。
         *
         * ```
         * adb shell am start -n com.camtransmitter/.MainActivity \
         *     --ez start true --ez saveVideo true --ei saveVideoStopMs 20000
         * ```
         *
         * 原因同上：这台机器 `adb shell input tap` 被禁，录制链路的端到端验证
         * （开→录→关→收尾）只能靠 intent 驱动。
         */
        private const val EXTRA_SAVE_VIDEO = "saveVideo"
        private const val EXTRA_SAVE_VIDEO_STOP_MS = "saveVideoStopMs"
    }

    private lateinit var binding: ActivityMainBinding
    private lateinit var pipeline: StreamPipeline
    private lateinit var settingsDialog: SettingsDialogController

    /**
     * 纯本机界面状态（现在只有「预览是不是被遮着」）。
     *
     * 和 [StreamSettings] 是两回事：那个是协议模型，要序列化发给 PC；这个只有这台手机
     * 知道。分开存（[UiPrefs] 有自己的一份 SharedPreferences），「动这个开关会不会
     * 影响推流」才有个一眼看得清的答案。
     */
    private lateinit var uiPrefs: UiPrefs

    /** 预览面是不是被遮盖层盖着。见 [applyPreviewHidden]。 */
    private var previewHidden = false

    /**
     * 当前**真实生效**的设置。null = 没在跑。
     *
     * 注意这可能是协商/钳制后的值，和我们请求的不一样 —— 界面显示的以它为准。
     */
    private var activeSettings: StreamSettings? = null

    /**
     * 用户意图。**没在跑的时候也有值** —— 面板的初值、以及空闲时改动设置都靠它。
     *
     * 和 [activeSettings] 的分工是流水线那边定下的：跑起来之后两者实际同值
     * （每次生效都会把 `desired` 一并对齐），差别只在空闲时 [activeSettings] 为 null。
     */
    private var desiredSettings: StreamSettings? = null

    private var caps: CameraCapabilities? = null

    /**
     * 最近一次错误。**故意不清在停止路径里**：出错后我们会顺手把流水线收掉，
     * 如果停止时把错误清了，用户就只看到一句「未启动」，真正的失败原因一闪而过。
     * 只有下一次成功启动才清空。
     */
    private var lastError: String? = null

    /** 当前连着的 PC（"ip:port"），null 表示没有客户端。 */
    private var clientLabel: String? = null

    /** RTMP 那一行的状态。由 [StreamPipeline.Listener.onRtmpChanged] 回灌，界面只渲染。 */
    private var rtmpUrl: String? = null
    private var rtmpHint: String? = null
    private var rtmpViewers = 0

    /** OBS 低延迟出口（裸 FLV over TCP）那一行，和 RTMP 分开显示。 */
    private var obsUrl: String? = null
    private var obsHint: String? = null
    private var obsViewers = 0

    /** 「保存视频到相册」的用户意图。和 [UiPrefs.saveVideo] 同步，界面按它渲染。 */
    private var saveVideo = false

    /** 录制现状。[StreamPipeline.Listener.onRecordingChanged] 回灌，界面只渲染。 */
    private var recordStatus: RecordingStatus? = null

    /**
     * 交给相机当预览输出的那个 `Surface` —— 就是 `SurfaceView` 自己的面。
     *
     * 只在 [surfaceCreated] 到 [surfaceDestroyed] 之间非 null。
     *
     * ⚠️ **这个 `Surface` 不归我们释放**（`holder.getSurface()` 归框架管），
     * 所以销毁回调里没有 `release()` —— 见 [surfaceDestroyed]。
     */
    private var previewSurface: Surface? = null

    /** 启动请求已发出、还没等到状态广播。用来挡住重复点击。 */
    private var starting = false

    /** 命令行要求自动开始；等预览面就绪再兑现（见 [surfaceCreated]）。 */
    private var autoStartRequested = false

    /**
     * HDR 探针正在跑（见 [runHdrProbe]）。
     *
     * 探针要**独占相机**，所以这期间必须挡住启动，否则两边抢同一个 `CameraDevice`，
     * 结果多半是探针那边 `onConfigureFailed`，看起来像「HDR 不支持」—— 一次假阴性。
     */
    private var probing = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        // 诊断入口：不碰相机，直接跑一帧假数据，把真正起来的推理后端打到 logcat。
        // `adb shell am start -n com.camtransmitter/.MainActivity --ez probeMatting true`
        val debuggable = applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE != 0
        if (debuggable && intent?.getBooleanExtra("probeMatting", false) == true) {
            probeMattingBackend()
        }

        // 推流时别让屏幕熄灭——灭屏可能连带影响相机行为
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        // 必须在界面第一次 layout 之前定下预览比例，理由见该方法自己的注释
        applyPreviewAspectFromDevice()

        pipeline = StreamPipeline(this, object : StreamPipeline.Listener {
            override fun onState(
                running: StreamSettings?,
                settings: StreamSettings,
                capabilities: CameraCapabilities?,
            ) {
                starting = false
                activeSettings = running
                desiredSettings = settings
                caps = capabilities
                if (running != null) lastError = null
                // 预览比例跟着设置走，不跟着运行状态走 —— 空闲时先把 4:3 挑好，
                // 预览框当场就变成 4:3，一按开始就是那个形状。
                applyPreviewAspect(settings.width, settings.height)
                renderStatus()
                // 回灌给面板：用户拖了滑块之后，显示的是设备真正接受的值
                if (capabilities != null) {
                    settingsDialog.update(settings, capabilities)
                }
            }

            override fun onClientChanged(label: String?) {
                clientLabel = label
                renderStatus()
            }

            override fun onRtmpChanged(viewers: Int, url: String?, hint: String?) {
                rtmpViewers = viewers
                rtmpUrl = url
                rtmpHint = hint
                renderStatus()
            }

            override fun onObsChanged(viewers: Int, url: String?, hint: String?) {
                obsViewers = viewers
                obsUrl = url
                obsHint = hint
                renderStatus()
            }

            override fun onRecordingChanged(status: RecordingStatus) {
                recordStatus = status
                // 录制自己因为磁盘/相册问题停了：把开关一起归零，别让按钮显示成「还在录」。
                // **只是录制停了** —— 推流和 RTMP 一点没受影响，所以这里不碰开始/停止按钮。
                if (status.error != null && saveVideo) {
                    saveVideo = false
                    uiPrefs.saveVideo = false
                    pipeline.setSaveVideo(false)
                }
                renderStatus()
            }

            override fun onError(message: String) {
                starting = false
                lastError = message
                renderStatus()
                // 不用在这里停 —— StreamPipeline 保证出错后一定会自己停干净
            }
        })

        uiPrefs = UiPrefs(this)

        // API 24–28 没有分区存储，写相册那条路不存在。把开关强制归零并写回，
        // 免得用户看到「开着」而每次推流其实什么都没存。
        saveVideo = uiPrefs.saveVideo && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q
        uiPrefs.saveVideo = saveVideo
        pipeline.setSaveVideo(saveVideo)
        pipeline.setDisplayRotation(currentDisplayRotation())
        // 上次进程被杀留下的 pending 行：相册里看不见，但一直占着磁盘
        MediaStoreVideoStore.cleanupStalePendingOnce(applicationContext)

        settingsDialog = SettingsDialogController(
            activity = this,
            pageRoot = binding.settingsPage,
            // 「预览被藏着的时候，设置就该是全屏页」——两个界面状态绑在一起，不各问各的：
            // 没有画面要在旁边看了，浮动面板占的那一小块就没意义。
            useFullscreen = { previewHidden },
            uiPrefs = uiPrefs,
            // 推理硬件 / 纯色 / 背景图不进 StreamSettings，走这条单独的通知推给合成器
            onLocalMattingChanged = { pipeline.refreshMattingConfig() },
            onApply = { newSettings ->
                // 比例**先于**重建定下来。相机是在 createCaptureSession 时按当时预览面的大小
                // 挑输出尺寸的，晚一步就会整个会话都用旧比例采、被新比例的预览面拉伸。
                // 布局跑完约 16ms，而重建要 200–500ms，赶得上。
                applyPreviewAspect(newSettings.width, newSettings.height)
                pipeline.apply(newSettings)
            },
        )

        binding.preview.holder.addCallback(this)
        binding.toggle.setOnClickListener {
            if (activeSettings != null || starting) pipeline.stop() else ensurePermissionThenStart()
        }
        binding.settings.setOnClickListener { openSettings() }
        binding.previewToggle.setOnClickListener { applyPreviewHidden(!previewHidden) }
        binding.saveVideoToggle.setOnClickListener { setSaveVideoEnabled(!saveVideo) }
        // 全屏页不是对话框，没有自带的关闭按钮（面板模式下那个是 AlertDialog 的）
        binding.settingsPageClose.setOnClickListener { settingsDialog.dismiss() }
        // 开局就恢复上次的显隐状态，界面第一次 layout 前定下来，不闪一下
        applyPreviewHidden(uiPrefs.previewHidden)

        // 返回键：全屏设置页开着的时候收页面，别退出 App —— onDestroy 里会 stop，
        // 用户按返回多半只是想收起这一页，结果把推流按没了。
        // **两条路都挂**：预测性返回（API 33+，targetSdk 35+ 默认启用）走
        // OnBackInvokedCallback，老版本才走 onBackPressed；只挂一个在另一半设备上失效。
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            onBackInvokedDispatcher.registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_DEFAULT,
            ) { if (!closeSettingsPage()) finish() }
        }

        // 长按「设置」= 诊断菜单。**只在 debug 包里挂**：里面全是一次性诊断代码
        // （见 [HdrProbe] / [CoverDisplayProbe] 的类注释），不该出现在用户手上。
        // 两个探针都要独占相机，所以只能在空闲时跑。
        if (isDebuggable()) {
            binding.settings.setOnLongClickListener {
                when {
                    activeSettings != null || starting -> toast(getString(R.string.probe_need_idle))
                    else -> showDiagMenu()
                }
                true
            }
        }

        renderStatus()
        // 读一次设备能力，让设置面板**空闲时也能打开**（见 StreamPipeline.prepare 的注释）
        pipeline.prepare()

        // 命令行触发探针。等第一趟 layout 跑完再跑 —— 探针要拿主屏预览面做对照，
        // onCreate 里那个面还不存在（`isValid` 为 false，会退化成不带对照跑，结论照样成立，
        // 但能带上就带上）。
        if (isDebuggable() && intent.getBooleanExtra(EXTRA_START, false)) {
            autoStartRequested = true
        }

        // 调试驱动录制：「开」在流水线起来之前就落位（startLocked 会照它建录制器），
        // 「到点关」走和按钮完全一样的路径，验证的是同一条收尾逻辑。
        if (isDebuggable() && intent.getBooleanExtra(EXTRA_SAVE_VIDEO, false)) {
            setSaveVideoEnabled(true)
        }
        if (isDebuggable()) {
            val stopMs = intent.getIntExtra(EXTRA_SAVE_VIDEO_STOP_MS, 0)
            if (stopMs > 0) {
                binding.root.postDelayed({ setSaveVideoEnabled(false) }, stopMs.toLong())
            }
        }

        if (isDebuggable() && intent.getBooleanExtra(EXTRA_COVER_PROBE, false)) {
            val delay = intent.getIntExtra(EXTRA_COVER_PROBE_DELAY, 0).toLong()
            binding.root.post {
                if (probing) toast(getString(R.string.probe_running)) else runCoverProbe(delay)
            }
        }
    }

    override fun onDestroy() {
        settingsDialog.dismiss()
        // 同步停：只是 post 出去就不管了的话，进程可能先一步走掉，
        // 相机设备不会被释放，下次启动直接 ERROR_CAMERA_IN_USE
        pipeline.stop()
        super.onDestroy()
    }

    override fun onResume() {
        super.onResume()
        // 录制方向只在开段时用，到下一次推流前刷新一次就够了
        pipeline.setDisplayRotation(currentDisplayRotation())
    }

    /**
     * 转屏**不会重建 Activity**（清单里接了 `orientation|screenSize`），所以方向要自己补。
     * post 一帧再读：`onConfigurationChanged` 执行时 `Display` 的 rotation 可能还没更新。
     */
    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        binding.root.post { pipeline.setDisplayRotation(currentDisplayRotation()) }
    }

    // ---- SurfaceHolder.Callback ----

    // 这几个回调**必须留日志**：预览面在尺寸变化时到底走哪条路
    // （只 surfaceChanged / 销毁重建 / 什么都不调）随 API 和实现而变，
    // 而且直接决定重建逻辑写不写得对。出问题时首先看的就是这几行。

    override fun surfaceCreated(holder: SurfaceHolder) {
        previewSurface = holder.surface
        // 这个外接矩形就是相机挑预览输出尺寸的依据（相机是在 `createCaptureSession` 那一刻
        // 按预览面的尺寸挑的），所以它必须等于 `PreviewLayout` 按采集比例算出来的那个框 ——
        // 对不上就是采错尺寸了。
        Log.i(TAG, "surfaceCreated frame=${holder.surfaceFrame} surface=${idOf(holder.surface)}")

        // 命令行 --ez start true：面一就绪就兑现。延后到下一轮消息队列，
        // 让 surfaceCreated 的其余收尾（SurfaceView 那边）先跑完。
        if (autoStartRequested) {
            autoStartRequested = false
            binding.root.post { ensurePermissionThenStart() }
        }
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        Log.i(TAG, "surfaceChanged ${width}x$height fmt=$format frame=${holder.surfaceFrame}")
    }

    /**
     * 预览面要没了。
     *
     * `stop()` 必须是同步的（[StreamPipeline.stop] 是同步的）：先停流水线，相机会话
     * 才会放手这个 `Surface`，然后才轮到我们把它从字段里摘掉。反过来先摘的话，
     * 相机会话手上会留着一个已经没有生产者的目标。
     *
     * ⚠️ **这里没有 `release()`，是对的。** 这个 `Surface` 是 `SurfaceView` 自己的
     * （`holder.getSurface()`），生命周期归框架管，我们只是拿来交给相机用；
     * 自己 release 会把 SurfaceView 的面弄坏。
     */
    override fun surfaceDestroyed(holder: SurfaceHolder) {
        Log.i(TAG, "surfaceDestroyed running=${activeSettings != null}")
        // 预览面没了，相机会话里的目标是非法的，必须先停
        if (activeSettings != null || starting) pipeline.stop()
        previewSurface = null
    }

    private fun idOf(surface: Surface): String =
        Integer.toHexString(System.identityHashCode(surface))

    // ---- 权限 ----

    private fun ensurePermissionThenStart() {
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(Manifest.permission.CAMERA), REQ_CAMERA)
            return
        }
        startPipeline()
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<out String>,
        grantResults: IntArray,
    ) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode != REQ_CAMERA) return

        if (grantResults.firstOrNull() == PackageManager.PERMISSION_GRANTED) {
            startPipeline()
        } else {
            lastError = "被拒绝了相机权限，没画面可用"
            renderStatus()
        }
    }

    /**
     * 背景图片选择结果。只转交给设置面板 —— 这里不碰 [StreamSettings]，
     * 「切到 image 模式」那一步在面板里和别的设置走同一条 `onApply`。
     */
    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != REQ_PICK_BACKGROUND) return
        val uri: Uri? = if (resultCode == RESULT_OK) data?.data else null
        settingsDialog.onBackgroundImageResult(uri)
    }

    /**
     * 抠像后端探针：只建引擎、跑一帧 256×144 的假数据，然后关掉。
     *
     * 它不碰相机、不碰 GLES，所以锁屏/没有预览面也能跑 —— 用来区分
     * 「NPU 真的起来了」和「其实落到了 GPU/CPU」。
     */
    private fun probeMattingBackend() {
        Thread {
            val t0 = System.nanoTime()
            val engine = try {
                MattingEngine.create(this, MattingBackend.AUTO)
            } catch (e: Throwable) {
                Log.e("MattingProbe", "create failed: ${e.javaClass.simpleName}: ${e.message}", e)
                null
            }
            if (engine == null) {
                Log.e("MattingProbe", "engine=null，所有后端都不可用")
                return@Thread
            }
            try {
                val rgba = ByteArray(MattingEngine.MASK_W * MattingEngine.MASK_H * 4)
                val mask = engine.infer(rgba, 0f)
                val firstMs = (System.nanoTime() - t0) / 1_000_000.0

                // 第一帧含 QNN 的 JIT 编译/上下文上传，必须单独看稳态。
                val n = 20
                val sw = System.nanoTime()
                repeat(n) { engine.infer(rgba, 0f) }
                val avgMs = (System.nanoTime() - sw) / 1_000_000.0 / n
                Log.i(
                    "MattingProbe",
                    "backend=${engine.backendLabel} first=${"%.1f".format(firstMs)}ms " +
                        "avg=${"%.1f".format(avgMs)}ms mask=${mask.size}",
                )
            } catch (e: Throwable) {
                Log.e("MattingProbe", "infer failed: ${e.javaClass.simpleName}: ${e.message}", e)
            } finally {
                engine.close()
            }
        }.start()
    }

    // ---- 预览比例 ----

    /**
     * 把预览比例设成采集宽高比。**[PreviewLayout] 自己会挡掉同值调用**（`setAspectRatio`
     * 里比过 `aspectW/aspectH` 了），所以重复调不会引起多余的 `requestLayout`。
     *
     * 两个调用点，各有各的理由：
     * - **用户改分辨率时，抢在 `pipeline.apply` 之前。** 相机是在 `createCaptureSession`
     *   那一刻按预览面的当前尺寸挑输出尺寸的；晚一步整个会话都会用旧比例采集，
     *   再被新比例的预览面拉伸 —— 那就回到了最初要修的那个 bug。
     *   实测（1920×1080 → 1440×1080）：`requestLayout` 的下一帧在重建启动后 8ms 落地，
     *   而 `createCaptureSession` 在 146ms 处才发生，余量约 6 倍。余量来自第 1 步
     *   `camera.stop()` 本身就要 ~100ms（关相机会话是 binder 往返，快不了）。
     * - **`onState` 回灌时，用真实生效值。** 上面那次是**请求值**，被协商改掉的话
     *   （比如设备没有 4:3，退回了 16:9）要在这里纠正回来。
     */
    private fun applyPreviewAspect(width: Int, height: Int) {
        binding.previewBox.setAspectRatio(width, height)
    }

    /**
     * 在界面第一次 layout 之前，把预览比例设成采集的宽高比。
     *
     * 时机是关键：预览面**出生时**就该是对的比例。如果等流水线跑起来之后再改，
     * `PreviewLayout` 会 requestLayout → 预览面尺寸变 → 走 [surfaceChanged]
     * （重则面被销毁重建），撞上 [surfaceDestroyed] 里的 `pipeline.stop()`，
     * 刚起来的流水线会被自己停掉。而且改尺寸还会连带改 Surface 的缓冲区大小，
     * 也就是改相机采的尺寸 —— 那就不只是显示问题了。
     *
     * 只是预览比例而已，拿不到设备信息就退化成铺满，不该影响能不能启动。
     */
    private fun applyPreviewAspectFromDevice() {
        try {
            val manager = getSystemService(Context.CAMERA_SERVICE) as CameraManager
            val picked = CameraSelection.pickDefault(manager) ?: return
            applyPreviewAspect(picked.size.width, picked.size.height)
        } catch (e: Exception) {
            Log.w(TAG, "预先确定预览比例失败，预览将铺满屏幕：${e.message}")
        }
    }

    // ---- 流水线 ----

    private fun startPipeline() {
        if (activeSettings != null || starting) return
        if (probing) {
            toast(getString(R.string.probe_running))
            return
        }
        // 预览面从字段现取，不看缓存标志位：面的有效性只有 `isValid` 说了算，
        // 多存一份布尔值就是多一个会不同步的真相源。
        val surface = previewSurface?.takeIf { it.isValid }
        if (surface == null) {
            toast("预览面还没就绪，等一下再点")
            return
        }
        starting = true
        renderStatus()
        pipeline.start(surface)
    }

    private fun openSettings() {
        val settings = desiredSettings
        val capabilities = caps
        if (settings == null || capabilities == null) {
            toast(getString(R.string.settings_unavailable))
            return
        }
        settingsDialog.show(settings, capabilities)
    }

    // ---- 状态栏 ----

    private fun renderStatus() {
        val s = activeSettings
        val text = when {
            // 错误优先于一切状态，而且会一直留着直到下次成功启动
            lastError != null -> getString(R.string.status_error, lastError)

            probing -> getString(R.string.probe_status)

            starting -> getString(R.string.status_starting)

            s == null -> getString(R.string.status_idle, StreamPipeline.PORT)

            clientLabel == null ->
                getString(R.string.status_waiting, "0.0.0.0", StreamPipeline.PORT)

            else -> getString(R.string.status_streaming, s.width, s.height, s.fps, clientLabel)
        }
        binding.status.text = text

        // RTMP 单独一行。三类提示优先于地址：端口被占、HDR 暂停、没有局域网地址 ——
        // 那时候地址要么不存在，要么存在但连不上，只显示 URL 会误导用户。
        val rtmpText = when {
            rtmpHint != null -> getString(R.string.status_rtmp_hint, rtmpHint)
            s != null && rtmpUrl != null ->
                getString(R.string.status_rtmp_listening, rtmpUrl ?: "", rtmpViewers)
            s == null -> getString(R.string.status_rtmp_idle, StreamPipeline.RTMP_PORT)
            else -> getString(R.string.status_rtmp_off)
        }
        val obsText = when {
            obsHint != null -> getString(R.string.status_obs_hint, obsHint)
            s != null && obsUrl != null ->
                getString(R.string.status_obs_listening, obsUrl ?: "", obsViewers)
            s == null -> getString(R.string.status_obs_idle, StreamPipeline.OBS_FLV_PORT)
            else -> getString(R.string.status_obs_off)
        }
        binding.rtmpStatus.text = "$rtmpText\n$obsText"

        val running = s != null || starting
        binding.toggle.text =
            getString(if (running) R.string.action_stop else R.string.action_start)
        // 空闲时也要能进设置：这份参数会在 start 时被用上，不是「没在跑就没得调」。
        // 探针跑的时候要禁掉 —— 它独占相机，这时开面板改动只会被 apply 到一条没在跑的流水线上，
        // 用户以为生效了，其实要等下次启动。
        binding.settings.isEnabled = !probing && desiredSettings != null && caps != null
        binding.toggle.isEnabled = !probing
        // 文案说的是**按下去会发生什么**，和旁边那个开始/停止同一套写法
        binding.previewToggle.text = getString(
            if (previewHidden) R.string.action_show_preview else R.string.action_hide_preview
        )

        // 录制。单独一行，理由和 RTMP 那行一样：三路出口的状态互不覆盖。
        val unsupported = Build.VERSION.SDK_INT < Build.VERSION_CODES.Q
        binding.saveVideoToggle.isEnabled = !unsupported && !probing
        binding.saveVideoToggle.text = getString(
            if (saveVideo) R.string.action_stop_saving else R.string.action_save_video
        )

        val rs = recordStatus
        val recordText = when {
            unsupported -> getString(R.string.record_status_unsupported, Build.VERSION.SDK_INT)
            // 录制失败不改变推流状态，所以只放在这一行，绝不写进上面的 status
            rs != null && rs.error != null -> getString(R.string.record_status_error, rs.error)
            saveVideo && s == null -> getString(R.string.record_status_armed)
            saveVideo && rs?.segmentOpen == true ->
                getString(R.string.record_status_recording, rs.fileName ?: "…", rs.segmentsCompleted)
            saveVideo -> getString(R.string.record_status_waiting)
            else -> null
        }
        binding.recordStatus.text = recordText
        binding.recordStatus.visibility = if (recordText == null) View.GONE else View.VISIBLE
    }

    // ---- 预览显隐（OLED 省电）----

    /**
     * 遮住 / 放开预览面。**只动遮盖层。**
     *
     * ⚠️ 绝不能改成「把 `preview_box` 设成 GONE/INVISIBLE」：`SurfaceView` 一不可见
     * 就走 [surfaceDestroyed]，而那里会同步 `pipeline.stop()` —— 于是「隐藏预览」
     * 会把推流一起关掉，而用户要的只是让屏幕黑下来省电。
     * 盖住的话相机会话、编码器、TCP 连接一个都不动，省的是屏幕的电
     * （OLED 上黑像素不发光）。
     *
     * 存进 [UiPrefs]：这是「架着手机长时间推流」时的状态，重启后该保持。
     */
    private fun applyPreviewHidden(hidden: Boolean) {
        previewHidden = hidden
        uiPrefs.previewHidden = hidden
        binding.previewCover.visibility = if (hidden) View.VISIBLE else View.GONE
        renderStatus()
    }

    // ---- 保存视频到相册 ----

    /**
     * 打开/关闭「保存视频到相册」。
     *
     * 和预览显隐同一套写法：这里只改开关本身，真正的开录/收尾由流水线决定，
     * 界面按它回灌的 [RecordingStatus] 渲染。**不做乐观更新** —— 相册那边能不能写
     * 只有流水线跑过才知道。
     */
    private fun setSaveVideoEnabled(enabled: Boolean) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return
        saveVideo = enabled
        uiPrefs.saveVideo = enabled
        pipeline.setSaveVideo(enabled)
        renderStatus()
    }

    /**
     * 当前屏幕旋转。**只用来算相册里那个 MP4 的播放姿态** ——
     * 和 PC 端「画面旋转」是两套设置，那个作用在解码后的 NV12 上，这个只写 MP4 元数据。
     */
    @Suppress("DEPRECATION")
    private fun currentDisplayRotation(): Int {
        val wm = getSystemService(Context.WINDOW_SERVICE) as WindowManager
        return wm.defaultDisplay.rotation
    }

    /**
     * 全屏设置页开着就收掉，返回 true 表示「这次返回键我处理了」。
     *
     * 面板模式下返回键由对话框自己吃（`AlertDialog` 默认 cancelable），所以这里
     * 只可能碰到全屏页 —— 但它也照样问一句 [SettingsDialogController.isShowing]，
     * 免得哪天面板模式变了这里还留在旧假设上。
     */
    private fun closeSettingsPage(): Boolean {
        if (!settingsDialog.isShowing()) return false
        settingsDialog.dismiss()
        return true
    }

    @Suppress("DEPRECATION", "OVERRIDE_DEPRECATION")
    override fun onBackPressed() {
        // 预测性返回没启用的设备走这条（见 onCreate 里的注册）
        if (!closeSettingsPage()) super.onBackPressed()
    }

    // ---- 诊断探针（一次性代码，见 HdrProbe / CoverDisplayProbe 的类注释）----

    private fun isDebuggable(): Boolean =
        (applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE) != 0

    /** 诊断菜单。探针不止一个了，长按直接跑某一个会把别的藏起来。 */
    private fun showDiagMenu() {
        val items = arrayOf(
            getString(R.string.probe_hdr_item),
            getString(R.string.probe_cover_item),
        )
        AlertDialog.Builder(this, R.style.AppDialogTheme)
            .setTitle(R.string.probe_menu_title)
            .setItems(items) { _, which ->
                when (which) {
                    0 -> runHdrProbe()
                    1 -> runCoverProbe()
                }
            }
            .setNegativeButton(R.string.settings_close, null)
            .create()
            .also { it.show() }
    }

    /**
     * 跑一遍 HDR go/no-go 探针，结果用对话框摊开。
     *
     * 结果同时会进 logcat（`HdrProbe` tag）—— 对话框是为了当场看，logcat 是为了留痕，
     * 因为这份结论要写进 README，复制文本比截图可靠。
     */
    private fun runHdrProbe() {
        probing = true
        renderStatus()
        HdrProbe.run(this) { report ->
            probing = false
            report.lines.forEach { Log.i(TAG, "HDR 探针 | $it") }
            Log.i(TAG, "HDR 探针结论：${report.verdict}")
            renderStatus()
            showProbeReport(getString(R.string.probe_title), report.verdict, report.lines)
        }
    }

    /**
     * 跑一遍背屏预览探针（[CoverDisplayProbe]）。
     *
     * 和 HDR 探针不同，**这个探针需要用户肉眼参与**：它会亮 15 秒，用户要在这期间
     * 转头看背屏有没有画面 —— 应用层拿不到「SurfaceView 上显示了什么」的反馈，
     * 相机那侧只能数帧，而「帧在流动但屏上全黑」恰恰是 OEM 拦截最可能的形态。
     *
     * 主屏预览面**只在它有效时**才一起塞进会话，无效就不带 —— 那一路只是对照，不是前提。
     *
     * @param delayMs 先等这么久再枚举显示屏。命令行入口用它来测「合上盖子之后」的状态
     *   （见 [EXTRA_COVER_PROBE_DELAY]）。
     */
    private fun runCoverProbe(delayMs: Long = 0L) {
        val surface = previewSurface?.takeIf { it.isValid }
        probing = true
        renderStatus()
        CoverDisplayProbe.run(this, surface, delayMs) { report ->
            probing = false
            report.lines.forEach { Log.i(TAG, "背屏探针 | $it") }
            Log.i(TAG, "背屏探针结论：${report.verdict}")
            renderStatus()
            showProbeReport(getString(R.string.probe_cover_title), report.verdict, report.lines)
        }
    }

    private fun showProbeReport(title: String, verdict: String, lines: List<String>) {
        AlertDialog.Builder(this, R.style.AppDialogTheme)
            .setTitle(title)
            .setMessage("$verdict\n\n${lines.joinToString("\n")}")
            .setPositiveButton(R.string.settings_close, null)
            .create()
            .also { it.show() }
    }

    private fun toast(message: String) {
        Toast.makeText(this, message, Toast.LENGTH_SHORT).show()
    }
}
