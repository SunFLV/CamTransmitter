package com.camtransmitter.settings

import android.content.Context
import android.util.Log
import org.json.JSONObject

/**
 * 设置的持久化：进程重启后还记得上次那一套。
 *
 * **存的是「上一次真实生效的那一套」**，不是用户某次够不着的请求。理由和
 * `evt:state` 里那条一样：分辨率被静默降级、帧率被换区间、HDR 编不出来退回 SDR 之后，
 * 真实值和请求值是不同的；存请求值会让每次重启都去重试一遍那个设备本来就不认的配置。
 * [StreamPipeline] 每次广播状态时存的就是广播出去的那个值（见 `broadcastState`）。
 *
 * 这里**不做能力校验**。存档可能在另一台手机上打开（或同一台手机的相机能力变了），
 * 那时候 `caps.coerceInto` 会在启动路径上把它收敛到设备真给得了的范围。
 * 这一层只负责「原样存取」，校验只有一个地方做。
 */
class SettingsStore(context: Context) {

    private val prefs = context.applicationContext
        .getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

    /** 读回上次存的设置；没存过、或者存档坏了，都返回 null（调用方据此用设备默认值）。 */
    fun load(): StreamSettings? {
        val raw = prefs.getString(KEY_SETTINGS, null) ?: return null
        return try {
            SettingsJson.fromJson(JSONObject(raw))
        } catch (e: Exception) {
            // 存档不是合法 JSON（被外部改过、写到一半断电）。**不抛** ——
            // 启动路径上抛异常会让 App 直接起不来，而这份数据丢了完全无所谓。
            Log.w(TAG, "存档不是合法 JSON，忽略：${e.message}")
            null
        }
    }

    /**
     * 存一份设置。
     *
     * 用 `apply()` 不用 `commit()`：`save` 会被 `broadcastState` 调用，
     * 而广播可能发生在 pipeline 线程上 —— `commit()` 是同步落盘，会卡住那条线程。
     * 丢一次写的代价只是「重启后少记住一次改动」，不值得用同步 IO 去换。
     */
    fun save(s: StreamSettings) {
        prefs.edit()
            .putString(KEY_SETTINGS, SettingsJson.toJson(s).toString())
            .apply()
    }

    /** 清掉存档。给「恢复默认」用；目前没有入口，留着是因为删文件比加回来容易。 */
    fun clear() {
        prefs.edit().remove(KEY_SETTINGS).apply()
    }

    private companion object {
        const val TAG = "SettingsStore"
        const val PREFS_NAME = "camtransmitter.settings"
        const val KEY_SETTINGS = "stream"
    }
}
