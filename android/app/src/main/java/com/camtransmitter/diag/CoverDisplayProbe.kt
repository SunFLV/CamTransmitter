package com.camtransmitter.diag

import android.app.Presentation
import android.content.Context
import android.graphics.Color
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.TotalCaptureResult
import android.hardware.camera2.params.OutputConfiguration
import android.hardware.camera2.params.SessionConfiguration
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.util.Log
import android.util.Size
import android.util.TypedValue
import android.view.Display
import android.view.Gravity
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.TextView
import com.camtransmitter.camera.CameraSelection
import com.camtransmitter.ui.PreviewLayout
import java.util.concurrent.Executor

/**
 * 背屏（副屏）预览的 go/no-go 探针。
 *
 * ## 要回答的问题
 *
 * 小米 17 Pro 和 MIX Flip 背面都有一块屏（`dumpsys display` 里是 `displayId=1`，
 * 904×572 / density 450 / layerStack 1）。用户想知道**能不能把摄像头画面显示在背屏上**。
 *
 * 应用能看到的接口只有一条：`android.app.Presentation`（一个挂在指定 `Display` 上的
 * Dialog 窗口）。它要求那块屏的 `Display.flags` 里有 `FLAG_PRESENTATION`
 * —— 本机有。**但「平台允许」不等于「OEM 允许」**：HyperOS 完全可以在
 * WindowManagerService 那一层把第三方应用的背屏窗口丢掉，表现是 `show()` 不抛异常、
 * 也什么都不报，就是看不见。这种事在模拟器上永远验不到，只能真机跑一遍。
 *
 * 所以这个探针要连着验三件事，缺一件都不能下结论：
 *
 * 1. **窗口上得去吗** —— `Presentation.show()` 抛不抛，内容视图有没有 `onAttachedToWindow`。
 * 2. **背屏上有没有真的出现一个面** —— `SurfaceView` 的 `surfaceCreated` 有没有来。
 *    窗口建起来但面一直不出现，说明合成器把那块屏上的 buffer 吞了。
 * 3. **相机认不认这个面** —— 把背屏的面和主屏预览面放进**同一个相机会话**。
 *    这一条才是正式链路要的形状：三路输出（预览 + 编码器 + 背屏）挤在一个会话里，
 *    而 Camera2 对输出组合是有上限的，超了直接 `onConfigureFailed`（不给原因）。
 *
 * ## 为什么让用户肉眼看
 *
 * 上面三条全绿，画面也可能是黑的。应用层拿不到「SurfaceView 上显示了什么」的反馈，
 * 相机那侧只能数 `onCaptureCompleted` 有多少帧 —— 帧在流动但屏上没画面，
 * 恰恰是 OEM 拦截最可能的表现。**所以探针亮 15 秒，用户必须转头看一眼背屏**，
 * 报告里给的只是「技术上都通了」。
 *
 * ## 实测结论（2026-10-11，小米 17 Pro / `25098PN5AC` / HyperOS）
 *
 * **禁止。** `show()` 不抛异常，但窗口从来没进 WindowManager。system_server 那侧的日志把话说尽了：
 *
 * ```
 * W WindowManager: Not allow non-system app com.camtransmitter add window type = 2037 on rear display
 * ```
 *
 * 2037 就是 `TYPE_PRESENTATION`。HyperOS 把背屏叫 "rear display"，并且**只让系统应用往上放窗口**。
 * 证据链（三条互相独立，都对得上）：
 *
 * - `onAttachedToWindow` 没回调、`decorView` 恒为 0×0、而 `isShowing` 是 true
 * - `dumpsys window displays` 里没有我们的窗口；display 1 归 `com.xiaomi.subscreencenter`
 *   （背屏中心）独占，它的 `mFocusedApp` / `mObscuringWindow` 都是 `SubScreenLauncher`
 * - `dumpsys SurfaceFlinger --list` 里也没有对应的层
 *
 * **这条路在应用层没有绕法**：拒绝发生在 WindowManagerService，客户端拿不到错误码。
 * 换 MIX Flip 大概率一样（同一个 `com.xiaomi.subscreencenter`），但 MIX Flip 多一条别的路 ——
 * HyperOS 的「外屏应用」白名单能让**整个 app** 跑到外屏上，那是系统设置层面的东西，
 * 不是这个探针能验的。所以这个类留着，换设备时再跑。
 */
