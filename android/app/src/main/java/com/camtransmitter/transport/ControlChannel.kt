package com.camtransmitter.transport

import android.os.Build
import android.util.Log
import com.camtransmitter.encode.VideoCodec
import com.camtransmitter.settings.CameraCapabilities
import com.camtransmitter.settings.MattingBackground
import com.camtransmitter.settings.SettingsJson
import com.camtransmitter.settings.SettingsPatch
import com.camtransmitter.settings.StreamSettings
import org.json.JSONArray
import org.json.JSONObject

/**
 * 控制通道用的消息（`type=2` 包里的 JSON）。
 *
 * [seq] 是 PC 端自己编的意图序号，手机**原样回显**在 `evt:state` 里 ——
 * 有了它，PC 才能确认「这条状态是我那次改动产生的」而不是别处来的广播。
 */
sealed interface ControlMessage {
    val seq: Long

    /** 改设置。补丁式，只带要动的字段（见 [SettingsPatch]）。 */
    data class Set(override val seq: Long, val patch: SettingsPatch) : ControlMessage

    /** 立刻要一个 IDR。 */
    data class RequestKeyFrame(override val seq: Long) : ControlMessage

    /** 认不出来的 cmd。**不静默**，回一条 `evt:error` 让 PC 知道发错了。 */
    data class Unknown(override val seq: Long, val cmd: String) : ControlMessage

    /**
     * cmd 认得，但内容有问题（比如 `set` 里带了不认识的字段）。
     *
     * 单独分出来是因为它和 [Unknown] 的排查方向完全不同：一个是「你发的命令我不认识」，
     * 一个是「命令我认识，但里面有个字段名写错了」—— 后者通常是 PC 端的笔误。
     */
    data class Invalid(override val seq: Long, val detail: String) : ControlMessage
}

/**
 * 控制通道的编解码。**纯 JSON 进出**，不碰 socket、不碰流水线 ——
 * 收发由 [TcpServer] 负责，改设置由调用方翻译成 `pipeline.apply`。
 *
 * 用框架自带的 `org.json`，不引任何依赖（与项目一贯的取舍一致）。
 */
object ControlChannel {

    private const val TAG = "ControlChannel"

    const val CMD_SET = "set"
    const val CMD_REQUEST_KEYFRAME = "requestKeyframe"

    /**
     * `set` 里允许出现的字段名。**必须与 [SettingsPatch] 的字段一一对应。**
     *
     * 这份清单存在的唯一理由是「认不出的字段要报错」—— 见 [parse] 里 `CMD_SET` 那段。
     * 加新设置项时这里和 [SettingsPatch] 要一起改，否则新字段会被当成笔误拒掉
     * （会报错，不会静默，所以忘了也查得到）。
     */
    private val PATCH_FIELDS = setOf(
        "cameraId", "physicalId", "width", "height", "fps", "bitrate",
        "zoom", "stabilization", "afMode", "exposureCompensation", "hdr",
        "mattingEnabled", "mattingBackground",
    )

    /**
     * 解析一条 PC 发来的控制消息。
     *
     * **永不抛异常**：reader 线程靠它的返回值继续跑，一条烂消息不该把整条连接搞掉。
     * 认不出来返回 [ControlMessage.Unknown]（调用方据此回一条 `evt:error`），
     * 连 JSON 都不是就返回 null。
     */
    fun parse(json: String): ControlMessage? = try {
        val obj = JSONObject(json)
        val seq = obj.optLong("seq", 0L)
        when (val cmd = obj.optString("cmd", "")) {
            CMD_SET -> {
                val settings = obj.optJSONObject("settings")
                when {
                    settings == null -> {
                        Log.w(TAG, "set 命令里没有 settings 对象")
                        ControlMessage.Invalid(seq, "set 命令缺少 settings 对象")
                    }

                    else -> {
                        // 认不出的字段**必须报错**，不能当成空操作。
                        // 否则 PC 端把 "bitRate" 写成 "bitrate" 这类笔误会静默生效为「什么都没改」，
                        // 而手机还回 ok:true —— 到那时排查方向完全跑偏（去查码率为啥没变），
                        // 而不是回来看拼写。
                        val unknown = settings.keys().asSequence().filterNot { it in PATCH_FIELDS }.toList()
                        if (unknown.isEmpty()) {
                            ControlMessage.Set(seq, patchOf(settings))
                        } else {
                            Log.w(TAG, "set 里有不认识的字段：${unknown.joinToString(", ")}")
                            ControlMessage.Invalid(
                                seq,
                                "set 里有不认识的字段：${unknown.joinToString(", ")}",
                            )
                        }
                    }
                }
            }

            CMD_REQUEST_KEYFRAME -> ControlMessage.RequestKeyFrame(seq)
            else -> ControlMessage.Unknown(seq, cmd)
        }
    } catch (e: Exception) {
        Log.w(TAG, "控制消息不是合法 JSON，已丢弃：${e.message}")
        null
    }

