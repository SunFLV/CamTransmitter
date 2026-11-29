package com.camtransmitter.pipeline

import android.content.Context
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.util.Log
import android.view.Surface
import com.camtransmitter.camera.Camera2Controller
import com.camtransmitter.camera.CameraSelection
import com.camtransmitter.camera.CaptureParams
import com.camtransmitter.encode.VideoCodec
import com.camtransmitter.encode.VideoEncoder
import com.camtransmitter.matting.MattingRenderer
import com.camtransmitter.record.RecordSource
import com.camtransmitter.record.RecordingStatus
import com.camtransmitter.record.VideoRecorder
import com.camtransmitter.settings.CameraCapabilities
import com.camtransmitter.settings.ChangeKind
import com.camtransmitter.settings.SettingsDiff
import com.camtransmitter.settings.SettingsStore
import com.camtransmitter.settings.StreamSettings
import com.camtransmitter.settings.UiPrefs
import com.camtransmitter.transport.ControlChannel
import com.camtransmitter.transport.ControlMessage
import com.camtransmitter.transport.EncoderConfig
import com.camtransmitter.transport.TcpServer
import com.camtransmitter.transport.rtmp.FlvTcpServer
import com.camtransmitter.transport.rtmp.LocalIpv4
import com.camtransmitter.transport.rtmp.RtmpServer
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit

/**
 * 流水线编排器：**唯一**持有「相机 / 编码器 / 服务器」的地方，也是设置的**唯一真相源**。
 *
 * 界面（以及将来的 PC 控制通道）都只做两件事：调 [apply] 表达意图，渲染 [Listener.onState]
 * 回灌的真实生效值。**从不乐观更新** —— 这正是「两边任一方改了都自动同步」能结构性成立的原因。
 *
 * 五条要守住的不变量：
 *
 * 1. **所有状态变更都串在一条 pipeline 线程上。** UI 线程和（将来的）控制通道读线程
 *    都会来改它，不串行就会有两处同时动 `camera`/`encoder`，必崩。
 * 2. **回调一律派发到主线程**，调用方不用自己再切线程。
 * 3. **停的时候必须停干净再返回。** `onDestroy` 里如果只是 post 出去就不管了，
 *    进程可能先一步走掉，相机设备不会被释放，下次启动直接
 *    `ERROR_CAMERA_IN_USE` —— 那种故障查起来很痛苦。所以 [stop] 是同步的。
 * 4. **重建绝不碰 [TcpServer]。** 协议要求「连接不断、PC 端不重连」，
 *    冷路径只停 camera + encoder（见 [attachLocked]）。
 * 5. **重建复用同一个预览面。** 预览面是 `SurfaceView`，只要它没被销毁，
 *    改尺寸只触发 `surfaceChanged`、`SurfaceView` 那个 `Surface` 本身不变
 *    （见 `MainActivity` 的日志），所以不需要重建预览面 —— 也就不需要那套轮询等新面的协调器。
 *    只有面真的被销毁（`surfaceDestroyed`）时才会换一个。
 *
 * **控制通道接进来之后多了一条不变量**：`server` 的字节流是两种客户端共用的，
 * 但控制消息（`evt:state` 这类 JSON）**只能发给协议客户端** —— 裸流客户端
 * （ffplay）收到一坨 JSON 会当成码流解，直接花屏。这道判断在 `TcpServer.sendControl` 里。
 *
 * 当前进度：HOT（码率/变焦/防抖/对焦/曝光）和 REBUILD（分辨率/帧率/HDR）已接，
 * 控制通道（`set` / `requestKeyframe`）已接。
 * SESSION（换物理镜头）会**明确拒绝**（回 `evt:state` 带 `ok:false`）。
 *
 * **`active` 里永远只有真实生效值。** 这条在接 HDR 之后变得更容易破 ——
 * 设备可能声明支持 10-bit 而编码器实际编不出来。所以 [attachLocked] 会把编码器
 * 实际起来的档位折回设置再交出来，调用方拿它写 `active`，而不是写自己请求的那份。
 */
