package com.camtransmitter.settings

import android.content.Context

/**
 * 纯本机界面状态的持久化。
 *
 * 和 [SettingsStore] **刻意分成两个文件**：那边存的是 [StreamSettings]，是要序列化
 * 发给 PC 的协议模型，PC 那头有一份对应的解析；这边存的开关只影响这台手机屏幕上
 * 显示什么，PC 既不知道也不关心。混在一起的话，「动这个开关会不会影响推流」这个
 * 问题就没有答案了 —— 而它恰恰是最需要一眼看清的。
 *
 * 现在有两项：预览是否被遮住、推流时是否同时保存到相册。
 *
 * 用 `apply()` 和 [SettingsStore.save] 同理：这是从点击回调里写的，
 * 同步落盘换不来什么（本来就立刻写完了），却要冒卡 UI 线程的险。
 */
class UiPrefs(context: Context) {

    private val prefs = context.applicationContext
        .getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

    /**
     * 预览面是否被遮住。
     *
     * ⚠️ 这**不是**「预览面不存在」：遮住只是往上盖了一块黑的，相机会话、编码器、
     * TCP 连接一个都不受影响（见 `MainActivity.applyPreviewHidden` 的注释）。
     * 名字叫 Hidden 而不是 Stopped 就是这个意思。
     */
    var previewHidden: Boolean
        get() = prefs.getBoolean(KEY_PREVIEW_HIDDEN, false)
        set(value) = prefs.edit().putBoolean(KEY_PREVIEW_HIDDEN, value).apply()

    /**
     * 推流时是否同时把同一份编码结果写进相册。
     *
     * **只在这台手机上生效**：不发给 PC、不进 `StreamSettings`、不参与 `SettingsDiff`。
     * 它影响的是「这条手机上多出一份文件」，对 PC 和 RTMP 观看端没有任何可见变化。
     */
    var saveVideo: Boolean
        get() = prefs.getBoolean(KEY_SAVE_VIDEO, false)
        set(value) = prefs.edit().putBoolean(KEY_SAVE_VIDEO, value).apply()

    /**
     * 手机端抠像的推理后端偏好：`auto` / `npu` / `gpu` / `cpu`。
     *
     * 只管**用哪块硬件跑分割**，不影响推流协议；`auto` 按 NPU → GPU → CPU 降级。
     * 真正跑起来的是哪一档由运行时回报，界面上会单独显示（见 Logcat 的 `MattingEngine`）。
     */
    var mattingBackend: MattingBackend
        get() = MattingBackend.fromWire(prefs.getString(KEY_MATTING_BACKEND, "auto"))
        set(value) = prefs.edit().putString(KEY_MATTING_BACKEND, value.wire).apply()

    /** 纯色背景的 ARGB。默认深灰，比黑色更容易看清发丝边缘。 */
    var mattingSolidArgb: Int
        get() = prefs.getInt(KEY_MATTING_SOLID, 0xFF202124.toInt())
        set(value) = prefs.edit().putInt(KEY_MATTING_SOLID, value).apply()

    /**
     * 背景图片的 content:// URI。null = 没选过（纯色/绿幕/虚化都不需要它）。
     *
     * 存字符串而不是 Uri 对象：SharedPreferences 只认基本类型。
     * 取用时 `Uri.parse`，权限在选图时已 takePersistableUriPermission 持久化。
     */
    var mattingImageUri: String?
        get() = prefs.getString(KEY_MATTING_IMAGE, null)
        set(value) = prefs.edit().putString(KEY_MATTING_IMAGE, value).apply()

    private companion object {
        const val PREFS_NAME = "camtransmitter.ui"
        const val KEY_PREVIEW_HIDDEN = "preview_hidden"
        const val KEY_SAVE_VIDEO = "save_video"
        const val KEY_MATTING_BACKEND = "matting_backend"
        const val KEY_MATTING_SOLID = "matting_solid_argb"
        const val KEY_MATTING_IMAGE = "matting_image_uri"
    }
}
