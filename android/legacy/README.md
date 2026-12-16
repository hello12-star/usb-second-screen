# legacy/ — 历史代码归档（不参与构建）

## AoaConnection.kt

- **这是什么**：Android 端 AOA (Android Open Accessory) 传输实现 —— USB 配件模式 +
  WinUSB 路线，曾与 ADB 隧道并存。
- **为什么在这**：项目最终选择 **ADB 隧道**（`usb/AdbConnection.kt`）为主力传输：
  AOA 需要替换 Android 设备在 Windows 上的驱动（WinUSB 接管），实测在目标设备上
  不可用（见 `windows/app/session.h` 头部关于 `USS_USE_ADB_TRANSPORT` 的说明）。
  AOA 传输代码保留仅作参考，**不参与 Android 构建**（已从 `src/main/java/...` 移出，
  APK 中不含 `AoaConnection` 类）。
- **如何重新启用**：把 `AoaConnection.kt` 移回
  `android/app/src/main/java/com/usbsecondscreen/usb/`，并在 `ScreenService` 中
  改用 `AoaConnection` 替代 `AdbConnection`（需要对应的 Windows 端
  `USS_BUILD_AOA=ON` + WinUSB 驱动接管）。除此之外没有其他依赖调整。

## Windows 端 AOA 代码

`windows/transport/aoa_host.{h,cpp}` 与 `windows/transport/usb_transport.{h,cpp}`
同样保留为参考实现，默认不编译（`windows/transport/CMakeLists.txt` 的
`USS_BUILD_AOA` option，默认 `OFF`）。需要时 `-DUSS_BUILD_AOA=ON` 开启。
