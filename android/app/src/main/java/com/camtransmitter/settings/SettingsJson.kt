package com.camtransmitter.settings

import android.util.Log
import org.json.JSONObject

/**
 * [StreamSettings] 的 JSON 形状。**全项目只有这一处定义。**
 *
 * 两种用途共用它，是有意的：
 * - 协议：`evt:state.settings` / 握手里的 `current`（PC 端拿它直接渲染面板）
 * - 持久化：[SettingsStore] 存到 `SharedPreferences` 里的就是同一份字符串
 *
 * 分成两套格式的话，加一个设置项就得改两处，而漏改的那一处**不会报错** ——
 * 只会表现为「重启之后这一项莫名其妙回到默认」。那种 bug 离原因很远。
 *
 * 放 `settings` 包而不是 `transport` 包：序列化是设置自己的事，
 * 传输层只是它的一个消费者。反过来放会让 `settings` 依赖 `transport`，方向就倒了。
 */
object SettingsJson {

    private const val TAG = "SettingsJson"

    fun toJson(s: StreamSettings): JSONObject = JSONObject().apply {
        put("cameraId", s.cameraId)
        put("physicalId", s.physicalId ?: JSONObject.NULL)
        put("width", s.width)
        put("height", s.height)
        put("fps", s.fps)
        put("bitrate", s.bitrate)
        // 显式 toDouble()：Float 走 org.json 的 Object 重载时序列化结果依赖实现，
        // 写清楚省得将来某台设备上出现 "1.0" 这种带引号的怪值
        put("zoom", s.zoom.toDouble())
        put("stabilization", s.stabilization)
        put("afMode", s.afMode)
        put("exposureCompensation", s.exposureCompensation)
        put("hdr", s.hdr)
        put("mattingEnabled", s.mattingEnabled)
        put("mattingBackground", s.mattingBackground.wire)
    }

    /**
     * [toJson] 的逆。
     *
     * **任何一个必需字段缺失或类型不对就整体返回 null**，不做「能读几个算几个」的部分恢复：
     * 半份设置拿去开相机会在 `createCaptureSession` 处以 `onConfigureFailed` 静默失败，
     * 而那个回调不给原因。宁可当作「没存过」回到默认值 —— 那是确定能用的。
     *
     * 例外是**后加的字段**，它们用 `optXxx` 兜底：`hdr` → `optBoolean(…, false)`，
     * 抠像那两项同理（`false` / `"blur"`）。
     * 旧存档缺这一项是正常的，不能因此把整份设置丢掉 ——
     * 每加一个设置项就毁掉一次用户存档，是最没道理的一种回归。
     */
    fun fromJson(o: JSONObject): StreamSettings? = try {
        StreamSettings(
            cameraId = o.getString("cameraId"),
            physicalId = if (o.has("physicalId") && !o.isNull("physicalId")) {
                o.getString("physicalId")
            } else {
                null
            },
            width = o.getInt("width"),
            height = o.getInt("height"),
            fps = o.getInt("fps"),
            bitrate = o.getInt("bitrate"),
            zoom = o.getDouble("zoom").toFloat(),
            stabilization = o.getInt("stabilization"),
            afMode = o.getInt("afMode"),
            exposureCompensation = o.getInt("exposureCompensation"),
            hdr = o.optBoolean("hdr", false),
            mattingEnabled = o.optBoolean("mattingEnabled", false),
            mattingBackground = MattingBackground.fromWire(o.optString("mattingBackground")),
        )
    } catch (e: Exception) {
        Log.w(TAG, "设置 JSON 缺字段或类型不对，按「没存过」处理：${e.message}")
        null
    }
}