object CoverDisplayProbe {

    private const val TAG = "CoverDisplayProbe"

    /** 相机给背屏那一路挑尺寸的目标。设备给不了会协商到最接近的。 */
    private val COVER_SIZE = Size(1280, 720)

    /**
     * 等背屏上的面出现。
     *
     * 真机实测：**要么一两帧内就出现，要么永远不出现**（窗口会被 OEM 丢掉，见 [finishFromFacts]）。
     * 所以这个上限只用来兜底，不用给很长。
     */
    private const val SURFACE_WAIT_MS = 6_000L

    /** 亮着让用户转头去看的时长。 */
    private const val HOLD_MS = 15_000L

    /**
     * 窗口**连 WindowManager 都没进去**时的判词。这是真机实测到的那一种，而且是最阴的一种：
     * `Dialog.show()` 不抛异常、`isShowing` 还是 true，只有 `onAttachedToWindow` 没来、
     * `decorView` 是 0×0。客户端拿不到任何错误码 —— 拒绝发生在 system_server 那边。
     */
    private const val WINDOW_NEVER_ATTACHED_HINT =
        "背屏上没出现预览面：**窗口根本没进 WindowManager**" +
            "（onAttachedToWindow 没回调、decorView 0×0、SurfaceFlinger 里没有对应的层）。\n" +
            "   `show()` 不抛异常但窗口被丢掉，是 OEM 在 WindowManager 那一层拒绝的典型表现。\n" +
            "   验证：`adb logcat -s WindowManager`，HyperOS 会留一行\n" +
            "   `Not allow non-system app <包名> add window type = 2037 on rear display`\n" +
            "   （2037 = TYPE_PRESENTATION）。**这种拒绝没有任何应用层接口能绕过。**"

    /**
     * 窗口进去了、但面没出来时的判词。和上面那种要分开：
     * 窗口在 WindowManager 里是有的，只是合成器不给 buffer —— 原因在别处（面板没点亮等）。
     */
    private const val WINDOW_DROPPED_HINT =
        "窗口挂上去了，但背屏上没出现预览面 —— 合成器没给这块屏上的 SurfaceView 建 buffer。\n" +
            "   窗口本身是进 WindowManager 了的，所以问题不在权限，更像是这块屏没在合成" +
            "（比如面板根本没点亮）。"

    /**
     * 两份显示屏列表里都没有背屏时的判词。**这是一种比 [WINDOW_NEVER_ATTACHED_HINT] 更早、
     * 更彻底的拒绝**，两者必须分开报 —— 混在一起会把「OEM 不让你加窗口」和
     * 「OEM 根本不告诉你那块屏存在」当成同一件事，而它们的修法完全不同。
     */
    private const val COVER_NOT_VISIBLE_HINT =
        "这台设备把背屏对第三方应用**完全隐藏**了：`getDisplays()` 和 " +
            "`getDisplays(DISPLAY_CATEGORY_PRESENTATION)` 两份列表里都只有主屏。\n" +
            "   这和「列表里有、但加窗口被 WindowManager 拒掉」是两回事 —— " +
            "**连目标 Display 对象都拿不到**，Presentation 无从谈起。\n" +
            "   验证系统自己是知道那块屏的：`adb shell dumpsys display | grep displayId` " +
            "能列出它（`FLAG_PRESENTATION` 之类的也都在），只是不告诉应用。"

    data class Report(val verdict: String, val lines: List<String>)

    /**
     * @param mainPreviewSurface 主屏上那个预览面。**可以为 null** ——
     *   给面子做并排对照用，顺便把「两路输出」这个形状一起验了。
     * @param delayMs 先等这么久再枚举显示屏。给「先触发、再把手机合上」留出时间 ——
     *   合盖前后系统报告的显示屏集合**可能不一样**（MIX Flip 展开时应用看不到外屏），
     *   不分开跑就会把两种状态混成一次测量。
     */
    fun run(
        context: Context,
        mainPreviewSurface: Surface?,
        delayMs: Long = 0L,
        onDone: (Report) -> Unit,
    ) {
        Probe(context, mainPreviewSurface, delayMs, onDone).start()
    }

