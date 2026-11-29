// AGP 9.0+ 内置 Kotlin 支持，所以这里不应用（也不能应用）Kotlin 插件。
// 编译选项通过下面 android {} 里的 compileOptions 控制。
plugins {
    alias(libs.plugins.android.application)
}

android {
    namespace = "com.camtransmitter"
    compileSdk = 36

    defaultConfig {
        applicationId = "com.camtransmitter"
        minSdk = 24
        targetSdk = 36
        versionCode = 1
        versionName = "0.1.0"
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro",
            )
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    buildFeatures {
        viewBinding = true
    }
}

// 抠像用 LiteRT CompiledModel：NPU（厂商 delegate）→ GPU → CPU 都在这一套 API 里。
// litert-gpu 是可选包，但不加的话 GPU 档会直接配不起来，降级到 CPU 就白瞎了这台机器。
// LiteRT 2.3 的 kotlin_module 是 Kotlin 2.4 编的，AGP 9 自带的是 2.2。
// 实际调用已经放进 Java 包装层了，这里只是让 Kotlin 编译器别去读那份用不上的 metadata。
kotlin {
    compilerOptions {
        freeCompilerArgs.add("-Xskip-metadata-version-check")
    }
}

dependencies {
    // 2.1.x/2.2.x 的 litert 和 litert-api 在同一个 AAR namespace 下，AGP 9 会直接拒；
    // 2.3.0 修了这个，而且 CompiledModel / NPU delegate API 一样齐全。
    implementation("com.google.ai.edge.litert:litert:2.3.0")
    implementation("com.google.ai.edge.litert:litert-gpu:2.3.0")
}
