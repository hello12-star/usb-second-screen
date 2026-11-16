// USB Second Screen - Android 工程根构建脚本
//
// 版本说明:
//   AGP 8.2.2 与 build-tools 34/36 兼容, 与 compileSdk 35 兼容。
//   Kotlin 1.9.22 与 AGP 8.2 配套。
//   本机 JDK 为 25: Gradle 8.5 起支持 JDK 21+, JDK 25 需 Gradle 8.10+,
//   故 wrapper 指定 8.11.1 (见 gradle/wrapper/gradle-wrapper.properties)。

plugins {
    id("com.android.application") version "8.2.2" apply false
    id("org.jetbrains.kotlin.android") version "1.9.22" apply false
}
