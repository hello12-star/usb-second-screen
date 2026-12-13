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
        versionCode = 7
        versionName = "0.3.4"
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            // v0.4 阶段四: release APK 固定 keystore 签名 (DESIGN §5)。
            // 口令/路径经 KEYSTORE_* 环境变量注入, 不进仓库; 未设置时
            // CI 退回 debug 签名 (仅编译验证, 不发 Release)。
            val ksFile = System.getenv("KEYSTORE_FILE")
            val ksPass = System.getenv("KEYSTORE_PASS")
            if (ksFile != null && ksPass != null) {
                signingConfigs {
                    create("release") {
                        storeFile = file(ksFile)
                        storePassword = ksPass
                        keyAlias = System.getenv("KEYSTORE_ALIAS") ?: "uss-release"
                        keyPassword = System.getenv("KEYSTORE_KEYPASS") ?: ksPass
                    }
                }
                signingConfig = signingConfigs.getByName("release")
            }
        }
        // 阶段三验收用调试变体: 模拟平板解码器缺失场景 (真机无法卸载单个硬件解码器)
        //   "noHevc"     = HEVC 握手即不可用 (验证 PC 端握手层回退 H.264)
        //   "noHevcLate" = 握手报支持 HEVC 但初始化失败 (验证运行时降级 + CODEC_FALLBACK)
        //   "noDecoder"  = HEVC/H.264 均不可用 (触发「暂未兼容」Dialog)
        create("noHevc") {
            initWith(getByName("debug"))
            matchingFallbacks += listOf("debug")
            buildConfigField("String", "FORCE_CODEC_UNAVAILABLE", "\"hevc\"")
        }
        create("noHevcLate") {
            initWith(getByName("debug"))
            matchingFallbacks += listOf("debug")
            buildConfigField("String", "FORCE_CODEC_UNAVAILABLE", "\"hevc-late\"")
        }
        create("noDecoder") {
            initWith(getByName("debug"))
            matchingFallbacks += listOf("debug")
            buildConfigField("String", "FORCE_CODEC_UNAVAILABLE", "\"all\"")
        }
    }

    buildFeatures {
        buildConfig = true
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
