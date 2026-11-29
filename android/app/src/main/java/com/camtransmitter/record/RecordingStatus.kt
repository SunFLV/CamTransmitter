package com.camtransmitter.record

/**
 * 录制现状的快照，只用来回灌界面。
 *
 * **不进 `StreamSettings`，也不走控制通道**：录制是这台手机自己的事（存到自己的相册），
 * PC 那头没有对应概念。放进协议模型会让「动这个开关会不会影响推流」变得说不清。
 *
 * @param enabled 录制器还在服役（可能正在等关键帧，见 [segmentOpen]）
 * @param segmentOpen 当前是否有一个正在写的 MP4
 * @param fileName 正在写的文件名；等下一段时为 null
 * @param segmentsCompleted 已经收尾并发布到相册的段数（编码器重建会分段）
 * @param droppedFrames 队列压力下丢掉的帧数（正常应为 0）
 * @param error 非 null = 录制已因这个错误停掉。**推流不受影响**。
 */
data class RecordingStatus(
    val enabled: Boolean,
    val segmentOpen: Boolean,
    val fileName: String?,
    val segmentsCompleted: Int,
    val droppedFrames: Long,
    val error: String? = null,
)