    /**
     * 握手响应里的那坨 JSON（协议 §1.2）。
     *
     * ⚠️ **本轮只给「当前摄像头」的 caps，不是协议里写的完整 `cameras[]` 列表。**
     * 多摄枚举要连物理镜头的焦距映射一起做，那是镜头锁定那一步的活（A9 第 6 步）。
     * 先给当前这颗，PC 端填下拉框已经够用 —— 反正换摄像头本来就要重发 `evt:caps`。
     *
     * [settings] 为 null（能力还没读到时）也照样能握手：PC 拿到 `current:null` 后
     * 等一条 `evt:state` 就是了，比握手失败让用户看不见设备要好。
     */
    fun handshakeJson(
        settings: StreamSettings?,
        caps: CameraCapabilities?,
        codec: VideoCodec,
    ): String =
        JSONObject().apply {
            put("protocolVersion", FrameCodec.VERSION)
            put("deviceName", "${Build.MANUFACTURER} ${Build.MODEL}")
            put("androidSdk", Build.VERSION.SDK_INT)
            // 这个字段是 PC 端**开播前**选解码器的依据（定长头第 5 字节是同一件事的编号版）。
            // 中途换编码格式不走这里 —— 那条路靠配置包的 flags 位，见 FrameCodec.FLAG_CODEC_HEVC。
            put("codec", codec.label)
            put("current", settings?.let { settingsJson(it) } ?: JSONObject.NULL)
            put("caps", caps?.let { capsJson(it) } ?: JSONObject.NULL)
        }.toString()

    /**
     * 摄像机能力。
     *
     * PC 端**只能**拿这里列出的值去填下拉框：相机不接受任意尺寸，写死一个设备给不了的值
     * 会在 `createCaptureSession` 处以 `onConfigureFailed` 静默失败，而那个回调不给原因。
     */
    fun capsJson(caps: CameraCapabilities): JSONObject = JSONObject().apply {
        put("cameraId", caps.cameraId)
        put(
            "sizes",
            JSONArray().apply {
                caps.sizes.forEach { put(JSONObject().put("w", it.width).put("h", it.height)) }
            },
        )
        put(
            "fpsRanges",
            JSONArray().apply {
                caps.fpsRanges.forEach {
                    put(JSONObject().put("lower", it.lower).put("upper", it.upper))
                }
            },
        )
        put(
            "zoom",
            JSONObject()
                .put("min", caps.zoomMin.toDouble())
                .put("max", caps.zoomMax.toDouble())
                // false = 只能靠 SCALER_CROP_REGION 做数字裁切，PC 端可以据此降级显示
                .put("viaZoomRatio", caps.usesZoomRatioApi),
        )
        put("stabilizationModes", JSONArray(caps.stabilizationModes))
        put("afModes", JSONArray(caps.afModes))
        put(
            "exposure",
            JSONObject()
                .put("min", caps.exposureMin)
                .put("max", caps.exposureMax)
                .put("stepEv", caps.exposureStepEv.toDouble()),
        )
        // 物理镜头，**带名字和等效焦距**。空数组 = 这台机器锁不了物理镜头。
        //   [{"id":"3","label":"超广角","focalMm":2.57,"focal35mm":17.8,"zoomVsMain":0.78}, ...]
        // 名字由手机算：要 LENS_INFO_AVAILABLE_FOCAL_LENGTHS + SENSOR_INFO_PHYSICAL_SIZE
        // 才推得出来，PC 端拿不到这些。只发 id 的话面板上只能写「物理镜头 3」。
        put(
            "lenses",
            JSONArray().apply {
                caps.lenses.forEach { lens ->
                    put(
                        JSONObject()
                            .put("id", lens.id)
                            .put("label", lens.label)
                            .put("display", lens.displayName())
                            .put("focalMm", lens.focalMm?.toDouble() ?: JSONObject.NULL)
                            .put("focal35mm", lens.focal35mm?.toDouble() ?: JSONObject.NULL)
                            .put("zoomVsMain", lens.zoomVsMain?.toDouble() ?: JSONObject.NULL),
                    )
                }
            },
        )
        // false 时 PC 端**不该显示 HDR 开关** —— 一个打开就自动弹回去的开关比没有开关更糟。
        // 但开关显示出来了也不代表一定能成：编码器那一半只能运行时才知道，
        // 所以「真的生效了吗」永远以 evt:state 里的 hdr 为准。
        put("hdr", caps.supportsHdr)
        put("dynamicRangeProfiles", JSONArray(caps.dynamicRangeProfiles))
    }

