package com.camtransmitter.ui

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.net.Uri
import android.os.Handler
import android.os.Looper
import android.util.Size
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.FrameLayout
import android.widget.SeekBar
import android.widget.Spinner
import android.widget.Switch
import android.widget.TextView
import com.camtransmitter.R
import com.camtransmitter.matting.MattingRenderer
import com.camtransmitter.settings.CameraCapabilities
import com.camtransmitter.settings.MattingBackend
import com.camtransmitter.settings.MattingBackground
import com.camtransmitter.settings.StreamSettings
import com.camtransmitter.settings.UiPrefs

/**
 * 设置面板。**只表达意图，不持有状态** —— 每次改动都构造一份完整的 [StreamSettings] 发给
 * [onApply]，真实生效值由 `StreamPipeline` 经状态广播回灌到 [update]。
 *
 * 这个分工是有意的：手机是唯一真相源。面板显示的值可能被设备钳制过（变焦上限、
 * 码率边界、不支持的对焦模式），把「我请求的」和「实际生效的」分开，用户才看得见差异。
 *
 * 改动**即时生效**（见 [dialog_settings.xml] 的注释），所以只有「关闭」没有「取消」。
 * 拖动类控件做 150ms 防抖：一次拖动会触发几十次回调，不防抖就是几十次
 * `setRepeatingRequest` / `setParameters` 打到相机和编码器上。
 *
 * **两个宿主，同一份内容**（[R.layout.dialog_settings]）：
 * - 预览开着 → `AlertDialog`，浮在画面上的一小块。**这个能力不能丢**：
 *   调变焦/曝光时得能同时看到画面反应。
 * - 预览藏着（OLED 省电）→ activity 里的全屏设置页。已经没有画面要在旁边看了，
 *   面板占的那一小块就没意义。
 *
 * 所以这个类里**除了「宿主怎么建、怎么收」，其余逻辑与宿主无关** —— 渲染、回灌、
 * 防抖、控件值反读那一整套都只跟控件字段打交道，两个宿主共用。
 */