    private class Probe(
        private val context: Context,
        private val mainPreviewSurface: Surface?,
        private val delayMs: Long,
        private val onDone: (Report) -> Unit,
    ) {

        private val main = Handler(Looper.getMainLooper())
        private val lines = mutableListOf<String>()

        /** 幂等闸门。相机回调、定时器、用户的返回键都可能走到 [finish]。 */
        private var finished = false

        private var presentation: Presentation? = null
        private var overlay: TextView? = null

        private var surfaceAppeared = false
        private var surfaceFrame = "（没等到）"
        private var windowAttached = false

        private var thread: HandlerThread? = null
        private var device: CameraDevice? = null
        private var session: CameraCaptureSession? = null
        private var frames = 0L
        private var sessionError: String? = null
        private var cameraError: String? = null

        private var secondsLeft = 0

        fun start() {
            if (delayMs <= 0) {
                begin()
                return
            }
            lines += "（先等 ${delayMs / 1000} 秒再枚举显示屏 —— " +
                "这段时间够把手机合上了，合盖前后系统报的屏可能不一样）"
            main.postDelayed({ if (!finished) begin() }, delayMs)
        }

        private fun begin() {
            val displays = enumerateDisplays()

            val cover = displays
                .filter { it.displayId != Display.DEFAULT_DISPLAY }
                // 有 FLAG_PRESENTATION 的优先 —— 那是「可以当 Presentation 的宿主」的标志
                .maxByOrNull { if (it.flags and Display.FLAG_PRESENTATION != 0) 1 else 0 }

            if (cover == null) {
                fail(COVER_NOT_VISIBLE_HINT)
                return
            }

            lines += ""
            lines += "② 选中：${describe(cover)}"

            if (cover.flags and Display.FLAG_PRESENTATION == 0) {
                lines += "   ⚠ 没有 FLAG_PRESENTATION，Presentation 会被 WindowManager 直接拒掉"
            }
            if (cover.state != Display.STATE_ON) {
                // 面板没点亮的话用户什么也看不见，而那不是我们的失败 ——
                // 不先把这句写进去，一次假阴性会被当成「背屏这条路走不通」。
                lines += "   ⚠ 系统报的 state=${stateName(cover.state)}（不是 ON）：" +
                    "面板可能本来就没点亮，那样看不见**不算窗口上不去**"
            }

            val manager = cameraManager()
            val cameraId = CameraSelection.findDefaultCameraId(manager)
            if (cameraId == null) {
                fail("设备上没有可用摄像头，只验了显示屏枚举。")
                return
            }

            val size = CameraSelection.pickSize(
                manager.getCameraCharacteristics(cameraId),
                COVER_SIZE,
            )
            lines += "   相机 $cameraId 给背屏那一路挑的尺寸：$size"

            if (!showPresentation(cover, size)) return

            // 面没出现也是一条结论，不能等下去 —— 给个上限，到点就收摊。
            // 但**先把窗口自己的状态记下来**：show() 不抛异常只说明那次 binder 调用没报错，
            // 说明不了窗口真的进了 WindowManager。这两件事的表现一模一样（都看不见），
            // 原因却完全不同（一个是窗口没进去，一个是进去了但合成器不画），必须分开。
            main.postDelayed({
                if (!finished && !surfaceAppeared) {
                    lines += "   窗口自身状态：onAttachedToWindow=$windowAttached " +
                        "isShowing=${presentation?.isShowing} " +
                        "decorView=${presentation?.window?.decorView?.let { "${it.width}×${it.height}" }}"
                    fail(if (windowAttached) WINDOW_DROPPED_HINT else WINDOW_NEVER_ATTACHED_HINT)
                }
            }, SURFACE_WAIT_MS)
        }

        // ---- 第一步：窗口 ----

        private fun showPresentation(display: Display, cameraSize: Size): Boolean {
            val p = object : Presentation(
                context,
                display,
                android.R.style.Theme_Material_NoActionBar_Fullscreen,
            ) {
                override fun onCreate(savedInstanceState: Bundle?) {
                    super.onCreate(savedInstanceState)
                    // 默认的对话框主题是**浮动小窗**，在背屏上只有中间一小块，
                    // 验不出「能不能铺满整块屏」。显式铺满，顺便别让背屏自己灭掉。
                    window?.setLayout(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.MATCH_PARENT,
                    )
                    window?.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                }
            }

            val root = FrameLayout(context)

            // 复用主屏那套 letterbox 容器：背屏 904×572（约 1.58:1）和相机任何一档尺寸
            // 都对不上，直接铺满会把画面拉扁。容器只量第一个子 view，所以它必须只装 SurfaceView。
            val box = PreviewLayout(context).apply {
                setAspectRatio(cameraSize.width, cameraSize.height)
            }

            val view = SurfaceView(context)
            view.holder.addCallback(object : SurfaceHolder.Callback {
                override fun surfaceCreated(holder: SurfaceHolder) {
                    if (surfaceAppeared) return
                    surfaceAppeared = true
                    surfaceFrame = "${holder.surfaceFrame.width()}×${holder.surfaceFrame.height()}"
                    Log.i(TAG, "背屏 surfaceCreated $surfaceFrame surface=${idOf(holder.surface)}")
                    openCamera(holder.surface)
                }

                override fun surfaceChanged(
                    holder: SurfaceHolder,
                    format: Int,
                    width: Int,
                    height: Int,
                ) {
                    Log.i(TAG, "背屏 surfaceChanged ${width}×$height fmt=$format")
                }

                override fun surfaceDestroyed(holder: SurfaceHolder) {
                    Log.i(TAG, "背屏 surfaceDestroyed surface=${idOf(holder.surface)}")
                }
            })

            box.addView(
                view,
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    Gravity.CENTER,
                ),
            )
            root.addView(
                box,
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT,
                ),
            )

