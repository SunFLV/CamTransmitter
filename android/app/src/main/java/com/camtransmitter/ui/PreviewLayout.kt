package com.camtransmitter.ui

import android.content.Context
import android.util.AttributeSet
import android.widget.FrameLayout

/**
 * 按给定宽高比 letterbox 容纳子 view 的容器。
 *
 * 要解决的问题：预览面原本是 `match_parent`，而手机屏幕几乎都不是 16:9
 * （这台实测约 20:9），相机画面被硬拉到整块屏幕，人脸变胖。
 *
 * 修法不是去动相机，而是**给预览面一个正确的尺寸**：这里按采集宽高比算出子 view 的
 * 实际像素尺寸，多出来的地方留黑边，靠 `layout_gravity="center"` 居中。
 *
 * ⚠️ 只放预览面。底部状态栏如果也塞进来会被一起 letterbox 约束。
 *
 * 用法：**在第一次 layout 之前**调 [setAspectRatio]。出生时就是对的尺寸，就不会有
 * 「布局变了 → 预览面被销毁重建」这一步；等流水线跑起来再改会撞上
 * `surfaceDestroyed` 里的 `pipeline.stop()`。
 *
 * ⚠️ **这里不做预览旋转**（0/90/180/270 那个设置已经整个撤掉了）。理由记一下免得重踩：
 * 子 view 是 `SurfaceView`，它的缓冲直接交给 SurfaceFlinger 合成，宿主 View 那套
 * `setRotation`/`setScaleX` 只作用于版面、碰不到上屏的内容。为此换成过 `TextureView` +
 * [android.view.TextureView.setTransform] 的矩阵，画面确实转得动，但 16:9 的画面转 90° 之后
 * 是 9:16，在 2656×1220 的横屏上按「不裁切」只能缩成 686 宽的一条（占屏宽 26%），
 * 要铺满就得裁掉约 2/3 —— 两条路都不划算。
 */
class PreviewLayout @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : FrameLayout(context, attrs) {

    /** 目标宽高比。0 表示还没设定，此时退化成普通的 match_parent 行为。 */
    private var aspectW = 0
    private var aspectH = 0

    fun setAspectRatio(width: Int, height: Int) {
        if (width <= 0 || height <= 0) return
        if (aspectW == width && aspectH == height) return
        aspectW = width
        aspectH = height
        requestLayout()
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        // 先让 FrameLayout 正常量一遍，容器自己的尺寸（match_parent → 全屏）由此确定
        super.onMeasure(widthMeasureSpec, heightMeasureSpec)

        if (aspectW <= 0 || aspectH <= 0 || childCount == 0) return

        val cw = measuredWidth - paddingLeft - paddingRight
        val ch = measuredHeight - paddingTop - paddingBottom
        if (cw <= 0 || ch <= 0) return

        // 把 (cw, ch) 里能装下的最大 aspectW:aspectH 矩形算出来。
        //
        // 判据别写反：先假设「宽度顶满」，此时高度是 cw*aspectH/aspectW，
        // 只要它不超过容器高度就成立 —— 也就是 cw*aspectH <= ch*aspectW。
        // 超过就说明目标比容器更「高」，改成高度顶满、宽度按比例缩。
        //
        // 实例：容器 2656x1220(2.18:1)、目标 16:9 → 2656*1080 > 1220*1920，
        // 走 else 得 2168x1220（左右留黑边）。写反会算出 2656x1494，比容器还高。
        val exactW: Int
        val exactH: Int
        if (cw * aspectH <= ch * aspectW) {
            exactW = cw                                  // 宽度顶满，上下留黑边
            exactH = cw * aspectH / aspectW
        } else {
            exactH = ch                                  // 高度顶满，左右留黑边
            exactW = ch * aspectW / aspectH
        }

        // 这一步必须放在 super.onMeasure 之后，否则会被它按 match_parent 覆盖回去。
        // 子 view 的 LayoutParams 即使是 match_parent 也没关系：measureChild 会把我们给的
        // EXACTLY 规格直接传下去（见 ViewGroup.getChildMeasureSpec）。
        measureChild(
            getChildAt(0),
            MeasureSpec.makeMeasureSpec(exactW, MeasureSpec.EXACTLY),
            MeasureSpec.makeMeasureSpec(exactH, MeasureSpec.EXACTLY),
        )
    }
}