class StreamPipeline(
    private val context: Context,
    private val listener: Listener,
) {

    /** 所有回调都在**主线程**上派发，调用方不需要自己再切线程。 */
    interface Listener {
        /**
         * 状态广播。**这是唯一的状态来源**，界面只渲染它。
         *
         * [running] 非 null = 流水线在跑，值是**真实生效值**（分辨率/帧率可能是协商后的、
         * 变焦可能被设备上限钳过）；null = 没在跑。
         *
         * [settings] **恒非 null**，没在跑时是用户意图。分开给两个参数，是因为
         * 「设置面板在空闲时也得能打开、能提前配好」—— 那时 [running] 是 null，
         * 但面板仍然需要一份可以渲染、可以改的初值。将来 PC 端的 `evt:state` 也是这个形状。
         *
         * [capabilities] 一旦读到就一直是同一份，直到换摄像头。
         */
        fun onState(
            running: StreamSettings?,
            settings: StreamSettings,
            capabilities: CameraCapabilities?,
        )

        /** 客户端连接状态变化；null 表示当前没有客户端。 */
        fun onClientChanged(label: String?)

        /**
         * RTMP 服务端状态变化（界面上的第二行）。
         *
         * [url] 为 null 表示没在监听或拿不到局域网地址；[hint] 非 null 时优先显示它
         * （端口被占、HDR 暂停、无 Wi-Fi 三种情况）。[viewers] 就是当前 `play` 着的连接数。
         *
         * **和 [onClientChanged] 分开**：PC 那条 TCP 链路和 RTMP 观看端是两批人，
         * 挤在一个回调里会让界面分不清「PC 连上了」和「OBS 连上了」。
         */
        fun onRtmpChanged(viewers: Int, url: String?, hint: String?)

        /**
         * 低延迟 OBS 出口（裸 FLV over TCP）的状态。**有默认实现** —— 老界面不重写也能编译。
         *
         * 和 RTMP 分开：这是第四条 sink，OBS 连的是 `tcp://`，不是 `rtmp://`。
         */
        fun onObsChanged(viewers: Int, url: String?, hint: String?) = Unit

        /**
         * 「保存视频到相册」的状态变化。
         *
         * 录制是**第三路 sink**，和 PC / RTMP 互不影响，所以单独一个回调 ——
         * 录制出错时 [RecordingStatus.error] 非 null，但流水线照跑，PC 那边一个字节都不少。
         */
        fun onRecordingChanged(status: RecordingStatus)

        /**
         * 出错了。
         *
         * **流水线保证随后一定会停干净**（紧接着会广播一次 `running = null` 的状态），
         * 所以实现里只要把 [message] 显示出来就行，不要自己去调 `stop()`。
         */
        fun onError(message: String)
    }

    companion object {
        private const val TAG = "StreamPipeline"

        /** 监听端口。手机是服务端，PC 连过来（USB 走 `adb forward`，Wi-Fi 直连）。 */
        const val PORT = 27183

        /**
         * RTMP 端口和路径。OBS/ffplay 填 `rtmp://<手机IP>:1935/live/cam`。
         *
         * 路径本身**不参与校验**：任何 app/stream 名都接受，服务器只有这一路流。
         * 留成有形状的地址只是为了让客户端按标准 URL 去解析。
         */
        const val RTMP_PORT = 1935
        const val RTMP_APP = "live"
        const val RTMP_STREAM = "cam"

        /**
         * OBS 低延迟出口：tcp://<手机IP>:27184，OBS 媒体源里输入格式填 `flv`。
         * 和 RTMP 端口分开是为了保留 RTMP 那条兼容路，两边可以同时用。
         */
        const val OBS_FLV_PORT = 27184

        /**
         * 等 [stopLocked] 跑完的上限。
         *
         * 预算：相机会话 ~100ms + 编码器 join ≤500ms + 录制收尾 ≤1.2s + RTMP join ≤1s。
         * 常规停止仍是几百毫秒；加到这个数只是为了不让「录着视频点停止」那一下被误判成超时。
         */
        private const val STOP_TIMEOUT_MS = 3000L

        /**
         * 停流水线时等录制线程收尾的上限。
         *
         * 队列最多 32 帧，正常几百毫秒就能写完最后一个样本并把 MP4 发布出去。
         * 超时也不阻塞：残留的 pending 行由下次启动的清理兜底（见 `MediaStoreVideoStore`）。
         */
        private const val RECORDER_STOP_WAIT_MS = 1200L

        /**
         * 会话配好之后等第一帧的上限。超了就当这个组合给不了。
         *
         * 3 秒是很有余量的：一次冷重建整个才 200–500ms，正常设备第一帧在这之内就出来了。
         * 之所以不给更大，是因为这条路径要盖住的正是「永远不出帧」——
         * 多等的每一秒，用户都对着一个绿着的「推流中」发呆。
         */
        private const val WATCHDOG_MS = 3000L
    }

    private val main = Handler(Looper.getMainLooper())

    /** 设置持久化。**只负责原样存取**，能力校验一律留给 `coerceInto`（见 [SettingsStore]）。 */
    private val store = SettingsStore(context)

    /** 抠像的硬件偏好 / 纯色 / 背景图。只在这台手机上用，不进协议（见 UiPrefs 类注释）。 */
    private val uiPrefs = UiPrefs(context)

    /** 抠像 GLES 中间层。生命周期和相机/编码器一起，重建时整只换掉。 */
    private var mattingRenderer: MattingRenderer? = null

    private var thread: HandlerThread? = null
    private var handler: Handler? = null

    /**
     * 当前编码器。
     *
     * **volatile 是必需的**：传输层每帧都要回查 [encoder] 的 codec 和 csd（见
     * [transportEvents] 里的 `currentCodec`），而那是编码器自己的 drain 线程。
     * 重建时这个字段在 pipeline 线程上被换掉，drain 线程要立刻看到新值。
     */
    @Volatile
    private var encoder: VideoEncoder? = null

    private var camera: Camera2Controller? = null

    /** 传输层。**只在 pipeline 线程上创建和销毁**，但控制通道的 reader 线程也会读它。 */
    @Volatile
    private var server: TcpServer? = null

    /**
     * RTMP 服务器。**和 [server] 同一个生命周期**：启动时建、停止时拆，
     * 重建（改分辨率/帧率/HDR）时**不碰** —— 观看端不该因为手机改了设置就重连。
     *
     * 它是附加出口：绑定失败（端口被占）只影响这一行状态，不能让整条流水线失败。
     */
    @Volatile
    private var rtmpServer: RtmpServer? = null

    /** 界面要显示的 RTMP 地址；没有局域网 IP 时为 null。 */
    @Volatile
    private var rtmpUrl: String? = null

    /** 非 null 时界面优先显示它（端口被占 / HDR 暂停 / 没有 Wi-Fi）。 */
    @Volatile
    private var rtmpHint: String? = null

    @Volatile
    private var rtmpViewers = 0

    /** OBS 低延迟出口（裸 FLV over TCP）。生命周期和 RTMP 一样，重建流时不断。 */
    @Volatile
    private var obsFlvServer: FlvTcpServer? = null

    @Volatile
    private var obsUrl: String? = null

    @Volatile
    private var obsHint: String? = null

    @Volatile
    private var obsViewers = 0

    /**
     * 相册录制器：编码器输出的**第三个** sink。
     *
     * 它只是附加出口 —— 为 null、或者出错自己退出，都只影响相册里那份文件，
     * 推流和 RTMP 一个字节都不受影响（和 [rtmpServer] 同一条原则）。
     *
     * volatile 是因为 `video-drain` 线程每帧都要读它。生命周期和 RTMP 一样：
     * 启动时建、停止时拆；**重建时不动** —— 录制线程自己发现格式变了会收段、
     * 等下一个关键帧开新文件。
     */
    @Volatile
    private var recorder: VideoRecorder? = null

    /** 用户意图：这次推流要保存到相册吗。空闲时也记住，下次启动直接沿用。 */
    @Volatile
    private var saveVideoRequested = false

    /** 当前屏幕旋转（`Surface.ROTATION_*`）。录制线程开每一段时读它算 MP4 的方向。 */
    @Volatile
    private var displayRotation = Surface.ROTATION_0

    /** 当前相机的方向信息，冷重建时更新。录制线程只在开段时读。 */
    @Volatile
    private var recordSource: RecordSource? = null

    /** 录制器代数号：旧录制器迟到的收尾状态不再上报（见 [onRecorderStatus]）。 */
    private var recorderSession = 0L

    /** 屏幕上那个预览面。冷重建复用它，理由见类注释第 5 条。 */
    private var previewSurface: Surface? = null

    /** 用户意图。没在跑的时候也会被记住，下次启动用它开局。 */
    @Volatile
    private var desired: StreamSettings? = null

    /** 真实生效值。null = 没在跑。 */
    @Volatile
    private var active: StreamSettings? = null

    /** 能力缓存。只读查询，可以在界面线程上取。 */
    @Volatile
    private var capsCache: CameraCapabilities? = null

    /**
     * [capsFor] 的单槽缓存：`(physicalId, 那张交集表)`。
     *
     * 只在锁了物理镜头时用得上。缓存是必要的，不是优化：[converge] 在**每一次**热更新上都会跑
     * （拖一次变焦滑块就是七八次），而每次去问一遍物理镜头的 characteristics 是一次 binder 往返。
     * 单槽够用 —— 用户一次只锁一颗镜头，来回换两次才多问一次。
     */
    @Volatile
    private var lensCapsCache: Pair<String, CameraCapabilities>? = null

    /**
     * HDR 在**运行期**被证伪了。
     *
     * 相机声明支持 HLG10（所以 [CameraCapabilities.supportsHdr] 是 true、开关会显示出来），
     * 但编码器实际配不起来。这种情况下每次请求都要真跑一遍重建再退回 SDR ——
     * 那是 200–500ms 的代价，而且是**每次**。
     *
     * 声明和能力不一致是设备的问题，我们无法提前查出来（Codec2 组件的 profile 是运行时上报的）。
     * 能做的就是失败一次就记住，之后一律按 SDR 收敛 —— 别再让用户为同一件事反复黑屏。
     */
    @Volatile
    private var hdrBroken = false

    /**
     * 编码器**真的**编出来的帧数。看门狗就靠它。
     *
     * 在传给 [VideoEncoder] 的那个回调里自增（见 [attachLocked]），
     * 所以 `VideoEncoder` 不必为了报数多开一个接口。
     *
     * 为什么需要「出了多少帧」这个计数：**会话配起来了不等于有画面。**
     * 真机上出现过 `createCaptureSession` 成功、`setRepeatingRequest` 也提交了，
     * 然后相机 HAL 一个 buffer 都不给的情况 —— 相机会话的 `onConfigured` 不会超时，
     * 界面上「推流中」一直绿着，而外面一个字节都没有。
     */
    @Volatile
    private var framesOut = 0L

    /**
     * 看门狗的代数号。**每次 attach 和每次停止都 +1**，看门狗的延迟检查只有代数号
     * 还对得上才作数。没有它会有两个假阳性：
     * - 重建之后，上一次那个检查会拿着过期的基线把新会话误判成「没出帧」；
     * - 刚启动就手动停掉，几秒后还会冒出一条「一帧都没出」的错误。
     */
    private var attachGeneration = 0L

    val isRunning: Boolean get() = camera != null || encoder != null || server != null

    /** 当前生效的设置；没在跑时为 null。供界面在打开面板前取初值。 */
    val currentSettings: StreamSettings? get() = active ?: desired

    init {
        // 上次那一套。**必须在这里（构造期）读**，不能等到 prepare()：
        // prepare 只在 `desired == null` 时才填默认值，晚读一步就会被默认值顶掉。
        //
        // 时序上安全：这个 `init` 排在 `desired` 声明之后，而且此刻还没有线程能改它 ——
        // pipeline 线程要等 ensureHandler() 才起。
        val saved = store.load()
        if (saved != null) {
            desired = saved
            Log.i(
                TAG,
                "读回上次的设置：${saved.width}x${saved.height}@${saved.fps} " +
                    "${saved.bitrate / 1000}kbps hdr=${saved.hdr} 摄像头=${saved.cameraId}",
            )
        }
    }

    /**
     * 把「这一份编码器实例」的配置打成一个不可变快照。
     *
     * **同一个实例只读一次**：重建时 `encoder` 字段在 pipeline 线程上被换掉，
     * 而 drain 线程正在逐帧回查。分几次读的话，中间可能正好跨过一次重建，
     * 拼出「旧编码器的 SPS/PPS + 新编码器的格式」。尺寸同理**不读 `active`** ——
     * 重建期间 `active` 还是上一代，会把旧尺寸写进 RTMP 的 onMetaData。
     *
     * TCP / RTMP / 相册录制三个消费方共用这一份实现，纪律不会漂移。
     */
    private fun configOf(e: VideoEncoder): EncoderConfig {
        val s = e.appliedSettings
        return EncoderConfig(
            csd = e.csd,
            codec = e.appliedCodec,
            width = s.width,
            height = s.height,
            fps = s.fps,
            bitrate = s.bitrate,
            hdr = e.appliedHdr,
            csdChunks = e.csdChunks,
            mediaFormat = e.outputFormat,
        )
    }

    /**
     * 传输层向上要的回调。
     *
     * ⚠️ 这些方法跑在**传输层自己的线程**上（accept / reader），不是 pipeline 线程。
     * 所以这里只做两件事：写状态的动作一律 post 到 pipeline 线程；读状态的查询必须线程安全。
     */
    private val transportEvents = object : TcpServer.Events {

        override fun onClientChanged(mode: TcpServer.Mode?, label: String?) {
            main.post { listener.onClientChanged(label) }

            if (mode != TcpServer.Mode.PROTOCOL) return

            // 协议客户端刚接入：把能力表和当前状态补一遍。
            //
            // 握手包里其实已经带了这两样，但握手也可能发生在**能力还没读出来**的时候
            // （比如 PC 在 App 刚起来时就连上），那时 handshakeJson 只能给 caps:null。
            // 这里无条件再发一次，PC 端就不必处理「握手没带 caps」这条分支 ——
            // 少一条只在特定时序下才复现的路径。
            onPipelineThread {
                capsCache?.let { server?.sendControl(ControlChannel.capsEvent(it)) }
                broadcastState()
            }
        }

        override fun onControl(message: ControlMessage) {
            // 在 reader 线程上直接调 apply 是安全的：apply 自己会 post 到 pipeline 线程。
            // 这正是类注释里不变量 1「所有状态变更串在一条线程上」的意义 ——
            // 控制通道不需要自己那套串行机制，它复用流水线已有的那条。
            when (message) {
                is ControlMessage.Set -> onSetCommand(message)

                is ControlMessage.RequestKeyFrame -> onPipelineThread {
                    encoder?.requestKeyFrame()
                    // 没有状态变化也要回一条，好让「每条 cmd 恰好换回一条 evt:state」
                    // 这个契约对 PC 端成立 —— 它不必为 requestKeyframe 写特例。
                    broadcastState(seq = message.seq)
                }

                is ControlMessage.Unknown -> server?.sendControl(
                    ControlChannel.errorEvent(
                        message.seq,
                        "UNKNOWN_CMD",
                        "不认识的命令：${message.cmd}",
                    ),
                )

                is ControlMessage.Invalid -> server?.sendControl(
                    ControlChannel.errorEvent(message.seq, "BAD_REQUEST", message.detail),
                )
            }
        }

        // 握手包里的 codec 是 PC **开播前**选解码器的依据。没在跑时给 H.264（基线）。
        override fun handshakeJson(): String = ControlChannel.handshakeJson(
            settings = currentSettings,
            caps = capsCache,
            codec = encoder?.appliedCodec ?: VideoCodec.H264,
        )

        // 每帧都被调用（编码器的 drain 线程）。快照纪律见 [configOf]。
        override fun currentConfig(): EncoderConfig =
            encoder?.let { configOf(it) } ?: EncoderConfig.EMPTY

        override fun requestKeyFrame() {
            // PC 刚接上，立刻要一个 IDR。否则 PC 要等到下一个周期性关键帧（I 帧间隔 1 秒）
            // 才能解码，这期间只能拿到引用 SPS/PPS 的 P 帧，解码器会一路报
            // non-existing PPS 0 referenced 直到 IDR 到来。
            // 协议模式下紧接着还会补发一个 type=1 配置包，所以这一下同时解决配置和 IDR。
            encoder?.requestKeyFrame()
        }
    }

    /**
     * RTMP 服务器向上要的回调。同样跑在**传输层线程**上（accept / 每客户端读线程 / 编码器 drain 线程）。
     *
     * `currentConfig()` 每帧被调用一次，必须是纯读：只取 volatile 字段和不可变对象。
     */
    private val rtmpEvents = object : RtmpServer.Events {

        override fun currentConfig(): EncoderConfig =
            encoder?.let { configOf(it) } ?: EncoderConfig.EMPTY

        override fun requestKeyFrame() {
            encoder?.requestKeyFrame()
        }

        override fun onViewersChanged(count: Int) {
            rtmpViewers = count
            main.post { listener.onRtmpChanged(count, rtmpUrl, rtmpHint) }
        }

        override fun onCodecSupported(supported: Boolean) {
            // HDR 走 HEVC，RTMP 的 codec id 7 装不下它。**不发**，界面说清楚原因。
            rtmpHint = if (supported) null else "HDR/HEVC 模式下已暂停，关掉 HDR 后自动恢复"
            main.post { listener.onRtmpChanged(rtmpViewers, rtmpUrl, rtmpHint) }
        }
    }

    /** OBS 低延迟出口的回调。同样跑在传输层线程上，只做取值 + 切主线程。 */
    private val obsFlvEvents = object : FlvTcpServer.Events {
        override fun currentConfig(): EncoderConfig =
            encoder?.let { configOf(it) } ?: EncoderConfig.EMPTY

        override fun requestKeyFrame() {
            encoder?.requestKeyFrame()
        }

        override fun onViewersChanged(count: Int) {
            obsViewers = count
            main.post { listener.onObsChanged(count, obsUrl, obsHint) }
        }
    }

    /**
     * 处理 PC 发来的 `set`。
     *
     * 拿不到基准值的两种情况都必须给 PC 一个明确答复，**不能静默丢弃** ——
     * 静默的话 PC 面板会一直显示它刚设的值，而手机上根本没生效，两边就此长期不一致。
     */
    private fun onSetCommand(message: ControlMessage.Set) {
        if (message.patch.isEmpty) {
            // 空补丁也算一条合法意图，照常回一条状态，免得 PC 以为丢包了在等超时
            onPipelineThread { broadcastState(seq = message.seq) }
            return
        }

        val base = currentSettings
        if (base == null) {
            server?.sendControl(
                ControlChannel.errorEvent(message.seq, "NOT_READY", "手机端还没读到设备能力，稍后再试"),
            )
            return
        }

        apply(message.patch.applyTo(base), message.seq)
    }

    /**
     * 把一份请求收敛到「本设备真正给得了的」范围。
     *
     * 两件事叠在一起：能力表的协商（尺寸/帧率/变焦/HDR 声明），
     * 以及一条**运行期**结论 —— [hdrBroken] 之后 HDR 一律落回 false。
     *
     * 后者是必要的：设备声明支持 HLG10 而编码器编不出来时，`coerceInto` 每次都放行 `hdr=true`，
     * 于是每次请求都要真跑一遍 200–500ms 的重建再退回 SDR。声明和能力不一致只能运行时发现，
     * 所以也只能运行时记住。
     */
    private fun converge(s: StreamSettings): StreamSettings {
        val coerced = capsFor(s)?.coerceInto(s) ?: s
        // 手机端抠像走 GLES 中间面，HLG10 的输入面要声明动态范围，而 GLES 绘进那张面
        // 出来的颜色没人保证。v1 直接收敛成 SDR：宁可少一档 HDR，也不要一条标签撒谎的码流。
        val noHdr = hdrBroken || coerced.mattingEnabled
        return if (noHdr) coerced.copy(hdr = false) else coerced
    }

    /**
     * 「这份设置**真正会用在会话上**的能力表」。
     *
     * 锁着物理镜头时它**不等于** [capsCache]，这是 [SettingsDiff] 类注释点名的那个坑的解法：
     * 会话仍然建在**逻辑摄像头**上（`physicalId` 只是通过 `setPhysicalCameraId` 说「输出从哪颗镜头出」），
     * 所以那个输出面必须逻辑相机和那颗物理镜头**都**支持 —— 只按逻辑相机的表协商，
     * 遇到「超广角做不了 4K」就会一路协商通过，然后在 `createCaptureSession` 那里静默失败
     * （`onConfigureFailed` 不给原因，用户只看到一句「配置失败」）。
     *
     * 所以**尺寸和帧率取交集**，其余项（变焦/对焦/防抖/曝光/HDR）仍以逻辑相机为准 ——
     * 请求是提交给逻辑会话的，拿物理镜头的档位去钳会钳错。
     *
     * 枚举不出来（存档里的 `physicalId` 在这台设备上不存在）时返回 null，调用方回落到
     * [capsCache]：让会话去报错，好过在这里悄悄替用户改分辨率。
     */
    private fun capsFor(s: StreamSettings): CameraCapabilities? {
        val base = capsCache ?: return null
        val pid = s.physicalId ?: return base

        lensCapsCache?.let { if (it.first == pid) return it.second }

        return try {
            val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
            // 物理镜头 id 通常不在 getCameraIdList() 里，但 getCameraCharacteristics 接受它
            val lens = CameraSelection.enumerate(manager, pid)
            val merged = base.copy(
                sizes = base.sizes.filter { sz -> lens.sizes.contains(sz) },
                fpsRanges = base.fpsRanges.filter { r -> lens.fpsRanges.contains(r) },
            )
            Log.i(
                TAG,
                "锁定镜头 $pid 的能力表：尺寸 ${base.sizes.size} -> ${merged.sizes.size} 档，" +
                    "帧率区间 ${base.fpsRanges.size} -> ${merged.fpsRanges.size} 档（取交集）",
            )
            lensCapsCache = pid to merged
            merged
        } catch (e: Exception) {
            Log.w(TAG, "枚举物理镜头 $pid 失败，按逻辑相机的表协商：${e.message}")
            null
        }
    }

    /**
     * 读一次设备能力。**只读**，不打开相机，可以在界面线程上直接调。
     *
     * 结果会缓存 —— 换摄像头之前它不会变。缓存由 [startLocked] 负责刷新。
     *
     * 返回值是**当前这份设置真正会用到的那张表**（见 [capsFor]）：锁了物理镜头时它是
     * 逻辑相机和那颗镜头的交集，于是面板列出的尺寸/帧率就是**选中了真能用**的那些 ——
     * 否则用户会看到一堆「选了就被静默降级」的选项，而那正是最难查的一类设置问题。
     */
    fun capabilities(): CameraCapabilities? {
        if (capsCache == null) {
            val id = desired?.cameraId ?: return null
            try {
                val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
                capsCache = CameraSelection.enumerate(manager, id)
            } catch (e: Exception) {
                Log.w(TAG, "读取设备能力失败：${e.message}")
                return null
            }
        }
        val s = currentSettings ?: return capsCache
        return capsFor(s) ?: capsCache
    }

    /**
     * 预热：枚举一次能力、补齐用户意图，然后广播一次。**不打开相机、不监听端口。**
     *
     * 界面在 `onCreate` 里调它。存在的理由是**空闲时也要能调设置** —— 面板需要一张能力表
     * 来填下拉框，而这张表以前只有启动流水线时才读得到，于是没启动就进不去设置。
     *
     * 顺带把 `desired` 补齐，这样 [start] 之前就有一份完整的、已经收敛过的设置。
     */
    fun prepare() {
        onPipelineThread { prepareLocked() }
    }

    private fun prepareLocked() {
        if (capsCache != null) return

        val manager = try {
            context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
        } catch (e: Exception) {
            Log.w(TAG, "取不到 CameraManager，设置面板将不可用：${e.message}")
            return
        }

        // 存档里的 cameraId 可能在这台设备上根本不存在（换过手机，或者相机列表变了）。
        // 拿它 enumerate 会抛异常，于是设置面板整个打不开 —— 而用户唯一的自救手段
        // 恰恰就是这个面板。所以认不出来就丢掉存档、回到默认摄像头，不让面板锁死。
        val fromSaved = desired?.let { saved ->
            try {
                CameraSelection.enumerate(manager, saved.cameraId)
            } catch (e: Exception) {
                Log.w(TAG, "存档里的摄像头 ${saved.cameraId} 在这台设备上不可用，回到默认：${e.message}")
                desired = null
                null
            }
        }

        val caps: CameraCapabilities
        if (fromSaved != null) {
            caps = fromSaved
        } else {
            val id = CameraSelection.findDefaultCameraId(manager)
            if (id == null) {
                Log.w(TAG, "设备上没有可用摄像头，跳过能力预热")
                return
            }
            caps = try {
                CameraSelection.enumerate(manager, id)
            } catch (e: Exception) {
                Log.w(TAG, "枚举默认摄像头失败，设置面板将不可用：${e.message}")
                return
            }
        }

        capsCache = caps
        if (desired == null) desired = caps.defaultSettings()
        broadcastState()
    }

    fun start(previewSurface: Surface) {
        onPipelineThread { startLocked(previewSurface) }
    }

    /**
     * 表达新的设置意图。
     *
     * 必须串到 pipeline 线程上：界面主线程和控制通道读线程都会调它，
     * 不串行就会有两个重建交叉、把会话和编码器搅在一起。
     *
     * @param seq 这条意图的 PC 侧序号；手机界面自己改的传 null。会原样回显在
     *            `evt:state` 里，让 PC 能把自己那条意图和随后的广播对上。
     */
    fun apply(newSettings: StreamSettings, seq: Long? = null) {
        onPipelineThread { applyLocked(newSettings, seq) }
    }

    /**
     * 表达「保存视频到相册」的意图。
     *
     * 空闲时只记住，下次 [start] 沿用；运行中开启/关闭立即生效。
     * 串到 pipeline 线程的理由和 [apply] 一样：不能在相机/编码器正在被换的时候插进来。
     *
     * **这个开关不进 `StreamSettings`**：存相册是这台手机自己的事，PC 既不知道也不关心。
     */
    fun setSaveVideo(enabled: Boolean) {
        onPipelineThread { setSaveVideoLocked(enabled) }
    }

    /**
     * 本机抠像偏好（推理硬件 / 纯色 / 背景图）变了。
     *
     * 这些值不进 `StreamSettings`，所以不会触发 `apply` 的状态广播；
     * 但合成器每帧都从自己的配置里读，得有人把它推下去。只改运行中的实例，
     * 空闲时什么都不做 —— 下次 [startLocked] 建渲染器时会自己读 [uiPrefs]。
     */
    fun refreshMattingConfig() {
        onPipelineThread {
            val s = active ?: return@onPipelineThread
            mattingRenderer?.updateConfig(s)
        }
    }

    /**
     * 屏幕旋转（`Surface.ROTATION_*`），录制线程开每一段时用它算 MP4 的方向元数据。
     *
     * 不串线程：只是一次 volatile 写入，和流水线状态互不依赖。
     * **只影响相册里那个文件的播放姿态**，和 PC 端「画面旋转」是两套设置，不要合并。
     */
    fun setDisplayRotation(rotation: Int) {
        displayRotation = rotation
    }

    /**
     * 停止，**并等到真的停干净**再返回。
     *
     * 调用方可能是主线程（`onDestroy` / 点按钮），也可能是流水线线程自己（出错收尾）。
     * 后者会死等自己，所以要先判断。
     */
    fun stop() {
        val h = handler
        if (h == null) {
            // 从没启动过，没什么可停的。仍然派发一次，免得调用方的状态卡住。
            broadcastState()
            return
        }

        if (Looper.myLooper() == h.looper) {
            stopLocked()
            return
        }

        val done = CountDownLatch(1)
        h.post {
            try {
                stopLocked()
            } finally {
                done.countDown()
            }
        }
        try {
            if (!done.await(STOP_TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
                Log.w(TAG, "等待流水线停止超时（${STOP_TIMEOUT_MS}ms）")
            }
        } catch (e: InterruptedException) {
            Thread.currentThread().interrupt()
        }
    }

    // ---- 以下都跑在 pipeline 线程上 ----

    private fun onPipelineThread(block: () -> Unit) {
        ensureHandler().post(block)
    }

    private fun ensureHandler(): Handler {
        handler?.let { return it }
        val t = HandlerThread("pipeline").apply { start() }
        thread = t
        return Handler(t.looper).also { handler = it }
    }

    private fun startLocked(surface: Surface) {
        if (isRunning) {
            Log.i(TAG, "已经在跑了，忽略重复的 start")
            return
        }

        try {
            previewSurface = surface

            val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
            val picked = CameraSelection.pickDefault(manager)
            if (picked == null) {
                fail("这台设备没有任何摄像头")
                return
            }

            val caps = CameraSelection.enumerate(manager, picked.cameraId)
            capsCache = caps

            // 用户上次留下的意图优先，但一律收敛到设备真给得了的范围。
            // 走 [capsFor] 而不是直接 caps：存档里可能锁着某颗物理镜头，
            // 而它的尺寸上限未必和逻辑相机一样（见那个方法的注释）
            val intent = desired ?: caps.defaultSettings()
            val effective = (capsFor(intent) ?: caps).coerceInto(intent)

            // 传输层先起来，这样 PC 可以先连上等着，第一帧一到就能看到画面。
            // **从头到尾只有这一处创建 TcpServer** —— 重建时会复用它。
            val srv = TcpServer(PORT, transportEvents)
            srv.start()
            server = srv

            // RTMP 是**附加出口**：端口绑不上（被占用、被别的 App 占着）只影响界面那一行，
            // 不能让异常冒到外层 try —— 那会把相机和 PC 链路一起收掉。
            //
            // 和 TcpServer 一样，**只有这一处创建**；重建时它会继续活着。
            startRtmpLocked()
            // OBS 低延迟出口。和 RTMP 一样是附加出口：绑不上端口也不影响 PC 主链路。
            startObsFlvLocked()

            // 相册录制也是附加出口：起不来只回灌一条错误，绝不能让异常冒到外层 try。
            if (saveVideoRequested) startRecorderLocked()

            // 回来的可能是 effective 的降级版（HDR 没配起来就折成 SDR）
            val applied = attachLocked(effective, srv, "启动") ?: return

            active = applied
            desired = applied
            Log.i(TAG, "流水线已启动 6/6：摄像头=${applied.cameraId} 端口=$PORT")
            broadcastState()
        } catch (e: Exception) {
            Log.e(TAG, "启动失败", e)
            fail("启动失败：${e.message}")
        }
    }

    /**
     * 起 RTMP 监听。**失败只降级，不抛** —— 这个函数被 [startLocked] 的 try 包着，
     * 往上抛会把相机和 PC 链路一起收掉，而 RTMP 只是一条附加出口。
     */
    private fun startRtmpLocked() {
        try {
            val rtmp = RtmpServer(RTMP_PORT, rtmpEvents)
            rtmp.start()
            rtmpServer = rtmp

            val ip = LocalIpv4.firstWifiOrSiteLocal()
            rtmpUrl = ip?.let { "rtmp://$it:$RTMP_PORT/$RTMP_APP/$RTMP_STREAM" }
            rtmpHint = if (ip == null) {
                // USB 用户走 adb forward；reverse 会让 adbd 占住手机的 1935，App 反而绑不上
                "没有局域网地址，可改用 adb forward tcp:$RTMP_PORT tcp:$RTMP_PORT"
            } else {
                null
            }
            Log.i(TAG, "RTMP 已监听 0.0.0.0:$RTMP_PORT，地址 ${rtmpUrl ?: "（无局域网 IP）"}")
        } catch (e: Exception) {
            Log.e(TAG, "RTMP 监听 $RTMP_PORT 失败，PC 那条路继续：${e.message}")
            rtmpServer = null
            rtmpUrl = null
            rtmpHint = "端口 $RTMP_PORT 被占用，PC 那条路不受影响"
        }

        rtmpViewers = 0
        main.post { listener.onRtmpChanged(0, rtmpUrl, rtmpHint) }
    }

    /**
     * 起 OBS 低延迟 FLV over TCP 出口。失败同样只降级，不抛。
     *
     * 这个出口存在的唯一理由就是 OBS 的 RTMP 媒体源默认缓冲太大：
     * 裸 FLV over TCP + OBS 媒体源 `fflags=nobuffer` 能把接收侧缓冲压到接近零。
     */
    private fun startObsFlvLocked() {
        try {
            val flv = FlvTcpServer(OBS_FLV_PORT, obsFlvEvents)
            flv.start()
            obsFlvServer = flv
            val ip = LocalIpv4.firstWifiOrSiteLocal()
            obsUrl = ip?.let { "tcp://$it:$OBS_FLV_PORT" }
            obsHint = if (ip == null) {
                "没有局域网地址，可改用 adb forward tcp:$OBS_FLV_PORT tcp:$OBS_FLV_PORT"
            } else {
                null
            }
            Log.i(TAG, "OBS 低延迟出口已监听 0.0.0.0:$OBS_FLV_PORT，地址 ${obsUrl ?: "（无局域网 IP）"}")
        } catch (e: Exception) {
            Log.e(TAG, "OBS FLV 出口监听 $OBS_FLV_PORT 失败：${e.message}")
            obsFlvServer = null
            obsUrl = null
            obsHint = "OBS 低延迟端口 $OBS_FLV_PORT 被占用"
        }
        obsViewers = 0
        main.post { listener.onObsChanged(0, obsUrl, obsHint) }
    }

    /**
     * 用户的「保存视频」意图。跑在 pipeline 线程上。
     *
     * - 空闲：只记住，下次 [startLocked] 建完编码器之前就把它起来。
     * - 运行中打开：立刻建录制器，并要一个 IDR（否则要等最多 1 秒的周期关键帧）。
     * - 关闭：`stopAsync` 就返回，让录制线程自己把最后一个文件写完、发布 ——
     *   不能卡 pipeline 线程，推流还在跑。
     */
    private fun setSaveVideoLocked(enabled: Boolean) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) {
            if (enabled) Log.w(TAG, "API ${Build.VERSION.SDK_INT} < 29，保存视频不可用")
            return
        }
        if (saveVideoRequested == enabled && (!enabled || recorder != null)) return

        saveVideoRequested = enabled
        if (enabled) {
            Log.i(TAG, "保存视频：开")
            if (active != null) startRecorderLocked()
        } else {
            Log.i(TAG, "保存视频：关")
            val r = recorder
            recorder = null
            recorderSession++
            r?.stopAsync()
        }
    }

    /**
     * 建录制器。**失败只降级**：录制是附加出口，起不来最多是相册里没有文件，
     * 推流、RTMP、PC 全部照常。
     */
    private fun startRecorderLocked() {
        if (recorder != null) return
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return

        val session = ++recorderSession
        try {
            val r = VideoRecorder(
                context = context.applicationContext,
                source = { recordSource },
                displayRotation = { displayRotation },
                listener = { status -> onRecorderStatus(session, status) },
            )
            r.start()
            recorder = r
            // 用户按下开关后最多等 1 秒才开始录太迟钝了；这一下同时解决「从 IDR 开段」。
            encoder?.requestKeyFrame()
            Log.i(TAG, "录制器已启动")
        } catch (e: Exception) {
            Log.e(TAG, "录制器起不来：${e.message}", e)
            main.post {
                listener.onRecordingChanged(
                    RecordingStatus(false, false, null, 0, 0, "录制器起不来：${e.message}"),
                )
            }
        }
    }

    /**
     * 录制线程的状态回调（跑在 `"video-record"` 上）。
     *
     * 旧录制器的迟到状态必须丢掉：用户快速关了又开时，旧线程最后那条「已停止」
     * 会把新会话的「保存中」覆盖掉。用 [recorderSession] 对齐。
     *
     * 出现 `error` 说明录制线程已经自己退出：这里只清引用和意图，**muxer 只归录制线程管**。
     */
    private fun onRecorderStatus(session: Long, status: RecordingStatus) {
        if (session != recorderSession) return
        main.post { listener.onRecordingChanged(status) }
        if (status.error == null) return

        onPipelineThread {
            if (session == recorderSession) {
                recorder = null
                saveVideoRequested = false
                recorderSession++
            }
        }
    }

    /**
     * 应用一份新的设置意图。
     *
     * 三条短路，缺一不可：
     * - 没在跑：只记住意图，下次启动用它开局。
     * - 和当前完全一样：直接回广播。**这条是回环保护** —— 界面收到回灌值后会再渲染一遍控件，
     *   没有它就会自己触发自己。
     * - **协商之后**才一样：设备给不了请求的值（比如只支持 25fps 时选 24），真实生效值没变。
     *   这一步要在协商**之后**比，否则每次选 24 都会白重建一遍。
     */
    private fun applyLocked(newSettings: StreamSettings, seq: Long? = null) {
        val old = active
        val wanted = converge(newSettings)

        // physicalId 的合法性要在**空闲那条短路之前**判：空闲时也要挡住坏值，
        // 否则它会一路存进 desired 和存档，下次一按「开始」就在 setPhysicalCameraId 那里炸。
        //
        // 什么情况会坏：存档是**另一台手机**留下的，或者这颗镜头被系统拿掉了 ——
        // [com.camtransmitter.pipeline.StreamPipeline.prepareLocked] 对 cameraId 已经有同款处理，
        // 这是它在 physicalId 上的对应物。
        val badLens = wanted.physicalId
            ?.takeIf { pid -> capsCache?.physicalIds?.none { it == pid } == true }
        if (badLens != null) {
            val reason = "这台设备上没有物理镜头 $badLens"
            Log.w(TAG, "$reason，已忽略（可选：${capsCache?.physicalIds ?: emptyList()}）")
            broadcastState(seq = seq, ok = false, reason = reason)
            return
        }

        if (old == null) {
            // 空闲时也要收敛：面板照常显示「设备真正会用的值」，用户提前把参数配好，
            // 一按开始就是他要的那一套，不用先启动再改。
            desired = wanted
            broadcastState(seq = seq)
            return
        }

        if (wanted == old) {
            // 记住**真实生效值**而不是用户那次够不着的请求，否则下次启动又去试一遍。
            // ok 仍然是 true：这不是「拒绝」，是「照做了，但设备给的就是这个值」——
            // 比如要 24fps 而设备只有 25，回灌 25 且 ok:true 才是诚实的。
            desired = old
            broadcastState(seq = seq)
            return
        }

        when (SettingsDiff.worst(SettingsDiff.classify(old, wanted))) {
            null -> broadcastState(seq = seq)

            ChangeKind.HOT -> {
                applyHotLocked(old, wanted)
                broadcastState(seq = seq)
            }

            ChangeKind.REBUILD -> {
                // 失败时 attachLocked 已经走过 fail()，那边会把「已停」的状态广播出去，
                // 这里不能再补一条，否则 PC 会连着收到两条含义不同的 state。
                if (rebuildLocked(old, wanted)) broadcastState(seq = seq)
            }

            // 换摄像头 / 换物理镜头。`setPhysicalCameraId` 只在建会话时生效，所以没有热路径，
            // 只能重建 —— 这正是用户选的那条「先只加控件，**重开流水线生效**」。
            //
            // 走的是和改分辨率**完全同一条** [rebuildLocked]：TCP 连接不动、PC 不重连、
            // 黑 200–500ms。用户对改分辨率的这个代价已经有预期了，换镜头复用同一套行为，
            // 不引入第二种「重建」的手感。
            //
            // 尺寸已经由 [converge] → [capsFor] 按目标镜头协商过了，所以这里不需要再管
            // 「分辨率被静默降级」那件事：真的被钳下去了的话，[SettingsDiff.classify] 会
            // 同时给出 REBUILD，[worst] 已经把我们送到这个分支，而且 wanted 里带的就是协商值。
            ChangeKind.SESSION -> {
                Log.i(
                    TAG,
                    "换镜头，冷重建会话：${old.cameraId}/${old.physicalId} -> " +
                        "${wanted.cameraId}/${wanted.physicalId}（TCP 连接不动）",
                )
                if (rebuildLocked(old, wanted)) broadcastState(seq = seq)
            }
        }
    }

    /**
     * HOT 档：只下发参数，不碰会话、不碰编码器实例、不碰 TCP 连接。
     *
     * 这里把 [wanted] 直接记成 active 是**有意的乐观更新**，但不是「没确认就宣称成功」：
     * [Camera2Controller.updateParams] 走的是 `setRepeatingRequest`，参数已按设备能力钳过，
     * 唯一可能的失败是相机被别的应用抢走 —— 那种情况下 [Camera2Controller] 会回调 onError，
     * 整条流水线随即收掉，界面显示的「生效值」也跟着消失。不存在「显示了但实际没生效还一直显示」。
     */
    private fun applyHotLocked(old: StreamSettings, wanted: StreamSettings) {
        if (old.bitrate != wanted.bitrate) {
            encoder?.setBitrate(wanted.bitrate)
        }

        val paramsChanged = old.zoom != wanted.zoom ||
            old.stabilization != wanted.stabilization ||
            old.afMode != wanted.afMode ||
            old.exposureCompensation != wanted.exposureCompensation
        if (paramsChanged) {
            camera?.updateParams(captureParamsOf(wanted))
        }

        // 背景切换不重建：合成器每帧读配置，下一帧就换。
        if (old.mattingBackground != wanted.mattingBackground) {
            mattingRenderer?.updateConfig(wanted)
        }

        active = wanted
        desired = wanted

        Log.i(
            TAG,
            "热更新：码率=${wanted.bitrate / 1000}kbps 变焦=${wanted.zoom} " +
                "防抖=${wanted.stabilization} 对焦=${wanted.afMode} EV档=${wanted.exposureCompensation}",
        )
    }

    /**
     * REBUILD 档：分辨率/帧率变了，编码器的输入面尺寸就变了，只能连编码器一起换。
     *
     * **`server` 全程不碰** —— 这是协议里「连接不断、PC 端不重连」那条不变量。
     * 冷路径只停 camera + encoder，具体见 [attachLocked]。
     */
    private fun rebuildLocked(old: StreamSettings, wanted: StreamSettings): Boolean {
        val srv = server
        if (srv == null) {
            Log.w(TAG, "传输层不在，重建中止")
            return false
        }

        Log.i(
            TAG,
            "冷重建开始：${old.width}x${old.height}@${old.fps}hdr=${old.hdr} -> " +
                "${wanted.width}x${wanted.height}@${wanted.fps}hdr=${wanted.hdr}（TCP 连接不动）",
        )

        // 回来的可能不是 wanted：编码器降级时 hdr 会被折回来，active 记的必须是真话
        val applied = attachLocked(wanted, srv, "重建") ?: return false

        active = applied
        desired = applied
        Log.i(TAG, "重建完成 6/6：已广播新状态（hdr=${applied.hdr}）")
        return true
    }

    /**
     * 建编码器 + 建相机会话。**启动和冷重建共用这一段** —— 「6 步时序」只有这一份实现，
     * 两条路径的行为不会漂移。
     *
     * `Build.Build` 步骤：
     * 1. 停相机会话　2. 停旧编码器　3. 新建编码器　4. 建新相机会话
     * 5. 请求关键帧　6. （调用方）广播新状态
     *
     * **先停相机再停编码器**，顺序不能反：相机会话里挂着编码器的输入面，
     * 反过来停会留下一个指向已释放输入面的会话。
     *
     * @return **真实生效的**设置；失败时为 null，且已经调过 [fail]（整条流水线会被收掉）。
     *
     *         返回值可能和传入的 [s] 不同：HDR 请求了但编码器配不起来时会降级成 SDR，
     *         这里把 `hdr` 折回实际值再交出去。调用方必须拿它去写 `active` ——
     *         `active` 是「真实生效值」，往里写没生效的东西，PC 面板就会长期显示一个谎话。
     */
    private fun attachLocked(s: StreamSettings, srv: TcpServer, label: String): StreamSettings? {
        val surface = previewSurface
        if (surface == null) {
            fail("预览面已经没了")
            return null
        }

        camera?.let {
            Log.i(TAG, "$label 1/6 停相机会话")
            it.stop()
        }
        camera = null

        encoder?.let {
            Log.i(TAG, "$label 2/6 停旧编码器")
            it.stop()
        }
        encoder = null

        // 旧 GLES 中间层也要跟着停：它手上挂着刚被释放的编码器输入面，
        // 留着会在下一帧往一张失效的 surface 上画。
        mattingRenderer?.let {
            Log.i(TAG, "$label 2/6 停旧抠像渲染器")
            it.stop()
        }
        mattingRenderer = null

        // 录制方向：读一次这颗相机（锁了物理镜头就读那颗镜头）的 SENSOR_ORIENTATION。
        // 读不到会退回 0 度/后摄 —— 方向标错顶多让相册里那片子躺着播，不能因此不录。
        recordSource = try {
            val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
            RecordSource.read(manager, s.cameraId, s.physicalId)
        } catch (e: Exception) {
            Log.w(TAG, "读相机方向失败，录制按 0 度处理：${e.message}")
            RecordSource(0, frontFacing = false)
        }

        Log.i(
            TAG,
            "$label 3/6 新建编码器 ${s.width}x${s.height}@${s.fps} ${s.bitrate / 1000}kbps",
        )
        // 回调里要用「这个编码器实例」取配置快照，但 Kotlin 不允许在自己的初始化式里
        // 引用自己。用一个局部引用转一手：它在 start() 之前赋值，而 drain 线程是 start()
        // 里才起的，所以回调第一次运行时它一定已经就位（Thread.start 自带 happens-before）。
        var encRef: VideoEncoder? = null
        val enc = VideoEncoder(s) { data, len, ptsUs, key ->
            // 看门狗的唯一输入：**这里才是「真的有画面」**。相机会话说配好了、
            // 重复请求说提交了，都不代表 HAL 会给你 buffer —— 数帧数才是硬证据。
            // 只有一个写者（编码器的 drain 线程），所以自增不需要原子操作。
            framesOut++

            // **RTMP 必须先调用**：它只是入队（O(客户端数)、不阻塞），
            // 而下面这条 TCP 写是同步阻塞的（已知限制，见 TcpServer 类注释）。
            // 顺序反过来的话，一个消费慢的 PC 客户端会把 RTMP 的帧一起拖住。
            try {
                rtmpServer?.writeVideo(data, len, ptsUs, key)
            } catch (e: Exception) {
                // RTMP 的任何问题都不能影响 PC 那条主链路
                Log.w(TAG, "RTMP 入队异常，忽略这一帧：${e.message}")
            }

            // OBS 低延迟出口：同样只入队，慢客户端不会卡住编码器和 PC 主链路。
            // 必须排在阻塞的 TCP 写之前 —— 理由和 RTMP 完全一样。
            try {
                obsFlvServer?.writeVideo(data, len, ptsUs, key)
            } catch (e: Exception) {
                Log.w(TAG, "OBS FLV 入队异常，忽略这一帧：${e.message}")
            }

            // 相册录制同样是 O(1) 入队，所以也必须排在**阻塞的 TCP 写之前** ——
            // 一个走得慢的 PC 客户端不能拖慢录制。
            // 快照取**这个编码器实例**（encRef），不读 `encoder` 字段：天然不会串代。
            try {
                val r = recorder
                if (r != null) {
                    val e = encRef
                    r.offerFrame(
                        data, len, ptsUs, key,
                        if (e != null) configOf(e) else EncoderConfig.EMPTY,
                    )
                }
            } catch (e: Exception) {
                Log.w(TAG, "录制入队异常，忽略这一帧：${e.message}")
            }

            // 编码输出直接进传输层。**重建过程中 srv 一直是同一个对象**，
            // 所以新编码器的帧会接着写进 PC 已经连着的那条 socket 上。
            // SPS/PPS 不在这条路径上 —— 传输层按模式决定怎么发（见 VideoEncoder 的类注释）。
            srv.writeVideo(data, len, ptsUs, key)
        }
        encRef = enc
        if (!enc.start()) {
            fail("编码器起不来（HDR 和 SDR 两档都配不上）")
            return null
        }
        encoder = enc

        // 编码器可能没拿到请求的那一档（HDR 配不起来就降级成 SDR H.264）。
        // **把真实值折回设置里**，它是这一路唯一可信的「到底生效了没」。
        val effective = if (enc.appliedHdr == s.hdr) s else s.copy(hdr = enc.appliedHdr)
        if (enc.appliedHdr != s.hdr) {
            // 只有一次机会：声明支持却编不出来是设备的问题，我们查不出来，
            // 但也不能让用户每次点 HDR 都白黑屏一次。记住，之后一律按 SDR 收敛。
            hdrBroken = true
            Log.w(TAG, "$label 编码器降级到 SDR —— 之后一律按 SDR 处理，不再重试 HDR")
        }

        val encoderSurface = enc.inputSurface
        if (encoderSurface == null) {
            fail("编码器没有给出输入面")
            return null
        }

        // 抠像打开时，相机不再直接写编码器面：先把 GLES 中间层起来，
        // 拿到它的 SurfaceTexture 当相机输出；预览和编码器面由 GLES 各画一遍。
        var mattingInput: android.view.Surface? = null
        if (s.mattingEnabled) {
            if (!MattingRenderer.supported) {
                fail("抠像需要 Android 8.0（API 26）及以上，这台设备给不了")
                return null
            }
            // 相机流本身不带方向信息。这个 App 锁了横屏，Activity 的 display.rotation
            // 永远是横屏，不能拿来算；MattingRenderer 里用方向传感器判断物理姿态。
            val cameraManager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
            val characteristics = runCatching {
                cameraManager.getCameraCharacteristics(s.cameraId)
            }.getOrNull()
            val sensorOrientation =
                characteristics?.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 90
            val frontFacing = characteristics?.get(CameraCharacteristics.LENS_FACING) ==
                CameraCharacteristics.LENS_FACING_FRONT

            val renderer = MattingRenderer(
                context, surface, encoderSurface, s.width, s.height,
                sensorOrientation, frontFacing, uiPrefs,
            ) { message ->
                // 渲染出错只报出来，**不主动停流水线**：这一帧坏掉下一帧还能自愈，
                // 而主动停会把一条本来还在推的流掐掉（见 Listener.onError 的契约）。
                main.post { listener.onError(message) }
            }
            val input = renderer.start()
            if (input == null) {
                renderer.stop()
                fail("抠像引擎起不来（NPU/GPU/CPU 都不行，或模型文件缺失）")
                return null
            }
            mattingInput = input
            mattingRenderer = renderer
            renderer.updateConfig(s)
            Log.i(TAG, "$label 4/6 抠像中间面就绪")
        }

        Log.i(TAG, "$label 4/6 建新相机会话")
        // 同样要 lens-aware：锁着镜头时逻辑相机声明了某个区间、那颗镜头未必支持
        val fpsRange = CameraSelection.pickFpsRangeFrom(
            (capsFor(s) ?: capsCache)?.fpsRanges.orEmpty(),
            s.fps,
        )
        val ctrl = Camera2Controller(context) { message ->
            main.post {
                listener.onError(message)
                // 相机出错后必须把整条流水线收掉，否则界面会一直显示「推流中」，
                // 但外面其实一个字节都没有 —— 那是最难查的一类故障。
                stop()
            }
        }
        camera = ctrl
        // 报错措辞里要带上「我们请求的是什么」，算一次两边共用
        val describe = describeOf(effective)

        // 动态范围档位由**编码器**决定再交给相机：HDR 配不起来时编码器走的是 SDR，
        // 相机也必须按 SDR 采，否则会出来一条「HLG 标记的 SDR 码流」。
        ctrl.start(
            cameraId = s.cameraId,
            previewSurface = surface,
            encoderSurface = encoderSurface,
            fpsRange = fpsRange,
            initial = captureParamsOf(effective),
            encoderDynamicRange = enc.dynamicRangeProfile,
            physicalId = s.physicalId,
            describe = describe,
            mattingInput = mattingInput,
        )

        // 刚起来的编码器第一帧本来就是 IDR，但 PC 端可能恰好在这一步之前接上，
        // 显式要一次不亏。失败也无所谓（编码器可能还没进入执行态），所以内部吞异常。
        Log.i(TAG, "$label 5/6 请求关键帧")
        enc.requestKeyFrame()

        armWatchdogLocked(label, describe)

        return effective
    }

    /**
     * 这次组合的人话描述，只用来写报错。
     *
     * 相机那侧报「配置失败」和「预检不过」时都不给原因，唯一能帮用户缩小范围的
     * 就是「我们到底请求了什么」。所以每一项都要在。
     */
    private fun describeOf(s: StreamSettings): String = buildString {
        append("${s.width}x${s.height}@${s.fps}")
        append(if (s.hdr) " HDR" else " SDR")
        append(if (s.physicalId != null) " 镜头${s.physicalId}" else " 逻辑多摄")
        append(if (s.mattingEnabled) " 抠像${s.mattingBackground.wire}" else " 原画")
    }

    /**
     * 给刚配好的会话挂一个看门狗：几秒内编码器一帧都没出，就报错收摊。
     *
     * 这是「会话配起来了但 HAL 不给 buffer」的**唯一**出口。相机会话的 `onConfigured`
     * 不会超时，`onConfigureFailed` 也不会补一发，所以没有它的话，界面会永远显示
     * 「推流中」而外面一个字节都没有 —— 真机上真发生过，查了很久。
     *
     * 比的是**这次 attach 时刻的计数差**，不是「总数非零」：否则重建之后会被上一次
     * 跑出来的计数放过，正好漏掉要看的那种故障。
     */
    private fun armWatchdogLocked(label: String, describe: String) {
        val h = handler ?: return
        attachGeneration++
        val generation = attachGeneration
        val baseline = framesOut

        h.postDelayed({
            // 又重建过一次、或者已经停了 —— 这条检查作废（代数号就是干这个的）
            if (generation != attachGeneration) return@postDelayed
            if (framesOut != baseline) return@postDelayed

            Log.e(TAG, "$label 之后 ${WATCHDOG_MS}ms 内编码器一帧都没出（组合：$describe）")
            fail(
                "${WATCHDOG_MS / 1000} 秒内一个帧都没编出来（$describe）—— " +
                    "多半是这个组合这台设备给不了。换个分辨率、关掉 HDR，或者换回逻辑摄像头再试",
            )
        }, WATCHDOG_MS)
    }

    private fun captureParamsOf(s: StreamSettings) = CaptureParams(
        zoom = s.zoom,
        stabilization = s.stabilization,
        afMode = s.afMode,
        exposureCompensation = s.exposureCompensation,
    )

    /**
     * 状态广播。**所有路径都从这里出去**，界面和控制通道因此都只需要实现一套渲染。
     *
     * @param seq 触发这次广播的 PC 意图序号；手机端自己改的、以及启停/接入断开引起的为 null。
     * @param ok 这个意图有没有被接受。[reason] 在 false 时说明原因。
     */
    private fun broadcastState(seq: Long? = null, ok: Boolean = true, reason: String? = null) {
        val running = active
        // 没在跑的时候也要给一份能渲染的意图，否则界面在空闲时无从知道该显示什么
        val settings = running ?: desired
        // 广播出去的是**当前这份设置真正会用到的那张表**（见 [capsFor]），不是裸的 capsCache：
        // 锁着物理镜头时两者的尺寸/帧率档位不一样，而两端的下拉框都是拿这张表填的 ——
        // 发裸表的话，PC 面板会列出一堆选中就被静默降级的选项。
        val caps = settings?.let { capsFor(it) } ?: capsCache
        if (settings == null) {
            // 只有「这台设备没有任何摄像头」这类早期失败会走到这里，那时 onError 已经发过了。
            // 不静默：留一行日志，免得以后有人对着一个不刷新的界面发呆。
            Log.w(TAG, "没有可广播的设置（既没在跑也没留下意图），跳过这次广播")
            return
        }

        // 持久化就挂在这里，因为**所有状态变化都经过这一个函数**（停止、启动、热更新、
        // 冷重建、拒绝、接入补发……）。挂到各个 `desired =` 赋值点上的话，
        // 将来新增一条路径忘了加，症状是「这一项重启后偶尔不记得」—— 随机复现，很难查。
        //
        // 存 `settings` 而不是 `desired`：跑着的时候它是 `active`（真实生效值），
        // 空闲时两者本来就相等。要的正是「上次真的生效的那一套」。
        store.save(settings)

        // 控制通道只对协议客户端有效，RAW 客户端那边 TcpServer 按模式挡掉了。
        // 停止路径上 server 已经是 null，所以「手机端点了停止」不会走这条 ——
        // 那条路直接断连接，PC 按协议 §4 重连并重新握手。
        server?.sendControl(ControlChannel.stateEvent(seq, ok, reason, running != null, settings))

        main.post { listener.onState(running, settings, caps) }
    }

    /** 报错 + 收尾。收尾在 pipeline 线程上就地做，不经过 [stop] 的等待逻辑。 */
    private fun fail(message: String) {
        main.post { listener.onError(message) }
        stopLocked()
    }

    /**
     * 真正的停止逻辑。跑在 pipeline 线程上。
     *
     * 每个字段都是先停再置 null，所以重复调用是安全的 —— [stop] 和 [fail] 可能都会调到它。
     * 顺序有讲究：**先停相机**，因为会话里挂着编码器的输入面。
     */
    private fun stopLocked() {
        // 停掉之后，之前挂上的看门狗检查一律作废 —— 否则「刚启动就手动停掉」
        // 会在几秒后冒出一条「一帧都没出」的假错误。
        attachGeneration++

        camera?.stop()
        camera = null

        // GLES 中间层排在编码器前面：它每帧都往编码器输入面上画，
        // 先停编码器会让它对着一张已释放的 surface 画最后一帧。
        mattingRenderer?.stop()
        mattingRenderer = null

        // 编码器先停：保证 writeVideo 不会再进来，再拆两种传输层。
        encoder?.stop()
        encoder = null

        // 录制器排在编码器之后：先没有新的 offerFrame，再让它把队列里剩下的帧写完、
        // 把 MP4 发布出去。等在它有界的预算内完成，超时也不卡死（残留行下次启动清理）。
        val rec = recorder
        recorder = null
        recorderSession++
        rec?.stopAndWait(RECORDER_STOP_WAIT_MS)

        rtmpServer?.stop()
        rtmpServer = null
        rtmpUrl = null

        obsFlvServer?.stop()
        obsFlvServer = null
        obsUrl = null
        obsHint = null
        obsViewers = 0
        rtmpHint = null
        rtmpViewers = 0

        server?.stop()
        server = null

        previewSurface = null
        active = null

        main.post {
            listener.onRtmpChanged(0, null, null)
            listener.onObsChanged(0, null, null)
        }

        Log.i(TAG, "流水线已停止")
        broadcastState()
    }
}
