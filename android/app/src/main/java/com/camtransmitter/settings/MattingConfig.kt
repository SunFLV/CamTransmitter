package com.camtransmitter.settings

/**
 * 抠掉人物之后拿什么填背景。
 *
 * [wire] 是协议和两端存档里用的字符串。用字符串而不是枚举序号：
 * 序号会在「中间插一项」时把老存档悄悄读成另一种背景，而字符串只会落到兜底值。
 *
 * `TRANSPARENT` 需要特别说明：H.264/HEVC 和虚拟摄像头的 NV12 都没有 alpha，
 * 所以它在**手机上预览时**画成棋盘格，在**推出去的流里**写成绿幕，
 * 让会议软件/OBS 自己做色键。真 alpha 需要另做共享内存 v2，见 docs。
 */
enum class MattingBackground(val wire: String) {
    BLUR("blur"),
    SOLID("solid"),
    IMAGE("image"),
    GREEN("green"),
    TRANSPARENT("transparent");

    companion object {
        fun fromWire(value: String?): MattingBackground =
            entries.firstOrNull { it.wire.equals(value, ignoreCase = true) } ?: BLUR
    }
}

/** 手机端推理后端偏好。只在这台手机上用，不进协议。 */
enum class MattingBackend(val wire: String) {
    AUTO("auto"),
    NPU("npu"),
    GPU("gpu"),
    CPU("cpu");

    companion object {
        fun fromWire(value: String?): MattingBackend =
            entries.firstOrNull { it.wire.equals(value, ignoreCase = true) } ?: AUTO
    }
}
