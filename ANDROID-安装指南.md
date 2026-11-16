# Android 端安装与使用指南

> 适用对象：**不熟悉 Android 开发操作的用户**
> 前置条件：Windows 笔记本已装好本项目 PC 端，平板与电脑用 USB 数据线相连

---

## 一、APK 已经在哪

**已编译好的安装包：**

```
D:\deepseekHarness_workspace\usb-second-screen\android\app\build\outputs\apk\debug\app-debug.apk
```

- 大小：5.26 MB
- 包名：`com.usbsecondscreen`
- 应用名：**USB Second Screen**
- 最低系统：Android 8.0（API 26）

---

## 二、把 APK 装到平板上

### 方式 A：数据线直接拷（推荐，最快）

1. 用**数据线**把平板连到电脑
2. 平板下拉通知栏 → 点 USB 选项 → 选 **「传输文件」/「MTP」**
3. 电脑上打开「此电脑」→ 找到你的平板设备
4. 把 `app-debug.apk` 复制到平板的 **Download** 文件夹
5. 平板上打开「文件管理」→ Download → 点 APK 安装
6. 如果提示「禁止安装未知来源应用」→ 点「设置」→ 允许该来源 → 返回继续安装

### 方式 B：adb 命令行安装（如果方式 A 不方便）

电脑上打开 PowerShell，执行：

```
C:\Users\ll\AppData\Local\Android\Sdk\platform-tools\adb.exe install -r "D:\deepseekHarness_workspace\usb-second-screen\android\app\build\outputs\apk\debug\app-debug.apk"
```

> ⚠️ 这种方式需要在平板上开启「USB 调试」。如果你不想开，用方式 A。

---

## 三、关键：平板要做的两个设置

### 设置 1：USB 连接模式设为「传输文件」

**这一步必须做，否则电脑认不到平板。**

- 插上数据线后，平板下拉通知栏
- 找到「正在通过 USB 充电」或类似提示 → 点击
- 选择 **「传输文件」/「文件传输」/「MTP」**

### 设置 2：关闭电池优化（防止后台被杀）

ColorOS 对后台应用管控很严，不设置的话串流几分钟就会断。

**操作路径**：
1. 设置 → 电池 → 应用耗电管理
2. 找到 **「USB Second Screen」**
3. 开启 **「允许后台运行」**
4. 开启 **「允许自启动」**

> 💡 之前调研发现：ColorOS 里**一个自启动开关就能废掉应用速冻**，成本很低。

---

## 四、启动顺序（顺序很重要）

```
① 电脑端先启动 uss_app
② 平板再打开 USB Second Screen
③ 手机会自动检测到 USB 连接
④ 点击「开始」按钮
```

**为什么电脑先启动？** 因为 AOA 协议需要电脑端先发起握手，平板才能切换到配件模式。

---

## 五、首次运行会发生什么

1. 平板打开 App → 显示连接状态界面
2. App 检测到 USB → 请求 USB 权限 → 点「允许」
3. 自动切换到 AOA 配件模式（屏幕可能闪一下，正常）
4. 平板上出现视频画面
5. 电脑端日志显示「握手成功」

**如果画面出现但显示的是主屏镜像** → 说明电脑端没指定虚拟显示器，检查 `--monitor` 参数。

---

## 六、常见问题

### ❌ 平板打开 App 后一直显示「未连接」

**检查顺序：**
1. USB 线是不是**只能充电的线**？换一根能传数据的
2. 平板 USB 模式是不是设成了「传输文件」？
3. 电脑端 `uss_app` 是不是**已经启动并正在等待**？
4. 换个 USB 口试试（直连主板的口，别用 Hub）

### ❌ 提示 USB 权限但点了没反应

- 拔出数据线重新插
- 或者在平板上：设置 → 应用 → USB Second Screen → 清除数据，重新打开

### ❌ 画面卡顿/花屏

- 检查 USB 线是不是 2.0 的（3.0 更好）
- 降低分辨率或码率（电脑端 `--bitrate` 参数）

### ❌ 串流几分钟后自动断开

- 回去做「设置 2：关闭电池优化」
- ColorOS 的「应用速冻」是主要元凶

### ❌ App 装不上，提示「解析错误」

- 确认下载完整（5.26 MB）
- 重新拷贝一次 APK

---

## 七、当前状态与限制

### ✅ 已实现
- AOA 配件模式 USB 通信
- MediaCodec 硬件解码（H.265/H.264）
- SurfaceView 全屏显示
- 多点触控采集并回传
- 横竖屏切换
- 前台服务保活

### ⚠️ 尚未完善（Phase 3）
- 手写笔压感（PC 端工具链缺 API，会自动降级为鼠标）
- 音频传输
- 码率自适应

---

## 八、开发相关（想自己重新编译时看）

### 环境要求
- **JDK 21**（不能用 JDK 25！Gradle 不兼容）
  - 本机可用：`D:\CLion 2025.3.1\jbr`
- Android SDK（已装在 `C:\Users\ll\AppData\Local\Android\Sdk`）
- Gradle 8.10.2

### 构建命令

PowerShell 中执行：

```powershell
# 必须指定 JDK 21
$env:JAVA_HOME='D:\CLion 2025.3.1\jbr'

# 进入项目目录
cd D:\deepseekHarness_workspace\usb-second-screen\android

# 构建 debug APK
C:\Users\ll\.gradle\wrapper\dists\gradle-8.10.2-bin\a04bxjujx95o3nb99gddekhwo\gradle-8.10.2\bin\gradle.bat assembleDebug
```

输出位置：
```
android\app\build\outputs\apk\debug\app-debug.apk
```

### 已修复的构建配置
- ✅ 补齐 `settings.gradle.kts` / 根 `build.gradle.kts` / `gradle.properties`
- ✅ 生成 Gradle wrapper（指向腾讯云镜像，国内可用）
- ✅ `local.properties` 配置 SDK 路径
- ✅ 移除 `app/build.gradle.kts` 中重复的插件版本声明
