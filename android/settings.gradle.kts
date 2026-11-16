// USB Second Screen - Gradle 设置
//
// 仓库配置: 优先使用 Google / Maven Central 官方源。
// 若国内网络较慢, 可取消下面 aliyun 镜像的注释。

pluginManagement {
    repositories {
        google()
        mavenCentral()
        gradlePluginPortal()
        // maven { url = uri("https://maven.aliyun.com/repository/google") }
        // maven { url = uri("https://maven.aliyun.com/repository/public") }
    }
}

dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories {
        google()
        mavenCentral()
        // maven { url = uri("https://maven.aliyun.com/repository/google") }
        // maven { url = uri("https://maven.aliyun.com/repository/public") }
    }
}

rootProject.name = "USBSecondScreen"
include(":app")