class SettingsDialogController(
    private val activity: Activity,
    /** 全屏设置页的根。里面那个 `settings_page_content` 是内容容器。 */
    private val pageRoot: ViewGroup,
    /** 现在该走哪条路。由 MainActivity 按「预览是不是被藏着」回答。 */
    private val useFullscreen: () -> Boolean,
    /** 本机抠像偏好（硬件 / 纯色 / 图片）变化时的通知；不进 StreamSettings。 */
    private val uiPrefs: UiPrefs,
    private val onApply: (StreamSettings) -> Unit,
    private val onLocalMattingChanged: () -> Unit = {},
) {

    /** 全屏页的内容容器。跟 [pageRoot] 用 id 关联，省得调用方再传一个参数。 */
    private val pageContent: FrameLayout = pageRoot.findViewById(R.id.settings_page_content)

    companion object {
        /** 拖动类控件的防抖窗口。够长到能合掉一次拖动，又短到感觉不出延迟。 */
        private const val DEBOUNCE_MS = 150L

        /** 变焦滑块的最大档位（0..100）。映射见 [zoomOfProgress]。 */
        private const val ZOOM_STEPS = 100

        /** 背景图片选择。MainActivity 在 onActivityResult 里把结果转回来。 */
        const val REQ_PICK_BACKGROUND = 200
    }

    private var dialog: AlertDialog? = null
    private var current: StreamSettings? = null
    private var caps: CameraCapabilities? = null

    private val debounce = Handler(Looper.getMainLooper())
    private var pending: Runnable? = null

    /** 回灌渲染期间为 true：此时控件的回调是「我们自己在赋值」，不能当成用户操作再发一遍。 */
    private var suppress = false

    /** 当前 options 是按哪份 caps 建的。换镜头后 caps 会变，那时要重建适配器。 */
    private var capsBound: CameraCapabilities? = null

    private var stabilizationValues: List<Int> = emptyList()
    private var focusValues: List<Int> = emptyList()
    private var sizeValues: List<Size> = emptyList()
    private var fpsValues: List<Int> = emptyList()

    /**
     * 镜头下拉框的取值。**第 0 项恒为 `null`** = 逻辑多摄（[R.string.lens_logical]），
     * 后面是 [CameraCapabilities.lenses]。
     *
     * 用 `List<String?>` 而不是两个列表：下标 ↔ 值必须一一对应，分成两份就迟早会错位，
     * 而错位的表现是「选了超广角实际锁了长焦」—— 很难归因。
     */
    private var lensValues: List<String?> = emptyList()

    /**
     * 上次**渲染**时给四个下拉框选的位置。
     *
     * 不能只靠 [suppress]：`Spinner.setSelection` 的 `onItemSelected` 回调是**异步**投递的，
     * 可能在 [bind] 返回（suppress 已复位）之后才到。而渲染时选的可能是兜底的第 0 项
     * （真实值不在列表里，比如设备不支持当前对焦模式时），那次迟到回调就会被当成用户操作，
     * 提交一次假的改动。用「位置没动就不认」把它挡掉。
     */
    private var sizeSelection = -1
    private var fpsSelection = -1
    private var stabilizationSelection = -1
    private var focusSelection = -1
    private var lensSelection = -1

    /**
     * 三个滑块自上次渲染以来**有没有被用户动过**。
     *
     * 下拉框靠「渲染位置」追踪（见 [pickedIndex]），滑块靠这里。两套机制防的是同一件事：
     * **控件值是不能无条件反读的**。
     *
     * 滑块上尤其要命，因为它的映射是**有损**的：变焦 1.0 落在 progress=18 上，
     * 而 progress=18 反算回来是 1.00132 —— 每次「渲染 → 反读」都会凭空多出 0.0013 的增量。
     * 于是打开面板时那几个下拉框的选中回调一响、触发一次 [commit]，就会白白下发一次热更新
     * （实测日志：`热更新：… 变焦=1.00132 …`，用户什么都没碰）。
     *
     * 所以滑块的语义定为：**用户没亲手拖过，就不算它的话**，原样沿用 [current] 里的值。
     */
    private var bitrateTouched = false
    private var zoomTouched = false
    private var exposureTouched = false

    private var bitrateSeek: SeekBar? = null
    private var zoomSeek: SeekBar? = null
    private var exposureSeek: SeekBar? = null
    private var resolutionSpinner: Spinner? = null
    private var fpsSpinner: Spinner? = null
    private var stabilizationSpinner: Spinner? = null
    private var focusSpinner: Spinner? = null
    private var lensSpinner: Spinner? = null
    private var bitrateValue: TextView? = null
    private var zoomValue: TextView? = null
    private var exposureValue: TextView? = null
    private var hdrSwitch: Switch? = null
    private var hdrNote: TextView? = null

    /**
     * 用户上次渲染时 HDR 开关是什么状态。
     *
     * 和四个下拉框用的是同一套思路（见 [sizeSelection]）：**控件值不能无条件反读**。
     * `Switch.setChecked` 会同步触发 `onCheckedChanged`，渲染时的赋值必须和用户的手动拨动区分开，
     * 否则每次刷新面板都会凭空提交一次「开关 HDR」—— 而那是一次 200–500ms 的黑屏重建。
     */
    private var hdrRendered = false

    /**
     * 用户最近一次表达过的 HDR 意图。
     *
     * 光看回灌值分不出「用户没要 HDR」和「用户要了但设备没给」—— 两种情况下 `settings.hdr`
     * 都是 false。而这个区别恰恰是用户最需要的：后者要告诉他「你按了，但设备做不到」。
     */
    private var hdrWanted = false

    // ---- 抠像控件。开关/背景进 StreamSettings；硬件/纯色/图片只进 UiPrefs ----

    private var mattingSwitch: Switch? = null
    private var mattingBackgroundSpinner: Spinner? = null
    private var mattingBackendSpinner: Spinner? = null
    private var mattingSolidSpinner: Spinner? = null
    private var mattingImageButton: Button? = null
    private var mattingNote: TextView? = null

    private val backgroundValues = MattingBackground.entries.toList()
    private val backendValues = MattingBackend.entries.toList()
    private val solidValues = listOf(
        0xFF202124.toInt(), // 深灰（默认）
        0xFF000000.toInt(), // 黑
        0xFFFFFFFF.toInt(), // 白
        0xFF1E3A5F.toInt(), // 深蓝
    )

    private var mattingRendered = false
    private var mattingBackgroundSelection = -1
    private var mattingBackendSelection = -1
    private var mattingSolidSelection = -1

    fun show(settings: StreamSettings, capabilities: CameraCapabilities) {
        dismiss()

        // parent 只为拿一份 LayoutParams，还没上树（两个宿主的尺寸都由各自后面定）
        val view = LayoutInflater.from(activity)
            .inflate(R.layout.dialog_settings, pageContent, false)
        bindViews(view)
        wireListeners()
        bind(settings, capabilities)

        if (useFullscreen()) {
            // 高度必须强制撑满：布局里是 wrap_content，长内容会溢出被裁掉而不是滚动。
            // 宽度那边无所谓，两个宿主都是 match_parent。
            view.layoutParams = FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT,
            )
            pageContent.removeAllViews()
            pageContent.addView(view)
            pageRoot.visibility = View.VISIBLE
        } else {
            dialog = AlertDialog.Builder(activity, R.style.AppDialogTheme)
                .setTitle(R.string.settings_title)
                .setView(view)
                .setPositiveButton(R.string.settings_close, null)
                .setOnDismissListener { clear() }
                .create()
                .also { it.show() }
        }
    }

    /**
     * 用真实生效值刷新面板。**这是唯一的刷新入口** —— 面板自己的操作也走这里
     * （发出意图 → 流水线回灌 → 走到这），不存在「本地先改一下等确认」的分支，
     * 也就不会出现界面和实际不一致。
     */
    fun update(settings: StreamSettings, capabilities: CameraCapabilities?) {
        if (!isShowing()) return
        // 回灌值优先于用户还没提交的拖动：取消挂起的防抖，否则那次提交会读到已被覆盖的控件值
        pending?.let { debounce.removeCallbacks(it) }
        pending = null
        bind(settings, capabilities ?: caps ?: return)
    }

    /** 当前开着没有（对话框或全屏页）。返回键和 [update] 都靠它 —— 两个宿主得问同一句话。 */
    fun isShowing(): Boolean = dialog?.isShowing == true || pageRoot.visibility == View.VISIBLE

    /** 从「选择背景图片」按钮进系统文件选择器。结果由 MainActivity 转回来。 */
    fun requestBackgroundImage() {
        val intent = Intent(Intent.ACTION_GET_CONTENT).apply {
            type = "image/*"
            addCategory(Intent.CATEGORY_OPENABLE)
        }
        activity.startActivityForResult(
            Intent.createChooser(intent, "选择背景图片"), REQ_PICK_BACKGROUND,
        )
    }

    /**
     * 选中背景图之后：持久化 URI 和读权限，并把背景模式切到 image。
     *
     * 背景图本身不进 [StreamSettings]，但「切到 image」要 —— 所以这里仍走一次
     * [onApply]，让状态广播把真实值回灌回来（和别的修改同一条路）。
     */
    fun onBackgroundImageResult(uri: Uri?) {
        if (uri == null) return
        try {
            activity.contentResolver.takePersistableUriPermission(
                uri, Intent.FLAG_GRANT_READ_URI_PERMISSION,
            )
            uiPrefs.mattingImageUri = uri.toString()
            onLocalMattingChanged()
            val base = current ?: return
            if (base.mattingBackground == MattingBackground.IMAGE) return
            val next = base.copy(mattingBackground = MattingBackground.IMAGE)
            current = next
            onApply(next)
        } catch (e: Exception) {
            android.util.Log.w("SettingsDialogController", "记住背景图片失败：${e.message}")
        }
    }

    /**
     * 收起面板 / 全屏页。
     *
     * 两条路不一样：对话框 `dismiss()` 之后会自己回调 [clear]（见 show 里的
     * `setOnDismissListener`），而全屏页不是对话框，没有回调可用，得自己藏、自己清。
     */
    fun dismiss() {
        dialog?.dismiss()
        if (pageRoot.visibility == View.VISIBLE) {
            pageRoot.visibility = View.GONE
            clear()
        }
    }

    private fun clear() {
        pending?.let { debounce.removeCallbacks(it) }
        pending = null
        dialog = null
        // 内容容器是复用的，不清的话下一次 show 会往旧控件上叠一份新的
        pageContent.removeAllViews()
        current = null
        capsBound = null
        bitrateSeek = null
        zoomSeek = null
        exposureSeek = null
        resolutionSpinner = null
        fpsSpinner = null
        stabilizationSpinner = null
        focusSpinner = null
        lensSpinner = null
        bitrateValue = null
        zoomValue = null
        exposureValue = null
        hdrSwitch = null
        hdrNote = null
        mattingSwitch = null
        mattingBackgroundSpinner = null
        mattingBackendSpinner = null
        mattingSolidSpinner = null
        mattingImageButton = null
        mattingNote = null
    }

    private fun bindViews(view: android.view.View) {
        bitrateSeek = view.findViewById(R.id.bitrate_seek)
        zoomSeek = view.findViewById(R.id.zoom_seek)
        exposureSeek = view.findViewById(R.id.exposure_seek)
        resolutionSpinner = view.findViewById(R.id.resolution_spinner)
        fpsSpinner = view.findViewById(R.id.fps_spinner)
        stabilizationSpinner = view.findViewById(R.id.stabilization_spinner)
        focusSpinner = view.findViewById(R.id.focus_spinner)
        lensSpinner = view.findViewById(R.id.lens_spinner)
        bitrateValue = view.findViewById(R.id.bitrate_value)
        zoomValue = view.findViewById(R.id.zoom_value)
        exposureValue = view.findViewById(R.id.exposure_value)
        hdrSwitch = view.findViewById(R.id.hdr_switch)
        hdrNote = view.findViewById(R.id.hdr_note)
        mattingSwitch = view.findViewById(R.id.matting_switch)
        mattingBackgroundSpinner = view.findViewById(R.id.matting_background_spinner)
        mattingBackendSpinner = view.findViewById(R.id.matting_backend_spinner)
        mattingSolidSpinner = view.findViewById(R.id.matting_solid_spinner)
        mattingImageButton = view.findViewById(R.id.matting_image_button)
        mattingNote = view.findViewById(R.id.matting_note)
    }

    private fun wireListeners() {
        bitrateSeek?.setOnSeekBarChangeListener(SeekListener { bitrateTouched = true; scheduleApply() })
        zoomSeek?.setOnSeekBarChangeListener(SeekListener { zoomTouched = true; scheduleApply() })
        exposureSeek?.setOnSeekBarChangeListener(SeekListener { exposureTouched = true; scheduleApply() })

        // 分辨率/帧率是离散的单击动作，没有拖动这种连续流，不需要防抖
        resolutionSpinner?.onItemSelectedListener = SpinnerListener { scheduleApply(0L) }
        fpsSpinner?.onItemSelectedListener = SpinnerListener { scheduleApply(0L) }
        stabilizationSpinner?.onItemSelectedListener = SpinnerListener { scheduleApply(0L) }
        focusSpinner?.onItemSelectedListener = SpinnerListener { scheduleApply(0L) }
        lensSpinner?.onItemSelectedListener = SpinnerListener { scheduleApply(0L) }

        // Switch 的回调没有 fromUser 参数，所以靠「位置和上次渲染的一不一样」来判用户操作 ——
        // 和下拉框同一套（见 [hdrRendered]）。这是一次冷重建，误判的代价最贵。
        hdrSwitch?.setOnCheckedChangeListener { _, isChecked ->
            if (!suppress && isChecked != hdrRendered) scheduleApply(0L)
        }

        // 抠像开关和背景走 StreamSettings；位置追踪那一套和 HDR / 下拉框完全一样。
        mattingSwitch?.setOnCheckedChangeListener { _, isChecked ->
            if (!suppress && isChecked != mattingRendered) scheduleApply(0L)
        }
        mattingBackgroundSpinner?.onItemSelectedListener = SpinnerListener { scheduleApply(0L) }

        // 下面三项是本机偏好，不触发 pipeline.apply —— 直接推给正在跑的合成器。
        mattingBackendSpinner?.onItemSelectedListener = SpinnerListener {
            if (!suppress) {
                val index = mattingBackendSpinner?.selectedItemPosition ?: -1
                if (index != mattingBackendSelection && index in backendValues.indices) {
                    mattingBackendSelection = index
                    uiPrefs.mattingBackend = backendValues[index]
                    onLocalMattingChanged()
                }
            }
        }
        mattingSolidSpinner?.onItemSelectedListener = SpinnerListener {
            if (!suppress) {
                val index = mattingSolidSpinner?.selectedItemPosition ?: -1
                if (index != mattingSolidSelection && index in solidValues.indices) {
                    mattingSolidSelection = index
                    uiPrefs.mattingSolidArgb = solidValues[index]
                    onLocalMattingChanged()
                }
            }
        }
        mattingImageButton?.setOnClickListener { requestBackgroundImage() }
    }

    // ---- 渲染 ----

    private fun bind(settings: StreamSettings, capabilities: CameraCapabilities) {
        current = settings
        caps = capabilities

        suppress = true
        try {
            if (capsBound !== capabilities) {
                buildOptionLists(capabilities)
                capsBound = capabilities
            }
            renderBitrate(settings)
            renderZoom(settings, capabilities)
            renderStabilization(settings)
            renderFocus(settings)
            renderExposure(settings, capabilities)
            renderLens(settings)
            renderResolution(settings)
            renderFps(settings)
            renderHdr(settings, capabilities)
            renderMatting(settings)
        } finally {
            suppress = false
        }
    }

    /**
     * HDR 开关。
     *
     * 设备不支持时**不隐藏控件，而是禁用它并说明原因**：藏起来的话用户会以为 App 少做了功能，
     * 而实际是这台设备没有 10-bit 档位。
     *
     * 两句话分别对应两道关卡：`caps.supportsHdr` 是相机那一半，而开关**打开着却显示
     * 「已退回 SDR」**是编码器那一半 —— 设备声明了支持却没编出来，
     * 靠 `evt:state` 把 hdr 折回 false 才看得见（见 [com.camtransmitter.pipeline.StreamPipeline]）。
     */
    private fun renderHdr(s: StreamSettings, c: CameraCapabilities) {
        hdrRendered = s.hdr
        hdrSwitch?.isChecked = s.hdr
        hdrSwitch?.isEnabled = c.supportsHdr

        val note = when {
            !c.supportsHdr -> activity.getString(R.string.settings_hdr_unsupported)
            // 要了 HDR 却没生效 —— 相机放行了，编码器没配起来：降级链退回了 SDR
            hdrWanted && !s.hdr -> activity.getString(R.string.settings_hdr_rejected)
            else -> null
        }
        hdrNote?.text = note
        hdrNote?.visibility = if (note == null) android.view.View.GONE else android.view.View.VISIBLE
    }

    /** 抠像那一组。开关和背景是真实设置；硬件/纯色/图片是本机偏好。 */
    private fun renderMatting(s: StreamSettings) {
        mattingRendered = s.mattingEnabled
        mattingSwitch?.isChecked = s.mattingEnabled
        mattingSwitch?.isEnabled = MattingRenderer.supported
        mattingNote?.text = activity.getString(
            if (MattingRenderer.supported) R.string.settings_matting_note
            else R.string.settings_matting_unavailable,
        )

        mattingBackgroundSpinner?.adapter = adapter(backgroundValues.map { backgroundLabel(it) })
        mattingBackgroundSelection = backgroundValues.indexOf(s.mattingBackground).coerceAtLeast(0)
        mattingBackgroundSpinner?.setSelection(mattingBackgroundSelection, false)

        mattingBackendSpinner?.adapter = adapter(backendValues.map { backendLabel(it) })
        mattingBackendSelection = backendValues.indexOf(uiPrefs.mattingBackend).coerceAtLeast(0)
        mattingBackendSpinner?.setSelection(mattingBackendSelection, false)

        mattingSolidSpinner?.adapter = adapter(solidValues.map { solidLabel(it) })
        mattingSolidSelection = solidValues.indexOf(uiPrefs.mattingSolidArgb).coerceAtLeast(0)
        mattingSolidSpinner?.setSelection(mattingSolidSelection, false)

        mattingImageButton?.text = activity.getString(
            if (uiPrefs.mattingImageUri == null) R.string.settings_matting_image
            else R.string.settings_matting_image_change,
        )
    }

    private fun backgroundLabel(m: MattingBackground): String = when (m) {
        MattingBackground.BLUR -> "虚化背景"
        MattingBackground.SOLID -> "纯色"
        MattingBackground.IMAGE -> "图片"
        MattingBackground.GREEN -> "绿幕"
        MattingBackground.TRANSPARENT -> "透明（预览棋盘 / 推流绿幕）"
    }

    private fun backendLabel(b: MattingBackend): String = when (b) {
        MattingBackend.AUTO -> "自动（NPU → GPU → CPU）"
        MattingBackend.NPU -> "优先 NPU"
        MattingBackend.GPU -> "优先 GPU"
        MattingBackend.CPU -> "只用 CPU"
    }

    private fun solidLabel(argb: Int): String = when (argb) {
        0xFF000000.toInt() -> "黑"
        0xFFFFFFFF.toInt() -> "白"
        0xFF1E3A5F.toInt() -> "深蓝"
        else -> "深灰"
    }

    /**
     * 镜头下拉框。**永远至少有一项**（第 0 项是逻辑多摄），所以不套用
     * [renderStabilization] 那套「空列表 + 占位项 + 禁用」的写法：
     * 单摄机型上这一项也是**有意义的** —— 它就是默认值，禁用反而让人以为是设备限制。
     * 真正可选的时候（[lensValues] 多于一项）才启用。
     */
    private fun renderLens(s: StreamSettings) {
        val spinner = lensSpinner
        val index = lensValues.indexOf(s.physicalId)
        // 存档里那颗镜头在这台设备上没有了 → 退回第 0 项（逻辑多摄，一定存在）。
        // 位置追踪（见 [lensSelection]）保证这次兜底不会变成一次假提交
        lensSelection = if (index >= 0) index else 0
        spinner?.setSelection(lensSelection, false)
        spinner?.isEnabled = lensValues.size > 1
    }

    private fun renderResolution(s: StreamSettings) {
        val spinner = resolutionSpinner
        val index = sizeValues.indexOfFirst { it.width == s.width && it.height == s.height }
        // 真实值不在列表里就退回第 0 项 —— 位置追踪（见 [sizeSelection]）保证这不会变成一次假提交
        sizeSelection = if (index >= 0) index else 0
        spinner?.setSelection(sizeSelection, false)
        spinner?.isEnabled = sizeValues.size > 1
    }

    private fun renderFps(s: StreamSettings) {
        val spinner = fpsSpinner
        val index = fpsValues.indexOf(s.fps)
        fpsSelection = if (index >= 0) index else 0
        spinner?.setSelection(fpsSelection, false)
        spinner?.isEnabled = fpsValues.size > 1
    }

    private fun renderBitrate(s: StreamSettings) {
        val steps = (StreamSettings.MAX_BITRATE - StreamSettings.MIN_BITRATE) /
            StreamSettings.BITRATE_STEP
        bitrateSeek?.max = steps
        bitrateSeek?.progress = (s.bitrate - StreamSettings.MIN_BITRATE) / StreamSettings.BITRATE_STEP
        bitrateValue?.text = String.format("%.1f Mbps", s.bitrate / 1_000_000f)
        bitrateTouched = false
    }

    private fun renderZoom(s: StreamSettings, c: CameraCapabilities) {
        zoomSeek?.isEnabled = c.zoomMax > c.zoomMin
        zoomSeek?.progress = zoomToProgress(s.zoom, c)
        zoomValue?.text = s.zoomLabel()
        zoomTouched = false
    }

    private fun renderStabilization(s: StreamSettings) {
        val spinner = stabilizationSpinner
        val index = stabilizationValues.indexOf(s.stabilization)
        // 设备不支持时列表只有一个占位项，选中它即可，别去改设置（改了也下发不出去）
        stabilizationSelection = if (index >= 0) index else 0
        spinner?.setSelection(stabilizationSelection, false)
        spinner?.isEnabled = stabilizationValues.size > 1
    }

    private fun renderFocus(s: StreamSettings) {
        val spinner = focusSpinner
        val index = focusValues.indexOf(s.afMode)
        focusSelection = if (index >= 0) index else 0
        spinner?.setSelection(focusSelection, false)
        spinner?.isEnabled = focusValues.size > 1
    }

    private fun renderExposure(s: StreamSettings, c: CameraCapabilities) {
        val span = c.exposureSpan
        exposureSeek?.isEnabled = span > 0
        exposureSeek?.max = span.coerceAtLeast(0)
        exposureSeek?.progress = (s.exposureCompensation - c.exposureMin)
            .coerceIn(0, span.coerceAtLeast(0))
        exposureValue?.text = String.format("%+.1f EV", c.evOf(s.exposureCompensation))
        exposureTouched = false
    }

    private fun buildOptionLists(c: CameraCapabilities) {
        // 第 0 项恒为 null = 逻辑多摄。相机一颗物理镜头都没报（单摄机型）时列表就只剩它，
        // 面板上表现为「只有一项、点不动」，这正是事实。
        lensValues = listOf<String?>(null) + c.lenses.map { it.id }
        lensSpinner?.adapter = adapter(lensValues.map { lensLabel(it, c) })

        sizeValues = c.sizes
        resolutionSpinner?.adapter = adapter(sizeValues.map { sizeLabel(it) })

        fpsValues = c.fpsOptions
        fpsSpinner?.adapter = adapter(fpsValues.map { activity.getString(R.string.fps_value, it) })

        stabilizationValues = c.stabilizationModes
            .filter { it == CameraCapabilities.STABILIZATION_OFF || it == CameraCapabilities.STABILIZATION_ON }
            .ifEmpty { if (c.supportsStabilization) c.stabilizationModes else emptyList() }

        val stabLabels = if (stabilizationValues.isEmpty()) {
            listOf(activity.getString(R.string.settings_unsupported))
        } else {
            stabilizationValues.map { activity.getString(stabilizationLabel(it)) }
        }
        stabilizationSpinner?.adapter = adapter(stabLabels)

        focusValues = c.afModes
        val focusLabels = if (focusValues.isEmpty()) {
            listOf(activity.getString(R.string.settings_unsupported))
        } else {
            focusValues.map { activity.getString(focusLabel(it)) }
        }
        focusSpinner?.adapter = adapter(focusLabels)
    }

    private fun adapter(labels: List<String>) = ArrayAdapter(
        activity,
        android.R.layout.simple_spinner_item,
        labels,
    ).apply { setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item) }

    /**
     * 分辨率下拉项的标签，形如 `1920×1080 · 16:9`。
     *
     * 带上宽高比不是装饰：这台设备声明了 31 个尺寸，其中一大半是 4:3 的，
     * 光看数字很难一眼反应出选中之后预览会被 letterbox 成什么形状 —— 而那正是要在这里做的决定。
     */
    private fun sizeLabel(size: Size): String =
        activity.getString(R.string.resolution_value, size.width, size.height, aspectLabel(size))

    private fun aspectLabel(size: Size): String {
        if (size.width <= 0 || size.height <= 0) return "?"
        val g = gcd(size.width, size.height)
        val w = size.width / g
        val h = size.height / g
        // 16:9 / 4:3 这种小整数比一眼认得出；化简完还是大数的（如 20:11）改用小数更好读
        return if (w <= 32 && h <= 32) "$w:$h"
        else String.format("%.2f:1", size.width.toFloat() / size.height)
    }

    private tailrec fun gcd(a: Int, b: Int): Int = if (b == 0) a else gcd(b, a % b)

    private fun stabilizationLabel(mode: Int): Int = when (mode) {
        CameraCapabilities.STABILIZATION_OFF -> R.string.stab_off
        CameraCapabilities.STABILIZATION_ON -> R.string.stab_on
        else -> R.string.stab_preview
    }

    /**
     * 镜头下拉项的标签。`null` = 逻辑多摄。
     *
     * 物理镜头那侧直接用 [LensInfo.displayName]（「超广角 0.8×」这种）—— 名字是**手机算的**，
     * 因为「哪颗是超广角」得靠焦距和传感器尺寸才推得出来，是设备侧的知识。
     * PC 面板用的是同一个方法算出来的同一份 `lensInfo`，所以两端的名字天然一致。
     */
    private fun lensLabel(id: String?, c: CameraCapabilities): String {
        if (id == null) return activity.getString(R.string.lens_logical)
        return c.lenses.firstOrNull { it.id == id }?.displayName() ?: id
    }

    private fun focusLabel(mode: Int): Int = when (mode) {
        0 -> R.string.af_off
        1 -> R.string.af_auto
        2 -> R.string.af_macro
        3 -> R.string.af_video
        4 -> R.string.af_picture
        else -> R.string.af_edof
    }

    // ---- 提交 ----

    private fun scheduleApply(delayMs: Long = DEBOUNCE_MS) {
        if (suppress) return
        pending?.let { debounce.removeCallbacks(it) }
        val r = Runnable {
            pending = null
            commit()
        }
        pending = r
        debounce.postDelayed(r, delayMs)
    }

    private fun commit() {
        val base = current ?: return
        val c = caps ?: return

        // 位置没动 → 返回 -1，表示「用户没碰它」，原样保留 [base] 里的值。
        // 分辨率/帧率是冷参数，误提交一次就是一次 200–500ms 的黑屏重建，值得这层小心。
        val sizeIndex = pickedIndex(resolutionSpinner, sizeSelection, sizeValues.size)
        val fpsIndex = pickedIndex(fpsSpinner, fpsSelection, fpsValues.size)
        val size = sizeValues.getOrNull(sizeIndex)

        val lensIndex = pickedIndex(lensSpinner, lensSelection, lensValues.size)

        // 滑块同理，只是判据换成「用户拖过没有」—— 它的映射有损，不能无条件反读（见 [zoomTouched]）
        val next = base.copy(
            // ⚠️ physicalId 是**可空**的，所以这里不能写 `lensValues.getOrNull(i) ?: base.physicalId`：
            // 第 0 项的值本来就是 null（逻辑多摄），会被那个 `?:` 当成「没碰过」悄悄忽略掉，
            // 症状是**选回「逻辑摄像头」永远不生效**，而且下拉框看起来又是选中的（回灌把位置改回去了）。
            physicalId = if (lensIndex >= 0) lensValues[lensIndex] else base.physicalId,
            width = size?.width ?: base.width,
            height = size?.height ?: base.height,
            fps = fpsValues.getOrNull(fpsIndex) ?: base.fps,
            bitrate = if (bitrateTouched) bitrateOf(bitrateSeek?.progress ?: 0) else base.bitrate,
            zoom = if (zoomTouched) zoomOfProgress(zoomSeek?.progress ?: 0, c) else base.zoom,
            stabilization = pickedOf(
                spinner = stabilizationSpinner,
                renderedAt = stabilizationSelection,
                values = stabilizationValues,
                fallback = base.stabilization,
            ),
            afMode = pickedOf(
                spinner = focusSpinner,
                renderedAt = focusSelection,
                values = focusValues,
                fallback = base.afMode,
            ),
            exposureCompensation = if (exposureTouched) {
                c.exposureMin + (exposureSeek?.progress ?: 0)
            } else {
                base.exposureCompensation
            },
            // 和滑块/下拉框同一套：控件值不能无条件反读，位置没动就沿用 [base] 里的值
            hdr = if (hdrSwitch?.isChecked != hdrRendered) {
                hdrSwitch?.isChecked ?: base.hdr
            } else {
                base.hdr
            },
            mattingEnabled = if (mattingSwitch?.isChecked != mattingRendered) {
                mattingSwitch?.isChecked ?: base.mattingEnabled
            } else {
                base.mattingEnabled
            },
            mattingBackground = pickedValue(
                mattingBackgroundSpinner, mattingBackgroundSelection,
                backgroundValues, base.mattingBackground,
            ),
        )

        // 只在真的变了才发。控件回调在建立/刷新时也会响，这里挡掉绝大部分空转。
        if (next == base) return
        current = next
        // 记下用户的**意图**而不是回灌值 —— 回灌值要等设备表态之后才到，
        // 而那正是「要了但没给」需要被显示出来的时候
        hdrWanted = next.hdr
        onApply(next)
    }

    // ---- 控件值 ↔ 设置值的映射 ----

    private fun bitrateOf(progress: Int): Int =
        (StreamSettings.MIN_BITRATE + progress * StreamSettings.BITRATE_STEP)
            .coerceIn(StreamSettings.MIN_BITRATE, StreamSettings.MAX_BITRATE)

    /**
     * 下拉框的选中**下标**；位置和上次渲染的一样就返回 `-1`，意思是「用户没碰过它」。
     *
     * 这不是多余的小心：`setSelection` 的 `onItemSelected` 回调是**异步**投递的，
     * 真实值不在列表里时渲染会选中兜底的第 0 项，那次迟到回调就会把位置 0 当成用户操作，
     * 凭空提交一次改动。冷参数上这一下的代价是白黑屏 200–500ms。
     */
    private fun pickedIndex(spinner: Spinner?, renderedAt: Int, count: Int): Int {
        val position = spinner?.selectedItemPosition ?: renderedAt
        if (position == renderedAt) return -1
        return if (position in 0 until count) position else -1
    }

    /** 下拉框的选中值。用户没碰过（或位置越界）时原样返回 [fallback]。 */
    private fun pickedOf(
        spinner: Spinner?,
        renderedAt: Int,
        values: List<Int>,
        fallback: Int,
    ): Int = values.getOrNull(pickedIndex(spinner, renderedAt, values.size)) ?: fallback

    /** 和 [pickedOf] 同一套语义，只是取值不局限于 Int。 */
    private fun <T> pickedValue(
        spinner: Spinner?,
        renderedAt: Int,
        values: List<T>,
        fallback: T,
    ): T = values.getOrNull(pickedIndex(spinner, renderedAt, values.size)) ?: fallback

    /**
     * 变焦滑块是**平方映射**，不是线性的。
     *
     * 本机范围 0.7–10.0×，线性映射的话 1×–3× 这段（日常最常用的）只占滑块前 25%，
     * 拖一格就跳 0.09×；平方映射把这段拉开，长焦那头压缩 —— 人手对倍率的分辨本来就是对数的。
     */
    private fun zoomOfProgress(progress: Int, c: CameraCapabilities): Float {
        if (c.zoomMax <= c.zoomMin) return c.zoomMin
        val t = (progress.toFloat() / ZOOM_STEPS).coerceIn(0f, 1f)
        return c.zoomMin + (c.zoomMax - c.zoomMin) * t * t
    }

    private fun zoomToProgress(zoom: Float, c: CameraCapabilities): Int {
        if (c.zoomMax <= c.zoomMin) return 0
        val t = ((zoom - c.zoomMin) / (c.zoomMax - c.zoomMin)).coerceIn(0f, 1f)
        return Math.round(Math.sqrt(t.toDouble()) * ZOOM_STEPS).toInt()
    }

    /** SeekBar 回调里 `fromUser=false` 的是程序赋值，直接丢掉。 */
    private class SeekListener(private val onChanged: () -> Unit) :
        SeekBar.OnSeekBarChangeListener {
        override fun onProgressChanged(seekBar: SeekBar, progress: Int, fromUser: Boolean) {
            if (fromUser) onChanged()
        }

        override fun onStartTrackingTouch(seekBar: SeekBar) = Unit
        override fun onStopTrackingTouch(seekBar: SeekBar) = Unit
    }

    private class SpinnerListener(private val onChanged: () -> Unit) :
        AdapterView.OnItemSelectedListener {
        override fun onItemSelected(
            parent: AdapterView<*>?,
            view: android.view.View?,
            position: Int,
            id: Long,
        ) = onChanged()

        override fun onNothingSelected(parent: AdapterView<*>?) = Unit
    }
}