            overlay = TextView(context).apply {
                setTextColor(Color.WHITE)
                setBackgroundColor(0xB0000000.toInt())
                setPadding(dp(12), dp(8), dp(12), dp(8))
                setTextSize(TypedValue.COMPLEX_UNIT_SP, 16f)
                text = "背屏探针：正在建立相机会话…"
            }
            root.addView(
                overlay,
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    Gravity.TOP,
                ),
            )

            root.addOnAttachStateChangeListener(object : View.OnAttachStateChangeListener {
                override fun onViewAttachedToWindow(v: View) {
                    windowAttached = true
                    Log.i(TAG, "背屏窗口已挂上 WindowManager")
                }

                override fun onViewDetachedFromWindow(v: View) = Unit
            })

            p.setContentView(root)
            presentation = p

            return try {
                p.show()
                lines += "   show() 没抛异常，窗口已提交给 WindowManager"
                true
            } catch (e: Exception) {
                lines += "   ✗ show() 抛了 ${e.javaClass.simpleName}：${e.message}"
                presentation = null
                fail("WindowManager 拒绝了背屏上的窗口 —— 这条路在这台设备上走不通。")
                false
            }
        }

        // ---- 第二步：相机 ----

        private fun openCamera(coverSurface: Surface) {
            val manager = cameraManager()
            val cameraId = CameraSelection.findDefaultCameraId(manager)
            if (cameraId == null) {
                fail("设备上没有可用摄像头。")
                return
            }

            val ht = HandlerThread("cover-probe").apply { start() }
            thread = ht
            val h = Handler(ht.looper)

            try {
                manager.openCamera(cameraId, object : CameraDevice.StateCallback() {
                    override fun onOpened(d: CameraDevice) {
                        if (finished) {
                            d.close()
                            return
                        }
                        device = d
                        createSession(d, coverSurface, h)
                    }

                    override fun onDisconnected(d: CameraDevice) {
                        d.close()
                        if (finished) return
                        cameraError = "相机被断开（多半被别的应用抢走了）"
                        finishFromFacts()
                    }

                    override fun onError(d: CameraDevice, error: Int) {
                        d.close()
                        if (finished) return
                        cameraError = "打开相机失败，错误码 $error"
                        finishFromFacts()
                    }
                }, h)
            } catch (e: Exception) {
                fail("打开相机抛异常：${e.message}")
            }
        }

        private fun createSession(d: CameraDevice, coverSurface: Surface, h: Handler) {
            // 主屏那一路可能压根没就绪（比如用户按了 home 又回来），缺了不影响结论，
            // 所以是「有就加」而不是前置条件。
            val mainSurface = mainPreviewSurface?.takeIf { it.isValid }

            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P) {
                fail("API ${Build.VERSION.SDK_INT} < 28，这个探针只走 SessionConfiguration 这条路。")
                return
            }

            val executor = Executor { command -> h.post(command) }
            val callback = object : CameraCaptureSession.StateCallback() {
                override fun onConfigured(s: CameraCaptureSession) {
                    if (finished) return
                    session = s
                    val targets = mutableListOf(coverSurface)
                    mainSurface?.let { targets += it }
                    s.setRepeatingRequest(buildRequest(d, targets), countingCallback(), h)
                    lines += "   相机会话已建立（${targets.size} 路输出：" +
                        targets.joinToString(" + ") { if (it === coverSurface) "背屏" else "主屏预览" } +
                        "）"
                    hold()
                }

                override fun onConfigureFailed(s: CameraCaptureSession) {
                    if (finished) return
                    sessionError = "相机会话拒绝了这个输出组合"
                    finishFromFacts()
                }
            }

            val outputs = mutableListOf(OutputConfiguration(coverSurface))
            mainSurface?.let { outputs += OutputConfiguration(it) }

            try {
                d.createCaptureSession(
                    SessionConfiguration(
                        SessionConfiguration.SESSION_REGULAR,
                        outputs,
                        executor,
                        callback,
                    )
                )
            } catch (e: Exception) {
                sessionError = "createCaptureSession 抛异常：${e.message}"
                finishFromFacts()
            }
        }

        private fun buildRequest(d: CameraDevice, targets: List<Surface>): CaptureRequest {
            val ch = cameraManager().getCameraCharacteristics(d.id)
            return d.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW).apply {
                targets.forEach { addTarget(it) }
                set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO)
                set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO)
                // 固定帧率区间，别让 AE 在暗光下自己掉帧 —— 和正式链路一致
                set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, CameraSelection.pickFpsRange(ch, 30))
            }.build()
        }

        /**
         * 数帧的回调。**这是间接证据，不能单独下结论**：
         * 帧在流动只说明相机往那个面送了数据，说明不了合成器把它显示出来了。
         */
        private fun countingCallback() = object : CameraCaptureSession.CaptureCallback() {
            override fun onCaptureCompleted(
                session: CameraCaptureSession,
                request: CaptureRequest,
                result: TotalCaptureResult,
            ) {
                frames++
            }
        }

        private fun hold() {
            secondsLeft = (HOLD_MS / 1000).toInt()
            main.post(ticker)
            main.postDelayed({ if (!finished) finishFromFacts() }, HOLD_MS)
        }

        /** 每秒改一次文字。**它同时是个活性信号**：数字在动就说明这块屏还在刷新。 */
        private val ticker = object : Runnable {
            override fun run() {
                if (finished) return
                overlay?.text = "背屏预览测试 · 还有 $secondsLeft 秒\n画面来自后置摄像头"
                secondsLeft = (secondsLeft - 1).coerceAtLeast(0)
                main.postDelayed(this, 1000)
            }
        }

        // ---- 收尾与判读 ----

        private fun finishFromFacts() {
            val problems = buildList {
                if (!windowAttached) add("背屏上没挂上窗口")
                if (!surfaceAppeared) add("背屏上没出现预览面")
                sessionError?.let { add(it) }
                cameraError?.let { add(it) }
                if (sessionError == null && cameraError == null && frames == 0L) {
                    add("相机会话建起来了但一帧都没送出来")
                }
            }

            lines += ""
            lines += "③ 观测："
            lines += "   窗口挂载：${if (windowAttached) "是" else "否"}"
            lines += "   预览面：${if (surfaceAppeared) "出现，$surfaceFrame" else "没出现"}"
            lines += "   相机帧数：$frames"

            finish(
                if (problems.isEmpty()) {
                    "**技术上都通了** —— 背屏上挂上了自己的窗口，出现了一个 $surfaceFrame 的面，" +
                        "相机会话接受了多路输出，${HOLD_MS / 1000} 秒里送出了 $frames 帧。" +
                        "**但必须背屏上肉眼看到画面才算数** —— 没看见的话，" +
                        "就是 OEM 在合成那一层把内容吞了（技术上全绿、屏上全黑，正是这种拦截的形态）。"
                } else {
                    "**走不通** —— ${problems.joinToString("；")}"
                }
            )
        }

        private fun fail(message: String) {
            if (finished) return
            lines += ""
            lines += "✗ $message"
            finish(message)
        }

        private fun finish(verdict: String) {
            if (finished) return
            finished = true

            main.removeCallbacksAndMessages(null)
            try {
                session?.close()
            } catch (e: Exception) {
                Log.w(TAG, "关闭会话异常：${e.message}")
            }
            try {
                device?.close()
            } catch (e: Exception) {
                Log.w(TAG, "关闭相机异常：${e.message}")
            }
            try {
                presentation?.dismiss()
            } catch (e: Exception) {
                Log.w(TAG, "关掉背屏窗口异常：${e.message}")
            }
            presentation = null
            session = null
            device = null
            thread?.quitSafely()
            thread = null

            lines += ""
            lines += "（探针已收工：相机关了、背屏窗口也关了）"
            onDone(Report(verdict, lines.toList()))
        }

        // ---- 小工具 ----

        /**
         * 把两种枚举口径都打出来，返回并集。
         *
         * **为什么要两份**：`getDisplays()`（无分类）和
         * `getDisplays(DISPLAY_CATEGORY_PRESENTATION)` 走的是**不同的过滤条件**，
         * 而背屏恰好是那种「没在用的时候会被过滤掉」的屏。只问一种口径，
         * 遇到「一份有、一份没有」时就说不出是**系统藏了**还是**我们自己问错了**。
         * 两份都摆出来，结论才站得住。
         */
        private fun enumerateDisplays(): List<Display> {
            val dm = displayManager()
            val plain = dm.getDisplays()
            val presentation = dm.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION)

            lines += "① 显示屏枚举："
            lines += "   getDisplays()              → ${plain.size} 个"
            plain.forEach { lines += "     · ${describe(it)}" }
            lines += "   getDisplays(PRESENTATION)  → ${presentation.size} 个"
            presentation.forEach { lines += "     · ${describe(it)}" }

            val onlyInPresentation =
                presentation.filter { p -> plain.none { it.displayId == p.displayId } }
            if (onlyInPresentation.isNotEmpty()) {
                lines += "   ↑ 有 ${onlyInPresentation.size} 个只在 PRESENTATION 分类里出现，"
                lines += "     说明默认列表把它们过滤掉了 —— 拿它们当 Presentation 的宿主是合法的"
            }

            return (plain + presentation).distinctBy { it.displayId }
        }

        private fun displayManager() =
            context.getSystemService(Context.DISPLAY_SERVICE) as DisplayManager

        private fun cameraManager() =
            context.getSystemService(Context.CAMERA_SERVICE) as CameraManager

        private fun dp(value: Int): Int =
            (value * context.resources.displayMetrics.density).toInt()

        private fun describe(d: Display): String = buildString {
            // 密度只能从 DisplayMetrics 读，Display 自己没这个存取器
            val metrics = android.util.DisplayMetrics().also { d.getMetrics(it) }
            append("id=${d.displayId} \"${d.name}\" ${d.width}×${d.height} ")
            append("density=${metrics.densityDpi} state=${stateName(d.state)} rotation=${d.rotation} flags=[")
            append(
                buildList {
                    // 应用能看到的 Display.flags 只有这五个（其余是系统内部 DisplayDeviceInfo 的，
                    // 数值体系都不一样，混着解会解出一串假名字）。
                    if (d.flags and Display.FLAG_PRESENTATION != 0) add("PRESENTATION")
                    if (d.flags and Display.FLAG_PRIVATE != 0) add("PRIVATE")
                    if (d.flags and Display.FLAG_SECURE != 0) add("SECURE")
                    if (d.flags and Display.FLAG_ROUND != 0) add("ROUND")
                    if (d.flags and Display.FLAG_SUPPORTS_PROTECTED_BUFFERS != 0) add("PROTECTED_BUFFERS")
                }.joinToString(",").ifEmpty { "无" },
            )
            append("]")
        }

        private fun stateName(state: Int): String = when (state) {
            Display.STATE_ON -> "ON"
            Display.STATE_OFF -> "OFF"
            Display.STATE_DOZE -> "DOZE"
            Display.STATE_DOZE_SUSPEND -> "DOZE_SUSPEND"
            Display.STATE_ON_SUSPEND -> "ON_SUSPEND"
            Display.STATE_VR -> "VR"
            else -> "UNKNOWN($state)"
        }

        private fun idOf(surface: Surface): String =
            Integer.toHexString(System.identityHashCode(surface))
    }
}
