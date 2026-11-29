package com.camtransmitter.matting

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.SurfaceTexture
import android.opengl.EGL14
import android.opengl.EGLConfig
import android.opengl.EGLContext
import android.opengl.EGLDisplay
import android.opengl.EGLSurface
import android.opengl.GLES11Ext
import android.opengl.GLES20
import android.opengl.Matrix
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.net.Uri
import android.util.Log
import android.view.OrientationEventListener
import android.view.Surface
import com.camtransmitter.settings.MattingBackground
import com.camtransmitter.settings.StreamSettings
import com.camtransmitter.settings.UiPrefs
import java.io.ByteArrayOutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 手机端抠像的 GLES 中间层。
 *
 * 原来的零拷贝路径是 `Camera2 → MediaCodec.inputSurface`。打开抠像后在中间插一层：
 *
 * ```
 * Camera2 → SurfaceTexture → FBO(256×144) → LiteRT 分割
 *                                  ↓
 *                   合成（人物 + 背景）→ 预览面 + 编码器输入面
 * ```
 *
 * ## 纪律
 *
 * 1. **所有 GL 调用都在 `matting-gl` 一条线程上。** EGLContext 不是线程安全的，
 *    相机回调线程只负责 `post`，绝不碰 GL。
 * 2. **同一帧只画一次。** `onFrameAvailable` 可能一次来好几条，用 [framePending] 合并，
 *    否则队列会堆出越来越长的延迟。
 * 3. **两个输出面各渲染一遍。** EGLContext 只有一个，切 `eglMakeCurrent` 到不同窗口面，
 *    但共用同一组纹理和程序 —— 所以预览和推流看到的是**同一帧、同一个 mask**。
 * 4. **HDR 不参与。** HLG10 的输入面要声明动态范围，而 GLES 绘进那张面出来的颜色没人保证。
 *    `StreamPipeline.converge` 会在抠像打开时把 HDR 收敛成 false；这里是最后一道保险，
 *    真收到 HDR 设置也按 SDR 送。
 *
 * 这张类不做设置持久化、不做状态回灌：它只按传给 [updateConfig] 的配置画。
 */
