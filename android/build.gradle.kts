// 顶层构建文件。只声明插件，不在这里配置具体模块。
//
// 注意：这里**没有** org.jetbrains.kotlin.android。
// AGP 9.0 起内置 Kotlin 支持，再手动应用那个插件会直接构建失败：
//   "The 'org.jetbrains.kotlin.android' plugin is no longer required for Kotlin
//    support since AGP 9.0."
// 详见 https://developer.android.com/build/migrate-to-built-in-kotlin
plugins {
    alias(libs.plugins.android.application) apply false
}
