/*
 * USB Second Screen - Android 应用模块构建脚本
 *
 * 环境要求 (见项目 README):
 *   - AGP 8.2+ (此处声明 8.2.2)
 *   - Kotlin 1.9+ (此处声明 1.9.22)
 *   - compileSdk 34 / targetSdk 34 / minSdk 26 (Android 8.0, MediaCodec 硬解下限)
 *
 * 若根工程 (settings.gradle.kts + 根 build.gradle.kts) 已统一管理 AGP/Kotlin 版本,
 * 可删除 plugins 块中的 version 声明 (同一插件不允许重复声明版本)。
 */

plugins {
    // 版本由根 build.gradle.kts 统一管理 (避免同一插件重复声明版本导致构建失败)
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.usbsecondscreen"
    compileSdk = 35

    defaultConfig {
        applicationId = "com.usbsecondscreen"
        minSdk = 26
        targetSdk = 34
        versionCode = 4
        versionName = "0.3.1"
    }

    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}

tasks.withType<org.jetbrains.kotlin.gradle.tasks.KotlinCompile>().configureEach {
    kotlinOptions {
        jvmTarget = "17"
    }
}

dependencies {
    // 协程: 服务层并发调度 (AoaConnection/VideoDecoder 本身使用平台线程, 不强制依赖协程)
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.7.3")
    // Material 组件: Activity / 设置界面 UI
    implementation("com.google.android.material:material:1.11.0")
}