class MattingRenderer(
    private val context: Context,
    private val previewSurface: Surface,
    private val encoderSurface: Surface,
    private val captureWidth: Int,
    private val captureHeight: Int,
    /** 相机传感器方向（SENSOR_ORIENTATION），通常后摄 90。 */
    private val sensorOrientation: Int,
    private val frontFacing: Boolean,
    private val uiPrefs: UiPrefs,
    private val onError: (String) -> Unit,
) {
    companion object {
        private const val TAG = "MattingRenderer"
        private const val EGL_RECORDABLE_ANDROID = 0x3142
        private const val START_TIMEOUT_MS = 4000L
        private const val STOP_TIMEOUT_MS = 2000L

        /** API 26 以下没有 `SurfaceTexture(int)`，拿不到 texture name，做不了外部纹理采样。 */
        val supported: Boolean get() = Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
    }

    private val thread = HandlerThread("matting-gl").apply { start() }
    private val handler = Handler(thread.looper)
    private val framePending = AtomicBoolean(false)

    private var display: EGLDisplay = EGL14.EGL_NO_DISPLAY
    private var eglConfig: EGLConfig? = null
    private var contextEgl: EGLContext = EGL14.EGL_NO_CONTEXT
    private var previewEgl: EGLSurface = EGL14.EGL_NO_SURFACE
    private var encoderEgl: EGLSurface = EGL14.EGL_NO_SURFACE
    private var fboEgl: EGLSurface = EGL14.EGL_NO_SURFACE

    private var surfaceTexture: SurfaceTexture? = null

    /**
     * 手机**物理姿态**，0/90/180/270。不能用 Activity 的 display.rotation：
     * 这个 App 锁了横屏，display 永远是 90，但用户完全可能竖着拿。
     */
    @Volatile
    private var physicalRotation = 0
    private var orientationListener: OrientationEventListener? = null
    /** 交给 Camera2 的输出面。只在 [start] 成功之后非 null。 */
    var cameraSurface: Surface? = null
        private set

    private var engine: MattingEngine? = null

    private var camTex = 0
    private var maskTex = 0
    private var bgTex = 0
    private var fboTex = 0
    private var fbo = 0

    private var downscaleProgram = 0
    private var compositeProgram = 0

    private val stMatrix = FloatArray(16)
    private val rgba = ByteArray(MattingEngine.MASK_W * MattingEngine.MASK_H * 4)
    private val rgbaTop = ByteArray(rgba.size)
    private val maskGl = ByteArray(MattingEngine.MASK_W * MattingEngine.MASK_H)

    private var mode = MattingBackground.BLUR
    private var solidArgb = 0xFF202124.toInt()
    private var bgScaleX = 1f
    private var bgScaleY = 1f
    private var disposed = false

    /**
     * 建 GL 环境并启动分割引擎。**同步等初始化完成**：相机会话必须拿到 [cameraSurface]
     * 才能建，异步返回会让 `attachLocked` 拿着 null 去配会话。
     */
    fun start(): Surface? {
        val done = CountDownLatch(1)
        var result: Surface? = null
        handler.post {
            try {
                result = initLocked()
            } catch (e: Throwable) {
                Log.e(TAG, "抠像渲染器初始化失败", e)
                mainError("抠像初始化失败：${e.message}")
            } finally {
                done.countDown()
            }
        }
        try {
            if (!done.await(START_TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
                Log.e(TAG, "抠像渲染器初始化超时（${START_TIMEOUT_MS}ms）")
                mainError("抠像初始化超时")
            }
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        return result
    }

    /** 运行中改背景 / 纯色 / 图片。下一帧就生效，不重建会话。 */
    fun updateConfig(settings: StreamSettings) {
        handler.post {
            mode = settings.mattingBackground
            solidArgb = uiPrefs.mattingSolidArgb
            loadBackgroundImageLocked(uiPrefs.mattingImageUri)
        }
    }

    /** 同步拆干净。顺序：先停相机（调用方做）→ 停这里 → 停编码器（调用方做）。 */
    fun stop() {
        if (disposed) return
        val done = CountDownLatch(1)
        handler.post {
            try {
                releaseLocked()
            } finally {
                done.countDown()
            }
        }
        try {
            if (!done.await(STOP_TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
                Log.w(TAG, "抠像渲染器停止超时（${STOP_TIMEOUT_MS}ms）")
            }
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        thread.quitSafely()
    }

    // ---- 以下都跑在 matting-gl 线程上 ----

    private fun initLocked(): Surface? {
        display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY)
        if (display == EGL14.EGL_NO_DISPLAY) throw IllegalStateException("拿不到 EGL display")
        val version = IntArray(2)
        if (!EGL14.eglInitialize(display, version, 0, version, 1)) {
            throw IllegalStateException("eglInitialize 失败")
        }

        val config = chooseConfigLocked()
        eglConfig = config
        contextEgl = EGL14.eglCreateContext(
            display, config, EGL14.EGL_NO_CONTEXT,
            intArrayOf(EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE), 0,
        )
        if (contextEgl == EGL14.EGL_NO_CONTEXT) throw IllegalStateException("eglCreateContext 失败")

        previewEgl = createWindowSurfaceLocked(previewSurface)
        encoderEgl = createWindowSurfaceLocked(encoderSurface)

        if (!EGL14.eglMakeCurrent(display, encoderEgl, encoderEgl, contextEgl)) {
            throw IllegalStateException("eglMakeCurrent 失败")
        }

        val engine = MattingEngine.create(context, uiPrefs.mattingBackend)
            ?: throw IllegalStateException("所有推理后端都不可用（NPU/GPU/CPU 全失败或模型缺失）")
        this.engine = engine
        Log.i(TAG, "分割引擎：${engine.backendLabel}")

        camTex = createExternalTextureLocked()
        maskTex = createMaskTextureLocked()
        bgTex = createBackgroundTextureLocked(1, 1, byteArrayOf(32, 32, 32, (-1).toByte()))
        createFboLocked()

        downscaleProgram = buildProgram(VERTEX_SHADER, DOWNSCALE_FRAGMENT)
        compositeProgram = buildProgram(VERTEX_SHADER, COMPOSITE_FRAGMENT)

        val st = SurfaceTexture(camTex).also { surfaceTexture = it }
        // **必须在把 Surface 交给 Camera2 之前设。** 不设的话相机按默认缓冲尺寸出图，
        // 抠像输入就不是用户选的分辨率，后面的预览/编码全跟着错。
        st.setDefaultBufferSize(captureWidth, captureHeight)
        st.setOnFrameAvailableListener {
            if (framePending.compareAndSet(false, true)) {
                handler.post { drawFrameLocked() }
            }
        }

        orientationListener = object : OrientationEventListener(context) {
            override fun onOrientationChanged(orientation: Int) {
                if (orientation == ORIENTATION_UNKNOWN) return
                // 45° 分界，取最近的 90° 档；只用来决定画面转向，不参与 UI。
                physicalRotation = ((orientation + 45) / 90 * 90) % 360
            }
        }.also {
            if (it.canDetectOrientation()) it.enable()
        }

        val surface = Surface(st).also { cameraSurface = it }
        Log.i(TAG, "GLES 中间面就绪 ${MattingEngine.MASK_W}x${MattingEngine.MASK_H} → 预览 + 编码器")
        return surface
    }

    private fun chooseConfigLocked(): EGLConfig {
        val configs = arrayOfNulls<EGLConfig>(1)
        val count = IntArray(1)
        val ok = EGL14.eglChooseConfig(
            display,
            intArrayOf(
                EGL14.EGL_RED_SIZE, 8,
                EGL14.EGL_GREEN_SIZE, 8,
                EGL14.EGL_BLUE_SIZE, 8,
                EGL14.EGL_ALPHA_SIZE, 8,
                EGL14.EGL_DEPTH_SIZE, 0,
                EGL14.EGL_STENCIL_SIZE, 0,
                EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                EGL_RECORDABLE_ANDROID, 1,
                EGL14.EGL_NONE,
            ),
            0, configs, 0, 1, count, 0,
        )
        if (!ok || count[0] < 1 || configs[0] == null) {
            throw IllegalStateException("找不到 recordable 的 EGL config")
        }
        return configs[0]!!
    }

    private fun createWindowSurfaceLocked(surface: Surface): EGLSurface {
        val es = EGL14.eglCreateWindowSurface(
            display, eglConfig, surface, intArrayOf(EGL14.EGL_NONE), 0,
        )
        if (es == EGL14.EGL_NO_SURFACE) {
            throw IllegalStateException("eglCreateWindowSurface 失败（EGL error 0x${EGL14.eglGetError().toString(16)}）")
        }
        return es
    }

    private fun createExternalTextureLocked(): Int {
        val tex = IntArray(1)
        GLES20.glGenTextures(1, tex, 0)
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, tex[0])
        GLES20.glTexParameteri(
            GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR,
        )
        GLES20.glTexParameteri(
            GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR,
        )
        GLES20.glTexParameteri(
            GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE,
        )
        GLES20.glTexParameteri(
            GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE,
        )
        return tex[0]
    }

    private fun createMaskTextureLocked(): Int {
        val tex = IntArray(1)
        GLES20.glGenTextures(1, tex, 0)
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, tex[0])
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR)
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR)
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE)
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE)
        uploadMaskLocked(ByteArray(MattingEngine.MASK_W * MattingEngine.MASK_H))
        return tex[0]
    }

    private fun uploadMaskLocked(bytes: ByteArray) {
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, maskTex)
        GLES20.glTexImage2D(
            GLES20.GL_TEXTURE_2D, 0, GLES20.GL_LUMINANCE,
            MattingEngine.MASK_W, MattingEngine.MASK_H, 0,
            GLES20.GL_LUMINANCE, GLES20.GL_UNSIGNED_BYTE, ByteBuffer.wrap(bytes),
        )
    }

    private fun createBackgroundTextureLocked(w: Int, h: Int, bgra: ByteArray): Int {
        val tex = IntArray(1)
        GLES20.glGenTextures(1, tex, 0)
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, tex[0])
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR)
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR)
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE)
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE)
        GLES20.glTexImage2D(
            GLES20.GL_TEXTURE_2D, 0, GLES20.GL_RGBA, w, h, 0,
            GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, ByteBuffer.wrap(bgra),
        )
        return tex[0]
    }

    private fun createFboLocked() {
        val tex = IntArray(1)
        GLES20.glGenTextures(1, tex, 0)
        fboTex = tex[0]
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, fboTex)
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR)
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR)
        GLES20.glTexImage2D(
            GLES20.GL_TEXTURE_2D, 0, GLES20.GL_RGBA,
            MattingEngine.MASK_W, MattingEngine.MASK_H, 0,
            GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, null,
        )
        val fb = IntArray(1)
        GLES20.glGenFramebuffers(1, fb, 0)
        fbo = fb[0]
        GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, fbo)
        GLES20.glFramebufferTexture2D(
            GLES20.GL_FRAMEBUFFER, GLES20.GL_COLOR_ATTACHMENT0,
            GLES20.GL_TEXTURE_2D, fboTex, 0,
        )
        if (GLES20.glCheckFramebufferStatus(GLES20.GL_FRAMEBUFFER) != GLES20.GL_FRAMEBUFFER_COMPLETE) {
            throw IllegalStateException("抠像 FBO 不完整")
        }
        GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, 0)
    }

    private fun loadBackgroundImageLocked(uriString: String?) {
        if (uriString.isNullOrEmpty()) return
        try {
            val uri = Uri.parse(uriString)
            context.contentResolver.openInputStream(uri)?.use { input ->
                val opts = BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.ARGB_8888 }
                val bitmap = BitmapFactory.decodeStream(input, null, opts) ?: return
                val w = bitmap.width
                val h = bitmap.height
                val buf = ByteBuffer.allocate(w * h * 4).order(ByteOrder.nativeOrder())
                bitmap.copyPixelsToBuffer(buf)
                val bytes = buf.array()
                // Bitmap 给的是 ARGB_8888 内存布局；GLES 的 GL_RGBA 要 RGBA。
                for (i in bytes.indices step 4) {
                    // ARGB_8888 在小端内存里是 [B, G, R, A]，GL_RGBA 要 [R, G, B, A]。
                    val b = bytes[i]
                    val g = bytes[i + 1]
                    val r = bytes[i + 2]
                    val a = bytes[i + 3]
                    bytes[i] = r
                    bytes[i + 1] = g
                    bytes[i + 2] = b
                    bytes[i + 3] = a
                }
                GLES20.glDeleteTextures(1, intArrayOf(bgTex), 0)
                bgTex = createBackgroundTextureLocked(w, h, bytes)
                val imageAspect = w.toFloat() / h
                val viewAspect = 16f / 9f
                if (imageAspect > viewAspect) {
                    bgScaleX = viewAspect / imageAspect
                    bgScaleY = 1f
                } else {
                    bgScaleX = 1f
                    bgScaleY = imageAspect / viewAspect
                }
                bitmap.recycle()
                Log.i(TAG, "背景图片已加载 ${w}x${h}")
            }
        } catch (e: Exception) {
            Log.w(TAG, "背景图片加载失败，退回纯色：${e.message}")
        }
    }

    private fun drawFrameLocked() {
        framePending.set(false)
        val st = surfaceTexture ?: return
        val eng = engine ?: return
        if (disposed) return

        try {
            st.updateTexImage()
            st.getTransformMatrix(stMatrix)

            // 1. 下采样到 256×144，读回来喂推理。
            GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, fbo)
            GLES20.glViewport(0, 0, MattingEngine.MASK_W, MattingEngine.MASK_H)
            // 分割 FBO 永远按相机原始方向画，不参与预览旋转；mask 和它同向。
            drawQuadLocked(downscaleProgram, forPreview = false, 1f, 1f, 0f)
            GLES20.glReadPixels(
                0, 0, MattingEngine.MASK_W, MattingEngine.MASK_H,
                GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, ByteBuffer.wrap(rgba),
            )
            GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, 0)

            // glReadPixels 给的是自下而上；模型的输入约定是自上而下。
            flipRows(rgba, rgbaTop, MattingEngine.MASK_W * 4, MattingEngine.MASK_H)
            val maskTop = eng.infer(rgbaTop, 0.55f)
            // 掩膜纹理的 v=0 在底行，所以再翻回去。
            flipRows(maskTop, maskGl, MattingEngine.MASK_W, MattingEngine.MASK_H)
            uploadMaskLocked(maskGl)

            // 2. 同一个 mask、同一帧，画两遍：先预览（TRANSPARENT 显示棋盘格），
            //    再编码器（TRANSPARENT 写绿幕，让会议软件自己做色键）。
            drawToWindowLocked(previewEgl, forPreview = true)
            drawToWindowLocked(encoderEgl, forPreview = false)
        } catch (e: Throwable) {
            Log.e(TAG, "抠像渲染一帧失败", e)
            mainError("抠像渲染失败：${e.message}")
        }
    }

    /**
     * 画到一个窗口面。**必须先按这个面自己的尺寸重设 viewport** ——
     * 上一步刚把 viewport 设成 256×144 做分割 FBO，直接画到 2880×2160 的编码器面上，
     * 画面只会缩在左下角，其余全黑（真机截图就是这个症状）。
     */
    private fun drawToWindowLocked(surface: EGLSurface, forPreview: Boolean) {
        if (surface == EGL14.EGL_NO_SURFACE) return
        EGL14.eglMakeCurrent(display, surface, surface, contextEgl)
        val w = IntArray(1)
        val h = IntArray(1)
        EGL14.eglQuerySurface(display, surface, EGL14.EGL_WIDTH, w, 0)
        EGL14.eglQuerySurface(display, surface, EGL14.EGL_HEIGHT, h, 0)
        val sw = w[0].coerceAtLeast(1)
        val sh = h[0].coerceAtLeast(1)
        GLES20.glViewport(0, 0, sw, sh)

        // 旋转由相机传感器方向 + 当前屏幕方向决定（调用方算好传进来），
        // **预览和编码器用同一个角度**。只转预览不转编码器的话，PC 收到的就是横着的；
        // 两个方向的宽高比不一致时用 letterbox，绝不把画面拉满 —— 那正是「拉伸」的来源。
        // 传感器方向减去物理姿态，才是「把画面转正」需要的角度。
        // 传感器角度是顺时针，GL 的 NDC 是 Y 向上、正角逆时针，所以最后取负。
        val rawRotation = if (frontFacing) {
            sensorOrientation + physicalRotation
        } else {
            sensorOrientation - physicalRotation
        }
        val contentRotation = ((rawRotation % 360) + 360) % 360
        val renderRotation = -contentRotation.toFloat()
        val contentAspect = if (contentRotation % 180 != 0) {
            captureHeight.toFloat() / captureWidth
        } else {
            captureWidth.toFloat() / captureHeight
        }
        val surfaceAspect = sw.toFloat() / sh
        val (sx, sy) = if (contentAspect > surfaceAspect) {
            1f to (surfaceAspect / contentAspect)
        } else {
            (contentAspect / surfaceAspect) to 1f
        }

        drawQuadLocked(compositeProgram, forPreview, sx, sy, renderRotation)
        EGL14.eglSwapBuffers(display, surface)
    }

    private fun drawQuadLocked(
        program: Int,
        forPreview: Boolean,
        scaleX: Float,
        scaleY: Float,
        rotationDeg: Float,
    ) {
        if (program == 0) return
        GLES20.glUseProgram(program)
        GLES20.glClearColor(0f, 0f, 0f, 1f)
        GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT)

        val pos = GLES20.glGetAttribLocation(program, "aPosition")
        val tex = GLES20.glGetAttribLocation(program, "aTexCoord")
        GLES20.glEnableVertexAttribArray(pos)
        GLES20.glEnableVertexAttribArray(tex)
        GLES20.glVertexAttribPointer(pos, 2, GLES20.GL_FLOAT, false, 0, QUAD_POS)
        GLES20.glVertexAttribPointer(tex, 2, GLES20.GL_FLOAT, false, 0, QUAD_TEX)

        GLES20.glUniformMatrix4fv(
            GLES20.glGetUniformLocation(program, "uSTMatrix"), 1, false, stMatrix, 0,
        )
        GLES20.glUniform2f(GLES20.glGetUniformLocation(program, "uScale"), scaleX, scaleY)
        GLES20.glUniform1f(
            GLES20.glGetUniformLocation(program, "uRotation"),
            (rotationDeg * Math.PI / 180.0).toFloat(),
        )

        GLES20.glActiveTexture(GLES20.GL_TEXTURE0)
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, camTex)
        GLES20.glUniform1i(GLES20.glGetUniformLocation(program, "uCam"), 0)

        if (program == compositeProgram) {
            GLES20.glActiveTexture(GLES20.GL_TEXTURE1)
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, maskTex)
            GLES20.glUniform1i(GLES20.glGetUniformLocation(program, "uMask"), 1)

            GLES20.glActiveTexture(GLES20.GL_TEXTURE2)
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, bgTex)
            GLES20.glUniform1i(GLES20.glGetUniformLocation(program, "uBgImage"), 2)

            GLES20.glUniform1i(GLES20.glGetUniformLocation(program, "uMode"), mode.ordinal)
            GLES20.glUniform1f(GLES20.glGetUniformLocation(program, "uPreview"), if (forPreview) 1f else 0f)
            GLES20.glUniform1f(GLES20.glGetUniformLocation(program, "uFeather"), 0.08f)
            GLES20.glUniform2f(GLES20.glGetUniformLocation(program, "uBgScale"), bgScaleX, bgScaleY)
            val a = ((solidArgb shr 24) and 0xFF) / 255f
            val r = ((solidArgb shr 16) and 0xFF) / 255f
            val g = ((solidArgb shr 8) and 0xFF) / 255f
            val b = (solidArgb and 0xFF) / 255f
            GLES20.glUniform4f(GLES20.glGetUniformLocation(program, "uSolid"), r, g, b, a)
        }

        GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4)
        GLES20.glDisableVertexAttribArray(pos)
        GLES20.glDisableVertexAttribArray(tex)
    }

    private fun releaseLocked() {
        disposed = true
        orientationListener?.disable()
        orientationListener = null
        engine?.close()
        engine = null

        cameraSurface?.release()
        cameraSurface = null
        surfaceTexture?.setOnFrameAvailableListener(null)
        surfaceTexture?.release()
        surfaceTexture = null

        GLES20.glDeleteProgram(downscaleProgram)
        GLES20.glDeleteProgram(compositeProgram)
        GLES20.glDeleteTextures(4, intArrayOf(camTex, maskTex, bgTex, fboTex), 0)
        GLES20.glDeleteFramebuffers(1, intArrayOf(fbo), 0)

        if (display != EGL14.EGL_NO_DISPLAY) {
            EGL14.eglMakeCurrent(
                display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT,
            )
            if (previewEgl != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(display, previewEgl)
            if (encoderEgl != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(display, encoderEgl)
            if (fboEgl != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(display, fboEgl)
            if (contextEgl != EGL14.EGL_NO_CONTEXT) EGL14.eglDestroyContext(display, contextEgl)
            EGL14.eglReleaseThread()
            EGL14.eglTerminate(display)
        }
        display = EGL14.EGL_NO_DISPLAY
        contextEgl = EGL14.EGL_NO_CONTEXT
        previewEgl = EGL14.EGL_NO_SURFACE
        encoderEgl = EGL14.EGL_NO_SURFACE
        Log.i(TAG, "抠像渲染器已停止")
    }

    private fun mainError(message: String) {
        android.os.Handler(android.os.Looper.getMainLooper()).post { onError(message) }
    }

    private fun buildProgram(vertex: String, fragment: String): Int {
        val vs = compile(GLES20.GL_VERTEX_SHADER, vertex)
        val fs = compile(GLES20.GL_FRAGMENT_SHADER, fragment)
        val p = GLES20.glCreateProgram()
        GLES20.glAttachShader(p, vs)
        GLES20.glAttachShader(p, fs)
        GLES20.glLinkProgram(p)
        val status = IntArray(1)
        GLES20.glGetProgramiv(p, GLES20.GL_LINK_STATUS, status, 0)
        if (status[0] == 0) {
            val log = GLES20.glGetProgramInfoLog(p)
            GLES20.glDeleteProgram(p)
            throw IllegalStateException("抠像 shader 链接失败：$log")
        }
        GLES20.glDeleteShader(vs)
        GLES20.glDeleteShader(fs)
        return p
    }

    private fun compile(type: Int, source: String): Int {
        val s = GLES20.glCreateShader(type)
        GLES20.glShaderSource(s, source)
        GLES20.glCompileShader(s)
        val status = IntArray(1)
        GLES20.glGetShaderiv(s, GLES20.GL_COMPILE_STATUS, status, 0)
        if (status[0] == 0) {
            val log = GLES20.glGetShaderInfoLog(s)
            GLES20.glDeleteShader(s)
            throw IllegalStateException("抠像 shader 编译失败：$log")
        }
        return s
    }

    private fun flipRows(src: ByteArray, dst: ByteArray, rowBytes: Int, rows: Int) {
        for (r in 0 until rows) {
            val from = (rows - 1 - r) * rowBytes
            System.arraycopy(src, from, dst, r * rowBytes, rowBytes)
        }
    }
}

private val QUAD_POS: java.nio.FloatBuffer = ByteBuffer.allocateDirect(8 * 4)
    .order(ByteOrder.nativeOrder()).asFloatBuffer().apply {
        put(floatArrayOf(-1f, -1f, 1f, -1f, -1f, 1f, 1f, 1f)); position(0)
    }

private val QUAD_TEX: java.nio.FloatBuffer = ByteBuffer.allocateDirect(8 * 4)
    .order(ByteOrder.nativeOrder()).asFloatBuffer().apply {
        put(floatArrayOf(0f, 0f, 1f, 0f, 0f, 1f, 1f, 1f)); position(0)
    }

private const val VERTEX_SHADER = """
attribute vec2 aPosition;
attribute vec2 aTexCoord;
uniform mat4 uSTMatrix;
uniform vec2 uScale;
uniform float uRotation;
varying vec2 vCamUV;
varying vec2 vUV;
void main() {
  vUV = aTexCoord;
  vCamUV = (uSTMatrix * vec4(aTexCoord, 0.0, 1.0)).xy;
  float c = cos(uRotation);
  float s = sin(uRotation);
  vec2 p = aPosition * uScale;
  // 旋转只在预览面用：竖屏看横屏流时把画面转正；编码器面保持相机原始方向。
  gl_Position = vec4(c * p.x - s * p.y, s * p.x + c * p.y, 0.0, 1.0);
}
"""

private const val DOWNSCALE_FRAGMENT = """
#extension GL_OES_EGL_image_external : require
precision mediump float;
varying vec2 vCamUV;
varying vec2 vUV;
uniform samplerExternalOES uCam;
void main() {
  gl_FragColor = texture2D(uCam, vCamUV);
}
"""

private const val COMPOSITE_FRAGMENT = """
#extension GL_OES_EGL_image_external : require
precision mediump float;
varying vec2 vCamUV;
varying vec2 vUV;
uniform samplerExternalOES uCam;
uniform sampler2D uMask;
uniform sampler2D uBgImage;
uniform int uMode;
uniform vec4 uSolid;
uniform vec2 uBgScale;
uniform float uPreview;
uniform float uFeather;

vec4 blurredBackground() {
  // 9 抽头十字采样：不是严格高斯，但足够把背景糊到看不出细节，
  // 而且比真正的两趟高斯省一个 FBO 和一遍全屏 draw。
  vec2 d = vec2(0.018, 0.0);
  vec2 e = vec2(0.0, 0.018);
  vec4 s = texture2D(uCam, vCamUV) * 0.20;
  s += texture2D(uCam, vCamUV + d) * 0.10;
  s += texture2D(uCam, vCamUV - d) * 0.10;
  s += texture2D(uCam, vCamUV + e) * 0.10;
  s += texture2D(uCam, vCamUV - e) * 0.10;
  s += texture2D(uCam, vCamUV + d + e) * 0.10;
  s += texture2D(uCam, vCamUV - d + e) * 0.10;
  s += texture2D(uCam, vCamUV + d - e) * 0.10;
  s += texture2D(uCam, vCamUV - d - e) * 0.10;
  return s;
}

vec4 checker() {
  vec2 c = floor(gl_FragCoord.xy / 16.0);
  float k = mod(c.x + c.y, 2.0);
  return mix(vec4(0.24, 0.24, 0.24, 1.0), vec4(0.38, 0.38, 0.38, 1.0), k);
}

void main() {
  float m = texture2D(uMask, vUV).r;
  m = smoothstep(0.5 - uFeather, 0.5 + uFeather, m);

  vec4 fg = texture2D(uCam, vCamUV);
  vec4 bg;
  if (uMode == 0) {
    bg = blurredBackground();
  } else if (uMode == 1) {
    bg = uSolid;
  } else if (uMode == 2) {
    bg = texture2D(uBgImage, (vUV - 0.5) * uBgScale + 0.5);
  } else if (uMode == 3) {
    bg = vec4(0.0, 1.0, 0.0, 1.0);
  } else {
    // 透明只在预览里画棋盘；码流没有 alpha，推出去的一律是绿幕。
    bg = (uPreview > 0.5) ? checker() : vec4(0.0, 1.0, 0.0, 1.0);
  }
  gl_FragColor = mix(bg, fg, m);
}
"""