    /**
     * 唯一的状态广播（协议 §3）。
     *
     * **所有状态变化都走这一条**，包括「手机端自己改的」和「拒绝了 PC 的请求」——
     * 后者 [ok] 为 false、[reason] 说明原因、[settings] 是**真实未改动的值**。
     * PC 只渲染它、从不乐观更新，「两边任一方改了都自动同步」由此结构性成立。
     *
     * @param seq 触发这次广播的 PC 意图序号；手机端自己改的（或启停/接入断开引起的）为 null。
     */
    fun stateEvent(
        seq: Long?,
        ok: Boolean,
        reason: String?,
        running: Boolean,
        settings: StreamSettings,
    ): String = JSONObject().apply {
        put("evt", "state")
        put("seq", seq ?: JSONObject.NULL)
        put("ok", ok)
        put("reason", reason ?: JSONObject.NULL)
        put("running", running)
        put("settings", settingsJson(settings))
    }.toString()

    /** 换摄像头/换镜头之后重发，因为尺寸和帧率区间都变了。 */
    fun capsEvent(caps: CameraCapabilities): String =
        JSONObject().apply {
            put("evt", "caps")
            put("caps", capsJson(caps))
        }.toString()

    fun errorEvent(seq: Long?, code: String, msg: String): String =
        JSONObject().apply {
            put("evt", "error")
            put("seq", seq ?: JSONObject.NULL)
            put("code", code)
            put("msg", msg)
        }.toString()

    /**
     * 设置序列化。
     *
     * 实体在 [SettingsJson] —— 那份形状**持久化也共用**，所以不能藏在这里。
     * 留这个别名是为了让协议侧的调用点读起来仍然是「控制通道在序列化设置」。
     */
    fun settingsJson(s: StreamSettings): JSONObject = SettingsJson.toJson(s)

    // ---- 补丁解析 ----
    //
    // 每个字段都要能区分「没给」和「给了 null」：前者是「不改」，后者……
    // 本协议里 physicalId 的 null 和 "" 含义不同，所以解析一律以 has() && !isNull() 为准。

    private fun patchOf(o: JSONObject): SettingsPatch = SettingsPatch(
        cameraId = o.str("cameraId"),
        physicalId = o.str("physicalId"),
        width = o.int("width"),
        height = o.int("height"),
        fps = o.int("fps"),
        bitrate = o.int("bitrate"),
        zoom = o.num("zoom"),
        stabilization = o.int("stabilization"),
        afMode = o.int("afMode"),
        exposureCompensation = o.int("exposureCompensation"),
        hdr = o.bool("hdr"),
        mattingEnabled = o.bool("mattingEnabled"),
        mattingBackground = o.str("mattingBackground")?.let { MattingBackground.fromWire(it) },
    )

    private fun JSONObject.str(key: String): String? =
        if (has(key) && !isNull(key)) getString(key) else null

    private fun JSONObject.int(key: String): Int? =
        if (has(key) && !isNull(key)) getInt(key) else null

    private fun JSONObject.num(key: String): Float? =
        if (has(key) && !isNull(key)) getDouble(key).toFloat() else null

    private fun JSONObject.bool(key: String): Boolean? =
        if (has(key) && !isNull(key)) getBoolean(key) else null
}
