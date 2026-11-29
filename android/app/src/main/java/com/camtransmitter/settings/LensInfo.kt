package com.camtransmitter.settings

/**
 * 一颗物理镜头，以及它的**人话名字**。
 *
 * 之前协议里只有 `physicalIds: ["2","3","4"]`，PC 面板只好显示「物理镜头 2/3/4」——
 * 用户根本不知道哪个是超广角。「哪颗镜头」是设备侧的知识，PC 端拿不到的，
 * 所以得由手机算好一起报上去。
 *
 * [focal35mm] **由焦距和传感器尺寸推算**，不是查表也不是按 zoom ratio 反推。
 * 这一点很重要：物理超广角打开后视野比逻辑相机的 `zoomRatioRange` 下限还宽，
 * 拿 zoom ratio 反推会算出一个偏窄的倍率（见计划里那条设备事实）。
 */
data class LensInfo(
    val id: String,

    /** 「超广角」「主摄」这种。`SENSOR_INFO_PHYSICAL_SIZE` 缺失时退回 `物理镜头 N`。 */
    val label: String,

    /** 焦距（毫米），`LENS_INFO_AVAILABLE_FOCAL_LENGTHS` 的原始值。变焦镜头会有多个，取第一个。 */
    val focalMm: Float?,

    /** 等效 35mm 焦距。拿不到传感器尺寸时为 null。 */
    val focal35mm: Float?,

    /**
     * 相对「主摄」的倍率，比如长焦是 5.0×。
     *
     * 参照系是**推算出等效焦距最接近 26mm 的那颗**（手机主摄的经验值），
     * 然后用它自己算出来的 `focal35mm` 当分母 —— 所有倍率同源，自洽。
     */
    val zoomVsMain: Float?,
) {
    /** 下拉框里显示的样子。有倍率就带上，没有就只显示名字。 */
    fun displayName(): String = if (zoomVsMain == null) label else "$label ${"%.1f".format(zoomVsMain)}×"
}
