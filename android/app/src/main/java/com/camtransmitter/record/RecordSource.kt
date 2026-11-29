package com.camtransmitter.record

import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.util.Log
import android.view.Surface

/**
 * 录制用的相机方向信息。
 *
 * 编码出来的像素是**相机原始方向**的，和屏幕上怎么显示无关（预览那条路一个方向处理都没有，
 * 见 `Camera2Controller.createSession` 的注释）。相册播放器不知道用户当时怎么拿手机，
 * 所以只能把方向写进 MP4 的 metadata（`MediaMuxer.setOrientationHint`）——
 * **只写元数据，一个像素都不转**，PC / RTMP 拿到的码流和以前完全一样。
 *
 * ⚠️ 这和 PC 端那个「画面旋转」是两套设置，**千万不要合并**：PC 的旋转作用在解码后的
 * NV12 上，只影响那台电脑的显示和虚拟摄像头；这里只影响手机相册里那个文件的播放姿态。
 */
data class RecordSource(
    /** `SENSOR_ORIENTATION`，度。 */
    val sensorOrientation: Int,
    val frontFacing: Boolean,
) {

    /**
     * 算给 MP4 的 rotation hint。
     *
     * 后摄：`(sensor - 屏幕旋转 + 360) % 360`；前摄：`(sensor + 屏幕旋转) % 360`。
     * 这是 Camera2 文档里那套标定公式的同一份结论。前摄还有镜像，但 MP4 的
     * orientation hint 只能表达旋转、表达不了翻转 —— 这是已知限制，不额外处理。
     *
     * 结果不是 90 的倍数（设备上报了奇怪的值）就退回 0：`setOrientationHint`
     * 只接受 0/90/180/270，传别的不但没用还可能抛。
     */
    fun orientationHint(displayRotation: Int): Int {
        val degrees = when (displayRotation) {
            Surface.ROTATION_90 -> 90
            Surface.ROTATION_180 -> 180
            Surface.ROTATION_270 -> 270
            else -> 0
        }
        val hint = if (frontFacing) {
            (sensorOrientation + degrees) % 360
        } else {
            (sensorOrientation - degrees + 360) % 360
        }
        return if (hint % 90 == 0) hint else 0
    }

    companion object {
        private const val TAG = "RecordSource"

        /**
         * 读一次方向。
         *
         * 锁了物理镜头时读那颗镜头的 characteristics —— 画面确实是从它出来的。
         * 物理镜头 id 通常能被 `getCameraCharacteristics` 接受，但少数机型会抛；
         * **读不到就按「0、后摄」处理**：方向标错了顶多让相册里那片子躺着播，
         * 绝不能因为读不到方向就不录。
         */
        fun read(manager: CameraManager, logicalId: String, physicalId: String?): RecordSource {
            val id = physicalId ?: logicalId
            return try {
                val ch = manager.getCameraCharacteristics(id)
                val orientation = ch.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 0
                val front = ch.get(CameraCharacteristics.LENS_FACING) ==
                    CameraCharacteristics.LENS_FACING_FRONT
                Log.i(TAG, "相机 $id 的方向：sensor=$orientation 前摄=$front")
                RecordSource(sensorOrientation = orientation, frontFacing = front)
            } catch (e: Exception) {
                Log.w(TAG, "读不到 $id 的方向信息，按 0 度/后摄处理：${e.message}")
                RecordSource(0, frontFacing = false)
            }
        }
    }
}
